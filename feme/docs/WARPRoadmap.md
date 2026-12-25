# FeMe WARP implementation roadmap

This is the concise status and dependency overview for the FeMe WARP-like
software adapter. Detailed sub-milestone states, implementation notes, test
results, and historical evidence are in
[WARPImplementationLog.md](WARPImplementationLog.md). The design and selected
product contract are documented in [FeMeWARPDesign.md](FeMeWARPDesign.md).

## Product direction

FeMe targets an application-local, WARP-compatible user-mode driver using
stock Windows D3D12/DXGI, Microsoft's WARP adapter identity, and the existing
unmodified WARP kernel-mode driver. This does not replace system WARP binaries
or promise transparent selection by arbitrary applications.

The target is a complete Feature Level 12_2 software adapter. Capabilities
must only be advertised after implementation and behavioral evidence; the
portable planning library is not a D3D12 runtime.

## Current status

**W0 and W1 are complete.** The compiler-backed application-local UMD creates
an owned stock-runtime device and executes owned DXBC/DXIL compute, buffer
copies/readback, and kernel-ordered asynchronous submissions through the
existing WARP kernel services. Monitored fences, replay, retained code and
pending teardown are tested. W2 adds placed buffers, bounded aliases and
indirect compute dispatch, multiple root CBVs, inline constants and scalar
CBV/raw/structured SRV/UAV tables, finite non-uniform buffer arrays and
R32_UINT/R32_SINT/R32_FLOAT typed buffer views, two/four-component R32 typed
SRVs, and execution-time predication
for direct/indirect dispatch and buffer copies. Structured UAV counter views
execute increment/decrement and bounded uint append/consume through the shared
masked atomic runtime.
Typed SRVs additionally execute checked component mappings, constants and
absent-channel defaults. R8/RGBA8 UINT/SINT/UNORM and R16/RGBA16 UINT/SINT/FLOAT
SRVs also execute packed decoding, mappings and live-view dimension queries.
All 26 mapped typed buffer formats also execute UAV loads/stores, including the
complete mandatory fifteen-format additional set and optional RG32 and
RG8/RG16 integer formats.
Narrow integer stores saturate according to Direct3D rather than truncate.
Root signatures additionally admit disjoint conventional graphics-stage
bindings, without exposing them to compute execution.
Placed buffer-footprint copies additionally preserve independent row/depth
pitches, partial regions, recording snapshots and ordered execution.
Owned single-plane, single-sample linear texture storage now uses that shared
geometry. Mipmapped 3D and 2D-array texture copies pass selected-subresource
indexing, partial regions and held execution. Finite texture SRVs now resolve
copied native views into live owned mip/layer layouts. Original DXIL executes
divergent 1D/2D scalar and array views, including singleton arrays, mappings,
live dimensions, null
loads, replay and queue-held recording teardown against independent WARP.
Finite sampler heaps and copied scalar static samplers also execute original
DXIL against WARP, including live point/linear and clamp/border updates, replay,
null images and held teardown. Owned finite 1D/2D texture UAV descriptions
reuse the checked mip/layer normalizer with write permission. Original DXIL
1D/2D scalar and array stores/loads pass live updates, nulls, replay, held teardown and exact
readback of every subresource. Selected volume UAVs execute checked FirstW
origins with full-mip dimensions; selected 3D SRVs retain zero storage origins.
All twelve R/RG/RGBA 8/16-bit integer formats
execute native UAV saturation and OOB/default/null channels. Remaining
image/sampling coverage stays open.
All 26 currently mapped typed formats now have native 2D-array UAV execution
controls, including FP32/FP16, UNORM clamping/rounding and 32-bit scalar/vector
integers. Exact stored bytes and independent numeric load/default/null oracles
cover live views, replay and held lifetime.
Cube and cube-array FP32 controls also execute all six face orientations at
point/linear texel centers, selected mips/face ranges, logical cube dimensions,
live views/samplers, nulls, replay and held teardown. Seam/edge/filter and the
full sampling/format matrix remain open.
The shared image-store runtime now supports descriptor-opted Direct3D narrow
integer saturation, reusing the typed-buffer packer while preserving Vulkan
truncation. Native UAV preparation sets this bit. Shared DXIL texture stores now canonicalize into
the existing masked image-store helpers rather than reaching SIMD unlowered.
Shared DXIL image/sampler bindings now use independent checked heap prefixes,
qualified SRV/UAV image identity and artifact ABI 14. Native CPU JIT/scalar/AOT
controls distinguish image namespaces and sampler arrays. Private Windows
bridge 7 now prepares checked borrowed image views and finite sampler arrays,
with copied mip layouts, SRV load mappings and explicit native-heap rejection.
Owned finite texture SRV/UAV and sampler-table preparation reuse this bridge;
static sampler state is copied through root, recording and submission ownership.
Owned/reference sRGB and all fourteen BC-format 2D-array sampler controls also
distinguish mirrored-repeat and mirror-once through dynamic sampler heaps and
scalar static root samplers,
with live image descriptors, nulls, guarded replay and held teardown. Other
dimensions and the full sampling matrix remain open.
Recorded binding identities are now separate from execution descriptors, retaining
live descriptor updates and copied inline state. Buffer/image descriptors and
copied mip layouts are now submission-local preparation, not recording storage.
Native timestamp heaps now retain result storage through recorded/submitted
work and resolve initialized slots at execution time. Direct/compute/copy queue
frequency and calibration use the unchanged WARP KMD's QPC domain. Partial
ranges, replay, guards and held teardown pass; owned queries remain unpredicated.
Stock WARP predicates query resolves contrary to the public contract, so its
controls disable predication before resolve and keep query heaps alive through
completion. COPY_QUEUE_TIMESTAMP heaps and public copy timestamp support also
pass same-queue controls without unsupported copy predication. Other query
classes and cross-queue resolves remain open.
SetPredication now captures its 64-bit value when the command executes, rather
than re-reading changed storage for each operation. Eight owned direct/compute
controls cover both operations, query-written predicate storage, command-list
boundary reset, guards, replay and held teardown. These mutation controls do
not claim reference parity because of the stock query-resolve deviation.
Native WriteBufferImmediate now validates and snapshots whole argument batches,
executes checked four-byte stores and all three modes, and advertises only
direct/bundle/compute/copy support. Owned/reference modes, repeated addresses,
null modes, guards, replay and held teardown pass; direct/compute controls also
prove predicate snapshot and suppression behavior. Immediate-write-only bundles
snapshot into direct parents without resetting predication. Other stateful
bundle operations remain unsupported; this does not implement graphics bundles.
The compiler bridge also exports authoritative logical compute threadgroup
dimensions, including partial SIMD waves, as a prerequisite for statistics
queries. Direct-list pipeline-statistics heaps now count executed logical
compute threads for direct/count-buffer indirect dispatch, excluding zero and
predicated work. Begin/end pairs stay within one list; completed slots resolve
in a later list. Exact full structures, overlapping intervals, scalar atomic
counts, guards, replay and held ownership pass. Stock WARP counts suppressed
dispatches in query statistics despite executing the same scalar work; reference
expectations record that discrepancy explicitly, not as predicated parity.
Compatible ordinary timestamp heaps now pass direct-to-compute and
compute-to-direct queue handoffs with explicit producer signal/consumer wait,
both clock domains, execution bounds, partial ranges, guards, replay and held
query ownership. Copy-only heaps are not used on incompatible resolving queues.
Graphics counters, other query classes and broader synchronization remain open.
Mixed 16-byte uint/uint2/float append/consume records also pass exact unordered
payload oracles, selected-view offsets, counter and byte guards, pipeline
switches, replay and held code lifetime. Other payload/atomic combinations remain.
Finite compute pipelines now validate captured reachable shader declarations
against root-owned normalized declarations before acquiring a pipeline. Complete
visible array coverage, spaces/classes, raw/structured root descriptors, static
sampler modes and native heap flags reuse the shared validator. Original-DXIL
accept/reject fixtures also check retained wrappers and unchanged native output
storage on failure. General/unbounded roots and the full validation matrix remain.
Pipeline statistics additionally pass two-direct-queue producer/consumer
handoffs with explicit queue fences, exact scalar/full-structure oracles,
per-replay output reseeding and gated retained ownership. Compute/copy lists
cannot resolve these heaps; the reference runtime permits only timestamp heaps
on compute resolving lists.
Distinct direct/direct, compute/compute and copy/copy timestamp queues also
pass explicit signal/wait handoffs, both clock domains, fresh execution bounds,
partial resolves, guards, replay and held query ownership. Direct/compute use
ordinary heaps; copy/copy uses copy-only heaps without unsupported predication.
Structured append/consume additionally passes 32-byte records on owned/reference
and the maximum 2048-byte stride on owned, checking every array-padding word,
selected ranges, counter guards, fresh replay and held lifetime. Stock ARM64
WARP crashes in its JIT on the isolated 2048-byte control; that manual reproducer
is retained but not counted as positive reference parity.
Original-DXIL 128-descriptor SRV tables pass owned/reference runtime controls
with selected mip/layer metadata, guards, nulls, replay and held lifetime.
Native preparation visits captured live declarations rather than every root
descriptor. Native DDI tests also admit 4096-descriptor and unbounded roots;
public unbounded admission remains constrained by advertised binding tier 1.
Four additional owned/reference controls execute a complete 128-element shader
SRV declaration, including live indices 126/127. Prepared and borrowed binding
capacity is now 256, independent of the unchanged 64 root parameter/DWORD
limits. Unbounded shader arrays and the general binding matrix remain open.
Shared scalar R32_UINT/R32_SINT 2D texture atomics additionally pass
original-DXIL borrowed-image operation/result, null/OOB, guard and retained
replay controls. Native OS atomic and remaining dimension/format matrices
are not inferred from those shared compiler controls. Eight additional
owned/reference stock-D3D12 controls execute the scalar 2D atomic chain with
signed/unsigned previous-value and final-texel oracles, selected live mip views,
x/y OOB zeros, null replacement, freshly seeded replay, complete subresource
and padding guards, and held recording lifetime. The same scalar-i32 atomic
path also executes 1D/array, 2D-array and 3D textures, with thirty-two further
owned/reference controls checking selected layers/W origins and OOB layer/depth
zeros. ROV, 64-bit operations and the full atomic matrix remain open.
Native split texture transitions also execute BEGIN_ONLY/END_ONLY pairs with
checked ownership and conservative CPU fences. Four owned/reference controls
cover independent intervening uploads, selected views, complete guards, nulls,
replay and held recording lifetime; complete transition validation remains open.
Comparison sampling now additionally executes original-DXIL R32_FLOAT
2D-array SampleCmpLevelZero with all eight comparison functions, point/linear
filtering, live tables and copied static samplers. Owned/reference controls
check equality, exact fractional comparison-before-filtering results,
border/clamp, selected mip/layers, nulls, fresh replay and held lifetime.
Other sampling operations, dimensions, formats and filter modes remain open.
Native 0022 aliasing barriers also validate finite buffer byte ranges against
the selected logical resource, including placed aliases rather than backing
padding. Full texture subresources retain checked ownership and indexing;
null resource barriers use a conservative global fence. Finite linear texture
ranges for well-specified row-major layouts additionally validate selected
native mip/layer/depth extents through real callback resources and command-list
DDI recording. Complete barrier validation remains open. Adapter-dependent texture layouts
still require the full-range marker, as specified by the published DDI.
Native atomic UINT/UINT64 primary buffer copies additionally execute through
the published buffer-region DDI and dependent ranged cache fences. Twelve
owned/reference direct/compute/copy controls verify primary/payload snapshots,
two dependent resource ranges, zero dependencies, repeated/last-element writes,
full guards, high bits, fresh source replay and held lifetime. Direct/compute
predication matches reference; copy controls omit unsupported predication.
No 64-bit shader atomic advertisement follows from this buffer-copy operation.
Native indirect dispatch signatures additionally accept packed partial inline
constant updates across multiple roots. Owned/reference original-DXIL controls
verify inherited DWORDs, per-command values, count/zero-work cases, post-indirect
reset of only the modified ranges, complete guards, fresh replay and held
recording/code lifetime. Mixed indirect constant and root CBV/raw SRV/UAV
signatures additionally resolve live owned addresses with checked root types
and permissions. Ordered slots/spans, packed eight-byte addresses at four-byte
offsets, legal raw four-byte GPUVAs, runtime null resets, inherited bindings,
explicit rebinding and every source/output guard pass owned/reference replay
and held controls. Direct and indirect structured SRV/UAV root addresses now
validate each captured shader element stride after pipeline retention; like
stock WARP, which decodes a root view to a raw base address with no
alignment or size check (`misc.cpp:1789-1880`), the base need only be four-byte
aligned, not a stride multiple. Owned/reference strides 20, 32 and 2048 place
every record four bytes past a stride multiple and cover record padding,
source/output guards, replay and held lifetime. General root
volatility validation and graphics signatures remain open.
Native root/signature identity uses checked generations so reused private storage
cannot coalesce a new definition with stale bound metadata.
Native occlusion/binary-occlusion intervals additionally validate matching types,
initialized UINT64 results and zero raster samples around compute/indirect work.
Owned/reference same-queue and direct-queue handoff controls preserve every
result/guard byte, shader invocation counts, replay and held query ownership.
Nonzero raster sample accumulation was W3 work, now covered by W3 row E1.
The shared CPU runtime's raw/structured/typed bounds check now rejects a
large execution-time offset or element index that previously wrapped
64-bit arithmetic and spuriously passed, instead of only checking already
well-formed ranges; this is overflow-safety for already-claimed format
coverage, not new format/view coverage.
Root Signature 1.0/1.1 CBV/raw-SRV root and table promises additionally pass
68 owned/reference controls. Legal data/descriptor flag combinations retain
static inputs, permitted post-record updates, independent heap rebinding,
null table views, required buffer bounds, partial waves, guards, replay and
held recording/code lifetime. Native admission rejects volatile descriptors
combined with static data. CBV creation ignores unspecified public descriptor
tail padding forwarded by the stock runtime instead of removing valid devices.
Heap residency additionally validates live per-owner registrations before
dereferencing handles. Native null/inaccessible/foreign/stale requests preserve
caller outputs and avoid KMD paging callbacks; failed deallocation retains
registration until cleanup retry. Map/Unmap now use the same live heap
registry. Invalid maps preserve their output; invalid unmaps report an error.
A heap left unlocked after failed deallocation no longer returns an invalid
mapping. Other handle-taking callbacks, public residency priorities/budgets,
and the remaining W2 resource contracts stay open.
The compiler-backed adapter now admits unbounded binding publicly with
resource binding tier3. Eight owned/reference Root Signature 1.0/1.1 controls
execute 300-slot CBV/raw-SRV/raw-UAV/image-SRV classes through mixed
2400-entry physical heaps and full 2048-entry sampler heaps, including non-uniform
access to the last sampler. Real images, border samplers, live post-record
replacement, independent heaps, nulls, partial waves, complete guards, replay
and held recording/code/CPU-heap lifetime pass. Together with the finite
promise matrix, all 76 controls pass. Observer-only tier1, one-million-resource
and 2048-shader-visible-sampler heap limits and product feature level null
remain; full root/static-sampler validation and the remaining W2 gates do not
close by promoting this verified binding capability.
Count-sized static sampler storage additionally admits 2033 declarations with
the two used scalar samplers in the final rows, independently of the 64-DWORD
root argument budget. Four owned/reference controls pass guards, nulls, live
views, replay and held recording lifetime. Native serialization and retained
root validation accept the valid greater-than-64-KiB layout; a late duplicate
still rejects without modifying private storage. Separate public 1.0/1.1
controls verify FeMe's per-device limit of 2032 unique live states across
roots, duplicate-state sharing, release and rollback. FeMe returns
`E_OUTOFMEMORY` without device removal on exhaustion; stock WARP passes the
in-limit controls but was observed to admit the 2033rd distinct state.
Owned public unbounded wrong-class accesses now have explicit failure controls.
A post-record CBV-to-UAV replacement at selected index299 fails only after the
first dispatch completes. The runtime reports driver-internal device removal
and signals the completion event; source guards and the skipped final-copy
readback remain unchanged. Ordinary and held-recording teardown pass, without
submitting undefined accesses to reference WARP.
The complete v113 public compiler matrix passes 5295 controls; the subsequent
v114 promise matrix passes all 78 controls, including these two failure cases.
The assertions-enabled, cached, PCH-disabled `check-feme` passes 4471 tests
with 15 skipped and 10 unsupported, using the verified FeMe Vulkan device.
Two further controls retain a submission behind a never-opened gate on a
second compute queue. The primary descriptor failure signals both completion
events to `UINT64_MAX`, skips all secondary commands and tears down both queues
without CPU-signaling the secondary gate. All 80 public promise controls pass.
Unbounded R32_UINT typed and 12-byte uint3 structured SRV/UAV variants now
also pass owned/reference execution. Nonzero first elements and independently
weighted vector components distinguish actual structured data and stride;
all 104 finite/unbounded/failure promise controls pass, including wrong-class
and never-opened secondary-queue cases for the new kinds.
Unbounded R32_UINT 1D and 2D UAV arrays cover non-uniform reads and
writes through slot 299, live mip replacement, inter-dispatch visibility,
and exact mip readback. Unbounded comparison sampler arrays independently
rebind through slot 2047 and match stock WARP for point `SampleCmpLevelZero`,
including border sampling and null SRVs. Owned comparison controls reject
an accessed regular sampler but allow an unused wrong-mode descriptor.
Root Signature 1.0/1.1 tables also execute same-type ranges sharing one
physical descriptor slot at disjoint shader registers/spaces. Shader-register
overlaps and cross-type physical overlaps remain invalid.
Unbounded SM 5.1 and DXIL structured UAV counters exercise increment, decrement,
append and consume through slots 0 and 299, with live descriptor updates,
nulls, guarded readback, replay and held recording lifetime. Stock WARP
controls use two branch-selected counter operations; the owned probes use
non-uniform indexing. Public reserved-buffer creation rejects without
device removal, as does a 4x MSAA RGBA8 texture without the render-target
flag. Native resource metadata queries use live per-device handles.
Owned and stock WARP controls exercise high-priority budgeted residency for
an evicted upload buffer, with an explicit fence, a nonzero DXGI budget,
and preserved contents and GPU address. Both routes observe and restore
a temporary 64 KiB increase in local DXGI reservation. They do not force
budget exhaustion.
Copy-to-direct handoff of overlapping DEFAULT-heap buffers verifies
aliasing barriers, copy-queue state decay and exact readback on both
FeMe and stock WARP.
The public fence fixture also checks that a queue signal wakes a
two-fence ANY wait without waking ALL, which requires the second CPU
signal. Both owned and stock WARP pass.
Public compute PSO creation matches stock WARP for root signatures 1.0
and 1.1: incorrect SRV register coverage, descriptor class, space and
visibility reject cleanly. Typed buffer and texture UAVs reject as root
descriptors and succeed in tables.
Finite Root Signature 1.1 tables now cover static descriptors for
buffer/image SRVs, CBVs, `Texture2D` UAVs and point/border samplers.
Both routes verify static and static-while-set read-only data alongside
volatile UAV data and dependent GPU writes.
Explicit public device removal wakes both held queue completion fences
on FeMe and stock WARP. FeMe also skips both pending copies and preserves
the readback guards through queue teardown.
Both routes verify copy-queue progress while a compute wait is held and
compute completion when the copy queue signals the required value.
Unbounded `Texture3D` UAVs now pass on both routes with nonzero first W
slices at two mips and exact storage checks for selected and untouched
slices.
Committed NV12 and placed NV12 arrays pass independent plane footprints,
state transitions and guarded copies on both routes. Committed luma/chroma
and placed array luma views pass on both routes; placed array chroma shader
loads use an exact scalar oracle because stock WARP deviates.
P010 and P016 pass the same committed and placed-array controls with
16-bit plane views, including the scalar array chroma checks.
Placed arrays of all three formats also preserve neighbouring texels
and padding on boxed chroma uploads and complete a selected-plane split
transition across separate submissions.
Shared committed buffer export and rejection of ordinary buffer export
pass on FeMe. Stock WARP also passes the import-and-lifetime control;
FeMe import or clean public refusal remains open.
A bounded mixed placed-heap/committed-resource residency cycle passes
on both routes; pressure and priority-based eviction ordering are unverified.
Cross-queue pipeline-statistics resolves drive zero and nonzero copy
predicates on both routes, including guarded replay and held submissions.
Linear wrap and mirror now pass on both routes through unbounded
Root Signature 1.0/1.1 and finite Root Signature 1.1 static tables.
Unbounded Texture1DArray SRVs now pass selected-slice sample/load,
view-relative bounds, nulls and heap rebinding on both routes.
Placed NV12, P010 and P016 arrays also pass copy-queue promotion and
decay with a GPU fence handoff to direct-queue readback and sampling.
The same planar cases now verify exact UINT reads alongside UNORM
and rebind to typed null views.
The public resource path rejects 420_OPAQUE, NV11, P208, V208 and V408
without device removal.
Both routes share committed default-heap buffers and default buffer-only
heaps with a buffer placed at a nonzero offset. The imported allocation
preserves payload and guards after handle and exporter release. Separate
ARM64 probes verify both shapes across processes in both directions
between FeMe and stock WARP. Other heap classes and textures remain open.
Both root versions now also reject ordinary and comparison static
samplers with incompatible registers, spaces or visibility at public
compute PSO creation. By the 2026-12-02 acceptance decision, static
filter-mode mismatches are outside W2's clean-refusal guarantee.
Finite Root Signature 1.1 static descriptor tables now
also cover writable R32_UINT Texture1D and Texture3D, and point
comparison sampling through slot 2047.
The fence progress gate now checks copied payloads and untouched guards
while one queue is held and another completes.
The unbounded table tests now cover singleton Texture2DArray SRVs
with physical-layer rebinding and out-of-view loads.
Unbounded and finite static R32_UINT Texture1DArray and Texture2DArray
UAV controls now verify dependent writes to different mip/layer pairs
and out-of-view loads and stores without modifying adjacent subresources.
The linear sampler tables also distinguish clamp and mirror-once at
slot 2047 under finite and unbounded descriptor policies.
Explicit device removal now wakes held direct, compute and copy queues
together without executing their pending copies on FeMe.
The placed-buffer residency gate now makes the consumer queue wait directly
on the residency fence before copying, without a CPU residency wait.
An independent first-use gate creates a nonresident default buffer-only heap
and verifies that a copy queue can use it after waiting directly on the
budgeted residency fence. A direct queue then verifies the aliased payload.
The direct consumer switches aliases and pairs a split transition across
two lists in a single submission before reading the copied data.
Both root signature versions reject typed buffer and texture root SRVs
at compute PSO creation while accepting the same shaders with SRV tables.
Whole-resource copies reuse checked buffer and pitched texture execution.
Owned and stock controls copy all mips of uncompressed volume and array
textures and typed/typeless BC arrays before checking readback and guards.
The same-format planar controls copy both planes of committed and placed
NV12, P010 and P016 textures before guarded readback and shader loads.
Committed single-mip nonarray 1D/2D texture sharing now also passes owned and
stock WARP controls for R32_UINT and RGBA8_UNORM, plus BC1_UNORM in 2D. Imports preserve
the original KMD mapping and row pitch; exporter/handle release, guarded
readback and replay pass. Native controls reject malformed imported pitches
before locking. The versioned-layout and separate-process gates below extend
that boundary; foreign multi-subresource interoperability remains open.
UAV clears cover all 26 admitted typed formats for UINT bit-pattern clears
and all eight admitted FLOAT/UNORM formats for FLOAT conversion clears,
across typed buffers and 1D/1D-array/2D/2D-array/3D views on direct/compute
queues. All 908 selected owned/reference clear and raw-vector controls pass,
checking selected mips, bounded W slices, rectangle overlays, predication,
released CPU descriptors, replay and transfer guards. Structured UINT clears
repeat the first DWORD, preserve the counter and surrounding allocation bytes,
and use DWORD-relative rectangles regardless of structure stride. Additional
held-queue controls verify ordering and owned recording-storage retention.
The compute-root admission matrix now checks 90 positive/negative PSO cases
per route, including UAV arrays and ordinary/comparison sampler tables.
The generated v204 inventory
is an internal headless subset, not complete graphics, shader-model or feature-level
conformance. W2-W7 remained open at v204; W2, W3 and W4 have since closed,
and W5-W7 remain open.
The v204 main regression passes 4,570 `check-feme` tests, and the complete
public run passes 8,091/8,091 cases. All 8,070 unique required inventory gates
are registered and have exact full-run PASS records. Both suites run
sequentially with two workers and a 900-second per-test timeout on this shared
host. The initial v195 main run ended with an unexplained lit worker crash;
its failed log, the historical v191 timeouts and the separately observed
intermittent differential-reference mismatch remain documented, not rewritten.
Passing failure diagnostics do not close the remaining acceptance gates.
Profile v189 adds 32 passing owned/reference buffer-atomic gates using the
same raw, 12-byte structured and R32_SINT/R32_UINT shaders as the native CPU
fixtures. SM5.1 DXBC and original SM6.0 DXIL execute on direct and compute
queues with exact signed/unsigned old values and final states, successful/
failed compare-exchange and compare-store, divergent increments, wraparound
and OOB/null controls. Bounded nonzero views, descriptor copies after recording,
heap rebinding, complete allocation guards, unchanged uploads, replay and held
ordering pass. Owned held cases additionally release list/allocator/root/PSO
definitions as retention hardening; reference cases keep them alive.
This closes the missing public evidence for these lane-owned 32-bit workloads,
not contention/memory-order/barrier or complete atomic/counter acceptance.
Profile v190 adds 32 contended controls on the same four public routes.
Ten lanes in two five-thread groups target the same raw, structured or typed
addresses. Independent scalar serialization witnesses validate every old value
and final state for add/bitwise/min/max/exchange/compare-exchange, including
signedness and wraparound; impossible traces must reject. Bounded/null views,
late descriptor updates, heap rebinding, full guards, replay and held lifetime
are retained. These contention controls alone do not establish cross-address
publication or barrier semantics.
Profile v191 adds 32 publication controls on the same public routes. Two
isolated five-thread groups publish buffer and groupshared payloads across
three uniform AllMemoryBarrierWithGroupSync points. Independent scalar oracles
check both neighbor-read rounds across the four-lane wave boundary, final
storage and group isolation, including groupshared publication with null UAVs.
All 96 lane-owned, contention and publication controls pass together. The
legacy path exposed missing two-result unsigned-divide raising; the fix guards
zero divisors and preserves quotient/remainder semantics rather than avoiding
the shader's remainder expression. These controls do not establish arbitrary
divergent barriers, device-wide publication protocols or complete atomic/W2
acceptance. The portable DXSA-to-LLVM path still lacks unsigned-divide
translation; this is separate from the verified stock-runtime conversion path.
Public comparison-sampler tables now mix point and linear LESS/GREATER filters
through slot 2047, with exact interior/border PCF oracles on owned and stock
WARP. Unbounded Root Signature 1.0/1.1 and finite static/static-while-set
Root Signature 1.1 controls retain heap rebinding, nulls, replay and held
lifetime. Min/max filters remain outside current public FL11_0 admission;
their private-bridge implementation is not public execution evidence.
Finite static/static-while-set tables also execute singleton 1D/2D array SRVs
selecting different physical layers, with independent SampleLevel/Load/OOB
oracles and upload storage disjoint from concurrent UAV initialization.
Finite typed R32_UINT and 12-byte structured SRV/UAV tables additionally
exercise both static-data contracts, nonzero view origins, nulls and independent
resource/sampler heap rebinding through replay and held execution.

**W2(a) accepted policy decision (2026-12-02, option 2):** static-sampler
filter-mode mismatches are outside W2's clean-refusal guarantee on the
application-local UMD using unmodified D3D12. This covers both a regular
shader with a comparison static filter and a comparison shader with a regular
static filter, for Root Signature 1.0/1.1. Correct execution of supported
matching configurations remains required; no other validation guarantee is
relaxed. Retain the eight isolated diagnostics: stock WARP accepts these PSOs,
whereas FeMe's rejection removes the device. Device removal is not clean
rejection, and these mismatched configurations are not claimed as supported
execution or reference parity. This decision removes the mismatch
clean-refusal acceptance gate, not the other W2 gates, and changes no runtime
behavior. The [implementation log](WARPImplementationLog.md#static-sampler-filter-mode-acceptance-decision-2026-12-02)
records the decision and supporting investigation.

**W2(c) shared-layout boundary:** FeMe-created mip chains, 1D/2D arrays and
volumes now import using explicit versioned mip/row/slice metadata in an
additional 64 KiB reserved within the original allocation, outside public
heap/resource bounds. Eight owned/reference R32_UINT execution gates replace
the earlier removal diagnostics: every subresource round-trips with full
transfer guards, exporter/handle release and repeated imported readback.
Malformed metadata, overlapping/overflowing extents and invalid permissions
are rejected before publishing ownership; the original allocation is retained
without clearing its data. Every committed mip/array/volume texture currently
pays this storage cost because the creation DDI does not expose sharing choice.
Single-mip nonarray 1D/2D imports retain their actual-pitch contract. No layout
is inferred from base pitch/page-rounded size. Unknown foreign layouts,
broader format/plane and multi-subresource cross-UMD acceptance remain open.
Profile v187 adds 28 required separate-process sharing controls. All four
owned/stock producer-consumer combinations pass for single-mip nonarray
R32_UINT and RGBA8_UNORM 1D/2D textures and BC1_UNORM 2D textures. R32_UINT
mip chains, arrays and volumes pass owned-to-owned and stock-to-stock.
Each consumer imports before the producer releases its texture, recorded
list, allocator and handle; only then does guarded readback and replay run.
Both processes check their selected UMD and owned compiler provenance.
Stock BC allocation UAV permissions no longer cause import removal or
grant unsupported UAV resource states.
Profile229 adds the independently measured compact R32_UINT stock-layout
contract and eight required cross-UMD mip/array/volume process gates. Both
directions now pass the original guarded replay after exporter retirement;
the historical failures below are preserved, not reclassified. FeMe exports
retain version1 trailers, including backward import of older 512-byte slices.
Other foreign formats/planes and unknown-layout clean refusal remain open.
Profile v188 also transports explicit NV12/P010/P016 plane layouts for
scalar and two-layer textures. Twelve owned same-process/separate-process
controls verify every plane/layer, exporter release, guarded copies and
replay. Six stock source-copy oracles check identical data through the
original resource. Stock imported planar readback removes the device even
when the exporter remains alive, so those oracles do not establish stock
import parity. Native tests cover 13 malformed metadata variants for each
of the six planar shapes. All committed textures of these three formats,
including nonshared ones, now reserve the additional 64 KiB.
The failed per-resource blob, two-allocation, fallible-open and deterministic
allocation-info experiments are not clean-refusal solutions or new policy
exceptions.

| Milestone | Status | Summary |
|---|---|---|
| ~~W0 — Integration feasibility~~ | **Complete** | Supported 0072 boundary, genuine FeMe initialization shaders/pipelines, owned device/build provenance, application KMD buffer lifecycle, and corpus audit are proven. |
| ~~W1 — Device and headless compute~~ | **Complete** | Owned queues/lists/PSOs, grouped DXBC/DXIL dispatch, raw root buffers, copy/readback, monitored fences, pending teardown, exact exports and DXC/Vulkan coexistence; versioned internal capability inventory. |
| ~~W2 — Binding, resources, synchronization~~ | **Complete** | Closed 2026-12-15 against the [finite acceptance list](#w2-finite-acceptance-list-from-stock-warp) derived from stock WARP: binding, resources/views/formats, bounded residency admission, synchronization, queries, predication and indirect dispatch are Covered with owned and stock-reference controls. DDI-gated items (a2, a7, R9G9B9E5/A4B4G4R4 typed UAVs) move to W6/W7; graphics, tiled and presentation items move to W3, W4 and W6. |
| ~~W3 — Conventional graphics~~ | **Complete** | Closed 2026-12-16 against the [finite acceptance list](#w3-finite-acceptance-list-from-stock-warp) derived from stock WARP: PSOs with every stage, input assembly, rasterization, interpolation, depth/stencil, blending, logic ops, MSAA, geometry shaders, stream output, tessellation, graphics queries, predication, indirect draws, bundles, pipeline libraries, graphics caps and an off-screen corpus are Covered with owned and stock-reference controls. Advanced features (conservative rasterization, depth bounds, VRS, ROVs, tiled resources, sampler feedback) move to W4; SM 6.6 items to W6; feature level 11_1, DDI-gated options and formats, and the Vulkan corpus comparison to W7. |
| ~~W4 — FL 12_2 advanced graphics/resources~~ | **Complete** | Closed 2026-12-17 against the [finite acceptance list](#w4-finite-acceptance-list-from-stock-warp) derived from stock WARP: DDI 0110, SM 6.5, depth bounds, conservative rasterization tier 3, ROVs, view instancing, VRS tier 1, tiled resources tier 3, mesh and amplification shaders, sampler feedback, the OPTIONS14 to 19 features, cross-driver MS sharing, the machine-readable gap report and an off-screen W4 corpus are Covered with owned and stock-reference controls. DXR moves to W5; SM 6.6 and later, enhanced barriers and work graphs to W6; feature level 12_2 reporting, the non-W4 options and bit-exact sloped depth to W7. VRS tier 2, per-primitive shading rate and 40-bit resource addresses are stock limitations that FeMe matches. |
| ~~W5 — DXR 1.1~~ | **Complete** | Closed 2026-12-18 against the [finite acceptance list](#w5-finite-acceptance-list-from-stock-warp) derived from stock WARP: ray tracing tier 1.1 reported by default like stock, acceleration structures (builds, updates, postbuild info, copies, serialization and visualization), inline `RayQuery` in compute, pixel, vertex, mesh and amplification shaders, state objects with collections, local root arguments and `AddToStateObject`, `DispatchRays` direct, in bundles and through `ExecuteIndirect`, every ray shader stage and DXIL ray op of tier 1.1, the W5 gap report and an off-screen ray tracing corpus are Covered with owned and stock-reference controls ([W5 caps, corpus, gap report and close](#w5-caps-corpus-gap-report-and-close)). The development gate is removed. Opacity micromaps and shader execution reordering are excluded because the installed stock does not expose them (W5-D1); stock bugs and invalid-usage differences are accepted deviations in the gap report. |
| ~~W6 — Presentation and modern options~~ | **Complete** | Closed 2026-12-17 against the [finite acceptance list](#w6-finite-acceptance-list-from-stock-warp) derived from stock WARP: enhanced barriers with layouts, queues and relaxed casting, DXGI presentation, shader models 6.6 to 6.8 without DXR, the W6 gap report and an off-screen W6 corpus are Covered with owned and stock-reference controls ([W6 caps, corpus, gap report and close](#w6-caps-corpus-gap-report-and-close)). Work graphs (E6) followed W5 (W6-D2) and closed 2026-12-19 against the [E6 finite acceptance list](#w6-e6-finite-work-graph-acceptance-list-from-stock-warp): tier 1.0 reported by default like stock, every launch type, dispatch mode and node op, limits and invalid input, and an off-screen work-graph corpus that matches stock ([W6 E6 work graphs](#w6-e6-work-graphs)); generic programs are refused by released runtimes before the driver. DXR operations stay W5; feature level 12_x reporting, the OPTIONS13 fields and the 0102 heap sizes stay W7. |
| W7 — Product/conformance evidence | **Open** | No complete capability profile, applicable Direct3D conformance result, or release evidence. |
| ~~W8 — Shader models 6.9 and 6.10~~ | **Complete** | Closed 2026-12-22 against the [W8 finite acceptance list](#w8-finite-acceptance-list-from-stock-warp), derived from the preview stock WARP. Shader models 6.9 and 6.10 are reported by default when FeMe is built with the optional preview-WDK headers. DDI 0111-0122, the new caps types at stock's values, long vectors and every DXIL 1.9 and 1.10 op, linear algebra tier 1.0 with the LinAlg DDI table, `RaytracingTier` 1.2 (SER and opacity micromaps) and work graphs tier 1.1 with mesh nodes are Covered. The W8 gap report records each remaining difference from stock as an accepted deviation, including `ShaderExecutionReorderingActuallyReorders` FALSE. Stock twins and public-API 6.9/6.10 execution (F3) are externally blocked: they need the preview Agility runtime, which needs Developer Mode (W8-D3). |

Shared extractions WS0-WS3 (image mechanics, task execution, and regression
gates) are recorded as complete in the implementation log. They are
prerequisites, not completed Direct3D milestones. The portable
`FeMeDirect3D` planning library has 65 unit tests; those tests validate plans,
not a device or runtime.

## Milestones and exit criteria

| Milestone | Scope and exit condition |
|---|---|
| **~~W0: Integration feasibility~~** | Completed: supported Windows runtime/DDI boundary, truthful WARP identity, owned adapter/device lifecycle, feasible application resource path, corpus/compatibility audit, and exact configuration/provenance/teardown evidence. |
| **~~W1: Device and headless compute~~** | Completed: owned headless objects and asynchronous compute/copy/fence execution, original DXIL and converted legacy inputs, scalar/system-WARP controls, lifecycle/error gates and versioned subset inventory. |
| **W2: Binding, resources, synchronization** | Implement root signatures, descriptors, resource creation/views/residency, memory safety, copy footprints, command ordering, barriers, queries, and cross-queue synchronization. |
| **~~W3: Conventional graphics~~** | Completed: map D3D12 graphics state and stages to the shared executor; validate rasterization, depth/stencil, blending, MSAA, tessellation/geometry, indirect drawing, and off-screen output. |
| **~~W4: FL 12_2 advanced graphics/resources~~** | Completed: migrate the DDI to 0110 and report SM 6.5; implement and test mesh/amplification, VRS, sampler feedback, tiled resources, conservative rasterization, and the remaining FL 12_2 limits and formats at stock WARP's values; and generate the machine-readable gap report. |
| **W5: DXR 1.1** | Implement shared acceleration structures, traversal, shader/state-object execution, dispatch, updates, compaction, and the complete selected DXR 1.1 contract. |
| **~~W6: Presentation and independent options~~** | Completed: enhanced barriers, display-capable DXGI presentation, shader models 6.6 to 6.8 without DXR and work graphs tier 1.0 ([E6 finite acceptance list](#w6-e6-finite-work-graph-acceptance-list-from-stock-warp)) at stock WARP's values, with the W6 gap report and off-screen W6 and work-graph corpora that match stock. |
| **W7: Product and conformance** | Reconcile every reported capability with focused tests and applicable Microsoft runtime conformance; record runtime identities, skips, failures, performance, and any separate certification scope. |
| **~~W8: Shader models 6.9 and 6.10~~** | Completed: report SM 6.9 and 6.10 and implement every DXIL 1.9 and 1.10 op, linear algebra tier 1.0, `RaytracingTier` 1.2 (SER and opacity micromaps) and work graphs tier 1.1 at the preview stock WARP's values, with owned probes and the W8 gap report. The stock twins wait for Developer Mode (F3). |

## Dependencies

W2 remaining work is tracked without deeper milestone nesting:

Runtime-backed unbounded binding preparation now owns actual extents for
multiple buffer/image/sampler ranges, using supplied descriptor counts rather
than finite guesses. Finite prefixes, null padding and native dynamic indices
are preserved; checked preparation rejects physical/register overflow and
ambiguous variable bindings before descriptor copies. JIT dispatch propagates
these errors. This completes only the host-materialization prerequisite.
Opt-in CPU compute additionally executes artifact19 runtime table lookups for
divergent buffer and explicit-LOD image/sampler arrays, preserving partial-wave
guards, OOB/default-sampler behavior, rebinding and default CPU/Vulkan admission.
Bridge15 removes fixed256 native recording/resolution and borrowed preparation
storage. Fallible count-sized arrays and deep submission copies preserve
identity/lifetime; original-DXIL300-element buffer/image/sampler arrays execute,
and a native901-row all-null control survives source-pool reset.
Bridge16 now admits native unbounded compute declarations through explicit
borrowed dense extents identified by class/namespace/space/register/count.
Original-DXIL buffer/image/sampler arrays and a second adjacent buffer range
execute explicit300/299/zero extents beside a finite output with partial waves,
independent class OOB behavior, original callback indices, rebinding and guards.
DXC zero-count requirements normalize to UINT32_MAX for retained root coverage.
Missing/duplicate/unknown/finite/malformed/overflowing extents fail explicitly;
counts are not inferred from supplied sparse rows. Bridge17 now records owned
extents from live root/heap geometry and deep-copies them into submission
snapshots. Retained shader class/kind/stride metadata classifies mixed heaps;
executed invalid slots fail through the cooperative callback while dormant
mixed/uninitialized slots remain legal. Native original-DXIL controls prove
owned UAV output, zero extents, full allocation guards, live descriptor changes,
source-root destruction, pool reset, partial failure and balanced lifetime.
The native DDI allocation fixture additionally proves non-null raw buffers and
two-mip R32_FLOAT2D inputs, point/linear sampling, valid live all-class
descriptor replacement, unchanged input allocations and partial failure.
An original-DXIL structured uint3 variant additionally exercises retained
12-byte stride, nonzero element loads and active rejection of an otherwise
valid16-byte-stride descriptor, beside an independently raw sentinel range.
Bridge18 retains original texture kinds and validates live runtime image
base dimensions before metadata preparation. Dormant mismatches remain legal;
accessed wrong-dimension slots fail explicitly. Native DDI arrayness,
component type, plane and multisample compatibility remain separate acceptance.
Bridge19 retains original dynamic sampler comparison modes. Accessed
ordinary/comparison mismatches fail while dormant mismatches remain legal;
ordinary min/max reductions, SampleCmpLevelZero and live comparison-function
replacement execute with real inputs and full guards. Full sampling/root/
volatility/public acceptance remains open.
Finite native table ranges now share accessed class/kind/stride/image/sampler
validation and shader-class storage, while direct roots/static samplers retain
their existing paths. Dormant mixed/uninitialized slots do not reject dispatch;
active type errors fail before reads. Twelve finite real/null-input output
variants and the retained901-row root control cover these scoped semantics.
Complete finite type/volatility/public admission remains open.
Bridge20 retains typed buffer/image component classes (float/normalized, uint,
sint) through requirements and snapshots. Finite/runtime tables validate live
SRV/UAV view formats before metadata preparation, deferring dormant mismatch
errors until access. Original-DXIL `Buffer<uint>` runtime arrays execute real
inputs, valid rebinding, the independent raw sentinel, zero extents and full
allocation guards; active signed-buffer/unsigned-image replacements fail before
reads. Planes/MSAA, format/sampling, volatility and public
acceptance remain open.
Native image-kind checks now reject multilayer1D/2D or multicube views used
by nonarray/single-cube shaders. Array shaders preserve singleton views,
whose public distinction is erased by the DDI. Dormant wrong-shape slots remain
legal; live accessed two-layer2D replacements fail before metadata preparation.
Finite/runtime controls retain real inputs, full guards and balanced lifetimes.
This closes only representable native view-shape compatibility, not plane/
MSAA, complete format/sampling/volatility/public or broader W2 acceptance.
Bridge21 adds checked borrowed2DMS/2DMSArray SRVs using existing CPU interleaved
sample addressing. Original SM6.0 bound handles now retain sample metadata and
reconstruct MSTexture types; load.ms and runtime dimensions reuse the shared
lowering. Original-DXIL uint/float samples, arrays, null/OOB bounds, malformed
geometry, live layout/source updates and guarded inaccessible sources execute
with complete guards. Owned native MSAA allocation/views and public quality
levels remain open; this is a compiler prerequisite, not W2 MSAA closure.
Actual counter operations on non-null structured UAVs now validate through the
existing counter-access guard before missing storage returns zero. Native
counter checks can therefore reject missing resources only on execution.
Ordinary loads and dormant counter branches remain legal; null/OOB/inactive
and unguarded zero/no-op semantics are preserved. Runtime and original-DXIL
partial-wave controls cover live counter removal and accessed denial.
Complete counter/root/volatility/public acceptance remains open.
Remaining: the full runtime format/dimension, volatility/resource-lifetime and
higher-tier public acceptance matrices. Artifact20, WARP KMD ABI, binding tier1
and product FL null remain unchanged.

Native root validation, serialization conversion, owned roots and command-list
snapshots now use count-sized table-range storage, independently of64 root
parameters/DWORDs and the existing static-sampler limit. An81-range table
plus three other tables executes901 finite bindings after caller metadata
mutation and source-root destruction. Late overlap and combined count overflow
reject size/creation without modifying caller private output.
Protocol counts, the existing64KiB serialized-root guard and available memory
still bound preparation; no higher public binding tier is inferred.
Full root/volatility and public higher-tier acceptance remain open.

Artifact20 adds optional accessed-descriptor validation to cooperative compute
guards. Actual buffer/image/sampler operations, including uniform consumers and
unmasked metadata, validate class/physical indices after runtime lookup.
Dormant handles, inactive/OOB indices and samplers beside OOB images do not poll.
Recorded first failures suppress descriptor/data reads; null callbacks and
default OOB samplers retain behavior. Partial-wave CPU fixtures prove the
compiler prerequisite; bridge17 now connects live native heap classification
and extents as described above. Full volatility/lifetime and higher-tier public
admission remain open. Bridge17 appends requirements/callback POD fields;
dispatch bytes, stock WARP KMD, Vulkan advertisements, binding
tier1 and product FL null remain unchanged; W2 stays open.

The shared typed-buffer runtime and Windows bridge 10 execute descriptor-backed
typed SRV component mappings (artifact ABI 15), including post-record updates,
nulls and held execution. Sixteen additional narrow SRV formats reuse existing
decoders with exact physical element geometry. All 25 mapped formats execute
typed UAV loads/stores; descriptor-gated saturation preserves existing Vulkan
integer conversion while matching Direct3D's narrow-store contract.

The private compiler bridge additionally executes borrowed RGBA8 sRGB SRVs
through the shared image decoder, including point/linear sampling, linear alpha,
null/OOB loads and checked pitched layouts. Native texture storage, exact-format
pitched copies and live selected mip/layer views now execute eight owned/reference
2D-array dynamic/static sampler controls, including legal linear border colors,
opaque-black alpha, nulls, replay,
output/upload guards and held recording lifetime. Texture geometry is separate
from typed-buffer admission; sRGB typed buffers and UAVs stay rejected. Broader typeless/format coverage and the full
sampling matrix remain open. Fifty-six further owned/reference normal/held
controls cover dynamic/static 2D-array sampling for R32/RG32/RGBA32 FLOAT,
R16/RGBA16 FLOAT and R8/RGBA8 UNORM. Physical texel sizes, independent
conversion/filtering oracles, default channels, live copies, nulls and complete
guards are checked. Direct3D-only RGBA8 UNORM border quantization preserves
FP32 borders for scalar UNORM, FP16 and sRGB and leaves Vulkan unchanged.
Other formats, dimensions and sampling operations remain open. The complete
product feature level is unchanged.

The same dynamic/static sampler workload additionally executes 256
owned/reference normal/held controls for those seven formats and sRGB in 1D,
1D-array, 2D and 3D views. Scalar coordinates and dimension queries preserve
non-array semantics; volume samples select distinct physical depth slices.
Independent format/transfer-function oracles, complete guards, live copies,
nulls and replay pass without new runtime helpers or ABI fields. Cube-format,
remaining operation/filter/address-mode and broader resource coverage stay open.

Cube/cube-array sampling additionally executes 128 dynamic/static
owned/reference normal/held controls for the same formats, checking all six face
orientations at texel centers, two four-lane waves and selected logical cubes.
Independent physical-face FP16/UNORM/sRGB decoding, default channels, nulls,
dimensions, live copies, replay and guards pass. Cube seam/edge filtering,
remaining sampling operations/formats and general W2 contracts remain open.

Mapped uncompressed typeless texture families now share checked allocation
geometry, typed same-family views and bit-preserving family copies. Typeless
shader views, typed-resource reinterpretation and equal-size cross-family
copies remain rejected. Sixty-four owned/reference dynamic/static scalar2D
controls sample seven filterable formats and sRGB from typeless storage using
typed upload footprints, selected mips, live copies, nulls, replay, held ownership
and complete guards. One hundred further owned/reference normal/held controls
execute 2D-array typed UAV loads/stores for all 25 mapped formats on typeless
storage, with saturation, conversion, default/OOB/null channels and complete
subresource/readback guards. Broader native typeless sampling and
the remaining BC/depth/stencil/plane/MSAA format matrix remain open.

Eight hundred further owned/reference normal/held controls cover all 25 mapped
typed UAV formats on typed and typeless 1D, 1D-array, 2D and 3D storage.
Signed/float resource types now follow shader numeric type in every dimension.
Format-aware extra volume stores preserve saturation/conversion and complete
physical guards, including selected W origins and in-resource access beyond
WSize. Native mapped UAV dimensional coverage is proven; other sampler,
optional format, plane/MSAA and general W2 contracts remain open.

Three hundred eighty-four further owned/reference dynamic/static normal/held
controls sample seven mapped filterable formats and sRGB on typeless 1D,
1D-array, 2D-array, 3D, cube and cube-array storage. Together with scalar2D,
mapped typeless sampling covers all admitted image dimensions using the same
independent format/depth/face oracles and complete guards. Other sampler
operations, filtering/address modes and optional/plane/MSAA formats remain open.

BC1-BC7 typed/typeless 2D-array allocation and pitched copies now use checked
4x4 block geometry, eight/sixteen-byte units and rounded physical tail mips.
One hundred twelve owned/reference normal/held controls preserve exact blocks,
typed/typeless family copies, five selected mips down to 1x1, aligned regions,
public copyable-footprint queries and every readback/upload guard. DDI controls
reject misaligned offsets/extents, short block pitches, cross-family copies,
invalid base dimensions, UAV and 3D compressed allocation. Compressed shader
views/sampling, other formats/planes/MSAA and broader W2 resource classes remain
open; no new decoder or KMD ABI is introduced.

The private compiler additionally maps all fourteen DXGI BC1-BC7 sampled formats
through API-neutral host-side decoding into retained uncompressed mip/array
storage. Block pitches/spans validate before decoding; logical tails clip to
actual texel extents, and original border-channel masks are retained. Borrowed
original-DXIL tests cover point/linear filtering, loads, clamp/wrap/custom border,
sRGB before filtering, transparency/alpha, signed/default channels, HDR, nulls, guards and
concurrent retained pipelines. The decoder path does not admit compressed
buffers or UAVs.

Sixty-four owned/reference dynamic/static normal/held controls additionally
sample BC1 UNORM/sRGB typed and typeless scalar/array 2D SRVs. Selected logical
4x2 tail mips preserve independent RGB565 endpoints, sRGB-before-filtering,
linear alpha and FP32 custom/opaque-black borders. Live descriptor copies,
nulls, dimensions, replay and held teardown pass; readback verifies every source
subresource and physical footprint/upload/output guard. Native BC4-BC7 and cube
views and the broader compressed operation/filter/address
matrix remain open.

One hundred twenty-eight further controls extend that guarded native workload
to BC2/BC3 UNORM/sRGB typed/typeless 2D scalar/array SRVs. Independent explicit
and interpolated alpha oracles retain strict stock/owned parity. WARP BC3 alpha
uses nearest-integer UNORM interpolation; the shared decoder exposes an explicit
policy, with Windows selecting nearest and Vulkan retaining its existing
truncating default. Native BC4-BC7, cubes and broader compressed
sampling remain open.

The 192 BC1-BC3 controls additionally exercise all four color palette codes,
both BC1 opaque/transparent modes and equal-endpoint transparency. Stock WARP
and the authorized reference use a signed delta scaled by 85/256 and floored,
not exact thirds; equal BC1 endpoints select three-color mode. The shared
`BCColorInterpolation::Fixed8` policy selects these Windows semantics while
Vulkan retains its exact-third interpolation and original equality convention.
Independent guarded UNORM/sRGB point/linear samples retain strict tolerances.
Native BC4-BC7, cube/edge/addressing and broader sampling remain open.

Borrowed BC4/BC5 sampling now preserves WARP's normalized16 channel precision.
The shared `BC45Precision::Normalized16` policy interpolates scaled signed/
unsigned endpoint numerators before one truncating division; Vulkan retains
packed8 defaults. Independent seven-step/six-value interpolation, extrema,
signed clamping and missing-channel/border oracles cover all four formats.
This shared precision fix alone is not native-format or W2 closure.

One hundred twenty-eight additional native controls now sample BC4/BC5
UNORM/SNORM typed and matching typeless scalar/array2D SRVs. Independent stock
normalized16 oracles cover seven-step/six-value interpolation, positive/negative
signed values, extrema, raw negative128 mode selection and missing channels.
The existing dynamic/static normal/held workload retains selected tail mips,
live copies, point/linear/custom-border samples, dimensions, nulls, replay and
complete source/footprint/upload/output guards. All 320 BC1-BC5 controls pass.
Native BC6/BC7, compressed cubes and broader sampling remain open.

Another 128 controls extend native typed/typeless scalar/array2D sampling to
BC6 unsigned/signed HDR and BC7 UNORM/sRGB. Independent encoded blocks and
half-bit/UNORM first-row oracles cover six BC6 modes and four BC7 modes,
including subsets, delta/reversed fields, P-bits, rotation, alpha and subnormals.
All 448 BC1-BC7 controls retain complete guards and dynamic/static normal/held
lifetime. Only BC6 HDR arithmetic uses a two-FP32-ULP tolerance above the
existing 1e-6 floor; other float tolerances and exact bytes remain unchanged.
Compressed cubes, broader decode-mode/operation/filter/address/edge coverage
and the rest of W2 remain open.

Compressed cube/cube-array SRVs now reuse the existing physical-face
materialization for all fourteen BC1-BC7 formats on typed/matching typeless
storage. Another 448 dynamic/static owned/reference normal/held controls cover
all six face orientations at point/linear texel centers, selected square 4x4
mips, logical cube dimensions, live view/sampler copies, nulls and replay.
Complete source/readback/upload/footprint/output guards remain exact. Native
DDI tests admit null cube/array descriptions and reject malformed cube counts,
face alignment/ranges, mip ranges and unsupported LOD clamps without modifying
descriptor storage. Compressed UAV/buffer/1D/3D rejection and all ABIs remain
unchanged. Cube seams/edges and broader decode-mode/sampling/resource/binding/
synchronization acceptance still keep W2 open.

Another 224 owned/reference normal/held controls execute all fourteen BC1-BC7
typed/typeless scalar/array2D Load formats with independent first-row float
oracles, component mappings, missing channels, sRGB and selected tail mips.
Negative/upper x, upper y/layer and mip OOB accesses expose WARP's original
format-default alpha for BC4/BC5/BC6, even when the SRV maps alpha to zero.
Windows opts compressed SRVs into the existing OOB-default behavior; the shared
runtime retains the original compressed channel mask after wider decoding.
Null and masked results and Vulkan OOB loads remain zero. Live views, fresh
replay, held lifetime and complete source/physical/output guards remain exact.
Broader sampling/resource/binding/synchronization acceptance stays open.

RG16 FLOAT now reuses the existing shared FP16 conversion and four-byte
geometry through Windows typed buffers and matching R16G16 typeless texture
views. Another 164 owned/reference controls cover typed/mapped buffer SRVs,
buffer UAVs, typed/typeless dimensional texture UAVs and dynamic/static
1D/array, 2D/array, 3D and cube/array sampling. Independent FP16/default/border
oracles, exact stored bytes, live descriptors, dimensions, nulls, fresh replay
and complete guards retain the existing normal/held lifetime coverage.
The current mapped typed-format count is 26 and the filterable uncompressed
count is eight, plus sRGB. Same-byte-size cross-family reinterpretation remains
rejected. Vulkan behavior, advertisements and all ABIs are unchanged; the
remaining W2 sampling/resource/binding/synchronization acceptance stays open.

Another 144 controls execute addressed scalar/array2D SRV loads for the eight
mapped FP32/FP16/UNORM formats and RGBA8 sRGB on typed/typeless storage.
Independent float/half-bit/UNORM/sRGB oracles cover blue/red and forced one/zero
mappings, present/missing channels, selected live mip/layer ranges and
negative/upper x, upper y/layer and mip OOB accesses. Windows now preserves
original-format OOB defaults for uncompressed SRVs as well as compressed SRVs;
missing alpha bypasses mappings, while null/masked and Vulkan results stay zero.
Fresh replay, held recording lifetime and all source/physical/output guards
remain exact. Other dimensions, integer/optional formats and the remaining
W2 sampling/resource/binding/synchronization acceptance stay open.

All eighteen mapped scalar/RG/RGBA 8/16/32-bit UINT/SINT formats now also have
288 typed/typeless scalar/array2D SRV Load controls. Original-DXIL uint4/int4
variants preserve signed output bits. Independent low-bit extraction and
sign-extension oracles cover negative signed values, blue/red and forced
one/zero mappings, missing/OOB alpha, nulls and negative/upper coordinate,
layer and mip bounds. Selected live views, dimensions, fresh replay, held
lifetime and exact complete source/physical/output guards remain covered.
The current 2D Load set covers all 26 mapped uncompressed formats, sRGB and
all fourteen BC formats. Other dimensions/optional formats and broader W2
acceptance remain open.

Another 648 controls extend all 26 mapped uncompressed formats and RGBA8 sRGB
to typed/typeless 1D/array and 3D SRV loads. Dimension-specific bounds cover
negative/upper x, upper array layer or full volume depth and mip ranges;
scalar 1D additionally checks a negative mip. Volume SRVs preserve zero origin
and full selected-mip depth. Existing independent numeric, signed/default/mapping
oracles retain live dimensions, nulls, fresh replay, held lifetime and every
source/physical/output guard. The mapped dimensional Load matrix now has
1080 controls, plus 224 BC 2D controls. Optional/depth/stencil/plane/MSAA,
sampling and broader resource/binding/synchronization acceptance keep W2 open.

Owned initial resource states and both transition before/after masks now share
validation. Combined read-only masks remain legal; writes must be exclusive,
unknown bits are rejected and UAV state requires UAV resource eligibility.
Known unsupported graphics/depth/resolve/video/ray/shading-rate states report
explicit errors rather than being ignored. Normal and split descriptions retain
checked owned subresource selection and existing conservative CPU ordering.
Complete barrier descriptions now survive recording/submission and are
revalidated at execution. Live per-logical-resource/subresource split pairing
checks both states and every selected mip/layer before changing any pending
entry. Unmatched ends, duplicate begins and conflicting normal transitions
report explicit errors. Same-list and cross-submission original-DXIL controls
retain source/output guards, live descriptors, replay and held recording
lifetime; replayed end-only lists receive fresh matching begins.
Recorded copies/atomic primary elements, predication, query resolves,
immediate writes and executed indirect argument/count reads now check
nonempty data spans against pending buffer or physical texture mip/layer
splits. Disjoint subresources, empty spans and metadata queries remain legal.
Indirect maximum bounds remain metadata-validated before count-limited data
access; GPUVAs retain logical-alias bounds without borrowing backing memory.
Executed supported shader buffer/image/counter spans now receive the guards
described below. Supported ordinary state history and promotion/decay now execute
at batch boundaries; broader resource/queue/removal acceptance remains open.
Eight additional owned/reference controls pair texture split transitions across
two lists in one ExecuteCommandLists batch on direct and compute queues.
Fresh matching begins precede end-list replay; held controls release both
list/allocator pairs before execution while preserving source/output guards.

Queue-observed DXGI removal/hung/reset/internal errors now retain the first
device-wide status and wake other queues' readiness waits through a shared
manual-reset event. Completion-side removal propagates even after an earlier
queue-local error. Subsequent queue creation/submissions reject with that
status; normal teardown still drains, while removed submissions skip owned
commands and preserve completion signaling. Existing compiler/DDI controls
hold a second queue's readiness event, bound teardown, verify rejection and
balance context/fence/event references. Bridge13 additionally polls retained
removal before/after workgroups and actual buffer/image/counter accesses inside
a group. Original DXBC/DXIL controls retain zero-group no-poll behavior, first
error precedence, partial-dispatch output and complete guards.

Bridge14/artifact18 now adds opt-in cooperative compute polling at supported
natural shader-loop headers and before/after each wave/barrier region. Owned
WARP dispatches enable it; default CPU/Vulkan modules and group-only borrowed
bridge callers do not. First failures persist and unwind the whole group before
later waves/regions or spill reads; completed writes are not rolled back.
CPU tests cancel a genuinely nonterminating resource-free loop and a supported
uniform barrier loop. Original-DXIL/DXBC fixtures cover long pure loops, earlier
denied accesses followed by pure loops, zero work, positive status normalization,
partial barrier-wave output and full guards. Opt-in compute entries now also
admit pure unconditional self-loops for later cancellation; phase tests preserve
default/noncompute/side-effectful rejection, and a literal self-loop cancels in
CompiledStage. An original-DXC validated runtime-conditioned loop also cancels
despite being genuinely nonterminating for the dispatched group.
General no-exit cycles and rotated/nonuniform barrier shapes remain gaps;
blocking runtime calls and arbitrary native preemption are not provided.
Other removal sources, complete residency/shared/reserved resources, DRED
and broader W2 acceptance remain open.

Returned removal HRESULTs from supported context/fence and heap allocation/
lock/unlock/deallocation/residency callbacks now retain the same first device
cause and wake shared queue readiness events, including failure before any
queue exists. Ordinary callback errors do not remove the device; wake failures
are explicitly reported without replacing the cause. Existing callback tests
exercise all four removal HRESULTs, shared waiters and first-cause preservation.
The real held-queue fixture adds returned context-creation removal, bounded
teardown and subsequent rejection; asynchronous runtime notification is checked
after worker join. This closes only that callback-source slice, not the broader
removal/residency/shared/reserved/DRED or W2 acceptance requirements.

Resource creation/placement and make-resident/evict now return an already
retained removal cause at entry, without new KMD callbacks, private-output
construction, alias publication or successful CPU-metadata residency outputs.
Owned destruction and cleanup retry remain available. Existing fixtures check
all four causes, callback counts, caller/storage guards and balanced teardown.
In-flight operations are not serialized or preempted by these checks; broader
removal/resource and W2 acceptance remain open.

Executed shader buffer and counter accesses now have optional shared CPU
guards after kind/bounds/active-lane/UAV checks. Native callbacks validate
exact live resource/GPUVA/counter spans, not descriptor preparation; inline
constants and inactive bindings remain legal. Failures are explicitly recorded
and returned by the bridge after the group, stopping subsequent groups.
Existing DXBC/DXIL fixtures cover guarded partial waves, inactive CBVs, empty
dispatches and owned pending-buffer rejection/restoration with complete guards.
Bridge11 and artifact16 reject old layouts/artifacts; existing WARP KMD and
default Vulkan behavior remain unchanged.

Executed image texel loads/stores/samples/atomics now reuse optional resource
guards for exact original-resource spans. Guarded BC bindings allocate without
reading source bytes and decode accessed blocks only after successful validation,
with synchronized per-dispatch caching. Empty/denied/dormant protected-source
controls cover all fourteen BC formats. Owned selected-mip five-thread controls
retain independent pending mips, deny actual pending reads, preserve dormant
dimensions and restore reads on matching END with full source/output guards.
Bridge12/artifact17 version the private image callback and descriptor stride,
requiring host/artifact rebuilds without changing WARP KMD or default Vulkan
behavior. Broader W2 resource/queue/removal acceptance remains open.

Supported ordinary state history now tracks actual access roles and physical
subresources within one `ExecuteCommandLists` batch. Normal barriers validate
complete before-state history atomically; COMMON promotion combines eligible
reads without permitting implicit read/write changes or ordinary-texture UAV
promotion. Completion decays only touched buffer/simultaneous/copy-queue/
implicit-read subresources, never between lists or across pending splits.
Owned buffer/texture fixtures cover invalid access/before-state rejection,
whole-range atomic failure, independent mips, empty/unrelated decay, split
retention and explicit serial exhaustion. Matching stock WARP, these checks
are fatal only in opt-in strict mode; by default mismatches execute without
updating history. Selected-mip shader controls now exercise the batch scope.
Broader roots/resource classes/queue/removal acceptance still keeps W2 open.

The shared compiler/runtime and Windows bridge support checked structured
UAV counter views, per-active-lane increment/decrement and bounded uint append/
consume. Public mixed-record controls cover 16- and 32-byte payloads on both
routes and the 2048-byte maximum stride on FeMe; the stock ARM64 JIT crashes
in the latter control. Profile v192 adds eight replay/held controls for
non-uniformly indexed 16/32-byte records on FeMe, with separate branch-selected
stock references. Independent per-view counters must reach eight after append
and return to zero after consume. Lane parity, unordered complete record sets,
every field/padding bit, full guards and uploads pass with late CPU descriptor
copies and append-to-consume GPU heap rebinding with reversed descriptor order
and compensating shader indices. Stock non-uniform selection
incorrectly increments only counter 0; its explicit diagnostic remains outside
the positive reference gates, not counted as parity.
Profile v193 adds sixteen null/bounds controls using the same two-view
16/32-byte fixture. A null UAV produces no append data and consumes all-zero
records, while the live view retains all eight records. Explicit
RWStructuredBuffer counter indices test two-element views: UINT_MAX seeds
wrap to seven after eight increments and return to UINT_MAX after eight
decrements. Per-lane tickets independently witness both complete counter
histories and associate each surviving store and consumed record with its
actual counter index. Exactly two records per view survive with matching
unordered input/output tag sets; every OOB load is zero and every OOB store
preserves guards. Both workloads preserve late copies, reversed heap rebinding,
exact fields/padding, uploads, replay and held lifetime. All 34 original/new record
controls pass. Bounds does not assume opaque Append/Consume overflow storage;
stock uses branches rather than non-uniform parity. Broader payload layouts
and complete counter acceptance remain open.

Profile v194 extends finite/unbounded descriptor promises to TextureCube and
TextureCubeArray SRVs. Resource indices through 299 and sampler indices through
2047 select different physical mips/cube origins. Exact opposite-face samples
cover all six axes; nonconstant texels distinguish point from linear filters,
so both heap rebindings are observable. Separate per-lane dimensions, nulls,
full guards, fresh replay and held lifetime retain scalar oracles. Finite
static/static-while-set read-only data remains separate from volatile UAV data.
Stock divergent cube GetDimensions queries reuse the first active lane's
extent; explicit diagnostics retain that failure. Positive stock fixtures
branch-select only dimension queries, keeping non-uniform sampling and the
same expected values. This is not stock dimension-query parity or complete
W2(a) acceptance; seams and broader filter/address/root matrices remain open.

Profile v195 adds forty finite/unbounded scalar Texture1D/Texture3D SRV
controls. Both routes use the same non-uniform sampling expression, distinct
physical mip contents and exact point/linear line/volume interpolation oracles.
Resource and sampler heaps are independently observable through late updates,
rebinding, nulls, guarded fresh-data replay and held lifetime. Legal static/
static-while-set read-only data remains separate from volatile UAV data.
All eighty v194/v195 image-promise controls pass together; remaining format,
filter/address, root validation and other W2 acceptance are still open.

Profile v196 adds 64 owned/reference texture-state controls. Copy-queue
uploads hand off by a GPU fence to direct/compute/copy consumers of mipmapped
volumes and arrays. Separate submissions check ordinary explicit read-state
persistence and simultaneous-access implicit write/read promotion and decay.
Per-subresource split begins survive submission boundaries; ends occur only
immediately before each mip/layer read, while independent splits remain
pending. Three normal executions change all upload bytes and preserve exact
copied-byte/padding oracles; held execution releases all three lists and
allocators before the producer gate opens. All 190 new/existing footprint and
texture-copy controls pass. Remaining state work includes shader/UAV/alias/
plane histories, broader queue/query/predication/removal combinations and the
other W2 acceptance gates; this does not establish complete W2(d) acceptance.

Profile v197 adds 96 owned/reference NV12/P010/P016 state-history controls.
Committed scalar textures and three-layer placed arrays upload on a copy
queue, then use direct or compute consumers. Independent plane/layer
COPY_SOURCE states or pending split transitions survive a separate submission;
split ends interleave reversed-order readbacks while other subresources remain
pending. Later normalized/integer shader reads, null views, fresh-data replay,
complete staging guards and queue-held three-list teardown pass. All 115
new/existing planar controls pass together. Stock array shader controls retain
the documented luma-only restriction; byte copies still check every plane.
Other shader/UAV/alias histories, foreign sharing and broader W2 acceptance
remain open.

Profile v198 adds 128 owned/reference shader-dependent buffer UAV/alias
histories using original DXIL and SM5.1 DXBC. All four direct/compute queue
pairs, resource/global UAV barriers and named/global placed-buffer alias
barriers pass. Four dependent shader phases cross a GPU-fenced alias handoff;
normal controls replay both lists three times with fresh source tags, while
held controls release both lists and allocators before unblocking execution.
Late descriptor copies, nonzero view origins, partial workgroups, exact
scalar recurrence, full allocation guards and unchanged uploads are checked.
All 128 controls pass together; full regressions pass 4,474 main and 7,123
public cases, including all 7,102 required gates. This closes that bounded
buffer-history slice, not image aliasing, general shader publication or
complete W2(d).

Profile v199 adds 64 original-DXIL mixed-record append/consume controls on
direct and compute queues. Owned and stock routes cover 16/32-byte records,
single/indexed/null/explicit counter-index bounds workloads, normal replay
and held lifetimes. One canonical HLSL source also supplies the existing
SM5.1 controls. The original independent field/padding/tag, counter snapshot,
ticket, complete guard and unchanged-upload oracles are retained. All 98
new/existing record controls pass together. Stock indexed controls retain
explicit branch selection and their known 2048-byte limitation; neither
stock non-uniform parity nor complete counter/W2 acceptance is claimed.
Full regressions pass 4,474 main and 7,187 public compiler cases, including
all 7,166 required inventory gates; no v198 controls are lost.

Profile v200 adds 64 owned/reference original-DXIL and SM5.1-DXBC texture
UAV histories across every direct/compute producer-consumer queue pair.
Four dependent shader phases update mip1/layer1 of a placed R32_UINT 2D
array through resource/global UAV barriers and a GPU signal/wait handoff.
Explicit UAV-to-COMMON and COMMON-to-UAV transitions preserve the
non-simultaneous texture state contract; buffer decay is not assumed.
The scalar recurrence checks all phase results and final texels, every
other subresource/texel, output and transfer guards, and unchanged uploads.
Fresh tagged replay and held list/allocator teardown pass, with owned
root/pipeline definitions also released while pending. All 192 new image
and existing buffer UAV/alias controls pass together. Image aliasing,
other image dimensions/formats and complete W2(d) acceptance remain open.
Full regressions pass 4,474 main and 7,251 public compiler cases, including
all 7,230 required inventory gates; no v199 controls are lost.

Profile v201 adds 128 owned/reference original-DXIL and SM5.1-DXBC
shared-heap texture-alias histories. Two identical R32_UINT mipmapped
arrays occupy the same heap offset with identical placement methods and
null optimized clear values. The documented advanced aliasing model permits
data inheritance for these identical shared-heap textures; both resources
are COMMON at each switch. Each producer and consumer list switches aliases
between its two dependent shader phases through named/global alias barriers.
All direct/compute queue pairs, resource/global UAV barriers, explicit
GPU-fenced handoff, late descriptor copies, fresh tagged replay and held
list/allocator/owned-code teardown execute. The existing independent scalar
oracle checks inherited texels, every other subresource, complete transfer/
output guards and unchanged uploads. All 320 new and existing UAV histories
pass together in 41.62 seconds. Compiler-route and shared prototype harness
object builds pass with strict warnings. This closes bounded same-UMD
shared-heap image inheritance, not foreign shared-resource interoperability,
other image dimensions/formats, general publication or complete W2(d).
The [data-inheritance contract](https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-aliasing-and-data-inheritance)
and [advanced aliasing model](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createplacedresource)
define this workload; public transfer coordinates do not expose foreign layouts.
Full regressions pass 4,474 main and 7,379 public compiler cases, including
all 7,358 required gates among 7,413 registrations. Exactly 128 controls
are added and no v200 controls are lost. W2 remains in progress.

The 2026-12-03 foreign-sharing recheck at commit 1b5d9b10fb6b confirms
an interoperability failure, not merely missing test registration. For each
of `mips`, `array`, `1d-array` and `volume`, the existing separate-process
probe measures these boundaries:

| Producer to consumer | Measured result |
|---|---|
| FeMe to stock WARP | Import succeeds, but imported readback fails the payload/guard oracle. |
| Stock WARP to FeMe | Import returns DXGI_ERROR_DEVICE_REMOVED (0x887a0005), not clean refusal. |
| FeMe to FeMe | All four shapes pass release and guarded replay. |
| Stock WARP to stock WARP | All four shapes pass release and guarded replay. |

Both cross-UMD directions also pass the single-subresource `uint` control.
The eight failing cases and ten passing controls are preserved in
`build-rel\w2-foreign-import-20261203.log`. Reproduce the failing directions
with `warp-compiler-harness --shared-texture-to-reference SHAPE` and
`warp-compiler-harness --reference-shared-texture-to-owned SHAPE`.
The generated passing-gate inventory does not include these unresolved
cross-UMD cases and is not sufficient evidence for W2 closure.

The 2026-12-04 recheck adds first-byte diagnostics without changing the
complete readback oracle or failure status. FeMe-to-stock imports fail on
actual payload bytes, not just guards. All preceding transfer bytes match:

| Shape | First readback offset | Logical location | Expected / actual byte |
|---|---|---|---|
| `mips` | 2048 | Subresource1, mip1, layer0, row0 | 4a / 00 |
| `array` | 2048 | Subresource1, mip0, layer1, row0 | 4a / 00 |
| `1d-array` | 1024 | Subresource1, mip0, layer1, row0 | 4a / 00 |
| `volume` | 1792 | Subresource0, mip0, depth1, row0 | 2e / 00 |

These are offsets within the public transfer buffer, not inferred native
allocation offsets. They do not establish Microsoft's mip/slice layout.
All four inbound cases still return 0x887a0005; the ten same-UMD/single-
subresource controls and all 64 registered shared-texture controls pass.
The exact 18-process failure/positive audit is preserved in
`build-rel\w2-foreign-import-diagnostics-20261204-final.log` and
`build-rel\w2-foreign-import-diagnostics-20261204-final-audit.log`.
No gate was waived, added to the passing inventory or relabeled as passing.
The diagnostic-only change also passes the actual 4,474-case `check-feme`
target; it does not resolve any of these eight sharing failures.

Close the outbound gate with a verified stock-compatible export layout and
independent imported-resource readback. Close the inbound gate with a
verified foreign layout contract or public rejection without device removal.
FeMe's versioned layout trailer does not define Microsoft's foreign layout.
The pinned creation descriptors expose no selective application-sharing bit;
prior E_INVALIDARG and DXGI_ERROR_UNSUPPORTED open-DDI experiments already
produced public device removal. Repeating those returns, guessing pitches
from allocation size, or fabricating an OOM result cannot close either gate.
No new acceptance exception is authorized.

### W2 mirrored sampler format/dimension coverage (profile202)

Implementation 2151eb4a1b60 adds 712 owned/reference original-DXIL controls
for all nine admitted FLOAT/UNORM/sRGB formats with typed/typeless
1D, 1D-array, 2D, 2D-array and 3D views. The existing scalar oracle
distinguishes negative-U mirrored-repeat point samples from mirror-once
linear samples, including format decoding and interpolation. Dynamic
copied sampler heaps and static root samplers preserve selected mips,
layers/depth, live/null views, full output/upload guards, replay and held
recording/code lifetimes. Existing typed sRGB 2D-array controls are reused;
all previous non-mirrored shader coordinates remain unchanged.

All 832 new/existing mirror controls and the compiler shader fixture pass.
The actual `check-feme` target passes 4,474 cases in 553.32 seconds; the
subsequent complete public compiler run passes 8,091 in 1556.05 seconds.
All 8,070 unique required gates among 8,125 registrations have exact
full-run PASS records; exactly 712 controls are added, with no loss of
the prior 7,379 positive controls. Evidence:
`build-rel\w2-v202-mirror-samplers.log`,
`build-rel\w2-v202-check-feme.log`,
`build-rel\w2-v202-public-compiler.log` and
`build-rel\w2-v202-full-audit.log`.

| Remaining sampler gap | Acceptance still required |
|---|---|
| Address axes | V/W edge workloads with independently varying texels; this matrix's edge coordinates exercise U only. |
| Modes and filters | Remaining admitted wrap/filter, comparison and anisotropy combinations; existing bounded controls are not the complete matrix. |
| Cube and resource coverage | Cube seams/edges and remaining admitted format/plane/MSAA combinations; noncube mirror coverage does not establish these. |

Profile202 changes acceptance evidence, not production admission. The
foreign-sharing and isolated-host residency prerequisites below remain
open; W2 is not complete and no additional exception is assumed.

### W2 mirrored volume V/W addressing (profile203)

Implementation 5bfb0020bfaa strengthens the existing 144 typed/typeless
3D mirrored FLOAT/UNORM/sRGB controls without adding registrations.
Signed V coordinates select independently tagged rows1/0 for point
mirrored-repeat and row1 for linear mirror-once. A negative W coordinate
selects depth2 for point mirrored-repeat and depth3 for linear mirror-once.
The first sample still selects depth0/1 with exact quarter-weight U
interpolation. The scalar oracle decodes row tags independently: FP32/
UNORM/sRGB use the existing row increment10, while FP16 uses increment8
in its encoded bits. Source data, nonvolume and non-mirrored coordinates,
null/default channels, guards, replay and held lifetimes are preserved.

The old U-only volume shader fails this oracle on all four tested
owned/reference static/dynamic routes with E_FAIL, not an acceptance pass.
All 832 strengthened/existing mirror controls pass, as do strict compiler
and shared-prototype object builds and the compiler shader fixture.
The actual `check-feme` target passes 4,474 cases in 575.22 seconds;
the subsequent public compiler run passes 8,091 in 1573.54 seconds.
All 8,070 required gates have exact full-run PASS records; the 8,125
registrations and 8,091 positive names exactly match profile202.
Evidence: `build-rel\w2-v203-before-oracle.log`,
`build-rel\w2-v203-mirrors.log`, `build-rel\w2-v203-check-feme.log`,
`build-rel\w2-v203-public-compiler.log` and
`build-rel\w2-v203-full-audit.log`.

This closes bounded 3D V/W mirrored-repeat-point/mirror-once-linear
evidence, not every admitted address/filter combination. Remaining
sampler work includes V edges in other dimensions, other 3D address/
filter pairs, comparison/anisotropy boundaries and cube seams.
The shared 2D-array mirror-float shader also serves BC fixtures, whose
compressed row oracles must be preserved or extended before changing
those coordinates. Production admission is unchanged. Foreign sharing,
isolated-host residency and remaining W2 operation matrices remain open.

### W2 mirrored 2D/array V addressing (profile204)

Implementation 0215d9eabea2 strengthens 288 existing typed/typeless native
2D/2D-array mirrored FLOAT/UNORM/sRGB controls. Signed V coordinates use
the existing independent row oracle: point mirrored-repeat selects rows1/0
and linear mirror-once selects row1. Selected mips/layers, exact quarter
U weights, FP16 versus numeric row tags, null/default channels, guards,
replay and held static/dynamic owned/reference lifetimes remain checked.
Dedicated native array shader variants isolate this workload from the
shared BC shader; the existing typed sRGB array controls are strengthened
and reused. 1D, 3D, BC and non-mirrored behavior is preserved.

Eight old U-only native scalar/array routes fail the strengthened oracle.
All 832 mirror controls pass, as do strict compiler/shared-prototype object
builds and all sampler translation variants. The first actual main run
passes 4,556 cases but exposes 14 Windows CRT link failures in incoming
CPU-linearization C fixtures: bare `printf` declarations lack `<stdio.h>`.
Separate test-only repair f949c52a0ae2 preserves every shader/oracle and
makes all 14 pass. Its isolated before/after reproducer verifies the
same link failure and proper header-based fix; no legacy libraries or
Windows test exclusions are added.

The subsequent actual `check-feme` target passes 4,570 cases in 590.05
seconds; the complete public compiler run passes 8,091 in 1548.24 seconds.
The larger main count includes incoming tests, not sampler registrations.
All 8,070 required gates and all 8,125 registration names are preserved;
the 8,091 public positive names exactly match profile203.
Evidence: `build-rel\w2-v204-before-oracle.log`,
`build-rel\w2-v204-mirrors.log`, `build-rel\w2-v204-stdio-targeted.log`,
`build-rel\w2-v204-check-feme.log` (original failure),
`build-rel\w2-v204-check-feme-after-stdio.log`,
`build-rel\w2-v204-public-compiler.log` and
`build-rel\w2-v204-full-audit.log`.

This adds bounded V-edge evidence for the same two mirrored filter modes,
not the full address/filter matrix. Other admitted combinations,
comparison/anisotropy boundaries, compressed rows and cube seams remain.
Production admission and all foreign-sharing/residency/remaining-operation
closure prerequisites are unchanged; W2 is not complete.

### W2 BC1-BC5 mirrored V addressing (profile205)

Implementation daf6c48c5a0d strengthens 80 existing owned/reference
BC1-BC5 UNORM/sRGB/SNORM 2D-array controls without adding registrations.
The existing native array shaders provide signed V edges: point
mirrored-repeat selects rows1/0, while linear mirror-once selects row1.
Independent color-index, explicit-alpha and interpolated-channel oracles
decode the selected compressed row. BC4/BC5 mirror uploads additionally
rotate channel indices per row; non-mirrored blocks remain unchanged.
Selected mips/layers, null/default channels, complete guards, replay and
held static/dynamic sampler lifetimes remain checked.

All 40 tested old U-only static/dynamic owned/reference shader routes
fail the strengthened scalar oracle with E_FAIL. All 1,728 combined
mirrored/compressed sampler controls pass in 648.56 seconds, including
the 80 strengthened controls, all 832 mirrors, and preserved BC6/BC7
and non-mirrored controls. All 8,070 required gates, 8,125 registrations
and 8,091 public compiler names are unchanged.
Evidence: `build-rel\w2-v205-before-oracle.log`,
`build-rel\w2-v205-samplers.log` and
`build-rel\w2-v205-registration-audit.log`.

The actual `check-feme` target passes 4,570 expanded cases (15 skipped,
10 unsupported) in 615.60 seconds. The subsequent full public compiler
run passes 8,091 in 1505.78 seconds, with exact profile204 positive names
and full-run PASS records for all 8,070 required gates.
Evidence: `build-rel\w2-v205-check-feme.log`,
`build-rel\w2-v205-public-compiler.log` and
`build-rel\w2-v205-full-audit.log`.

BC6/BC7 retain their existing first-row fixtures; their row/edge evidence,
other address/filter combinations, comparison/anisotropy, cube seams and
remaining admitted-operation matrices still need completion. Production
admission and the foreign-sharing/isolated-host residency prerequisites
below are unchanged. W2 remains incomplete.

### W2 BC6/BC7 mirrored V addressing (profile206)

Implementation 2c31a3e618cb strengthens the remaining 32 unsigned/signed
BC6 and UNORM/sRGB BC7 mirrored 2D-array controls. Existing native array
shaders supply signed V edges: point mirrored-repeat selects rows1/0;
linear mirror-once selects row1. Independent row0/row1 half-bit and RGBA
byte oracles exactly match all ten existing FeMeImage BC6/BC7 fixtures.
Encoded blocks, BC6 HDR tolerance, sRGB conversion, absent/null channels,
selected mips/layers, guards, replay and held static/dynamic lifetimes
are preserved. No decoder, resource layout or production admission changes.

All 16 tested old U-only static/dynamic owned/reference shader routes
fail the strengthened scalar oracle with E_FAIL. All 1,728 combined
mirrored/compressed controls pass in 605.95 seconds, including the
32 strengthened controls, all 112 BC mirrors, all 832 mirrors and
preserved non-mirrored/cube controls. All 8,070 required gates,
8,125 registrations and 8,091 public compiler names are unchanged.
Evidence: `build-rel\w2-v206-row-oracle-audit.log`,
`build-rel\w2-v206-before-oracle.log`,
`build-rel\w2-v206-samplers.log` and
`build-rel\w2-v206-registration-audit.log`.

The actual `check-feme` target passes 4,570 expanded cases (15 skipped,
10 unsupported) in 586.36 seconds
(`build-rel\w2-v206-check-feme.log` and
`build-rel\w2-v206-validation-audit.log`).

The complete 8,091 public sweep recorded above belongs to profile205,
not a new full profile206 run. Current public validation covers every
mirrored and compressed sampler control affected by this oracle change.
All fourteen BC mirror formats now have bounded V-edge evidence for
these two filter modes; other address/filter combinations, comparison/
anisotropy, cube seams and remaining admitted-operation matrices stay
open. Foreign sharing/refusal and isolated-host residency/priority
prerequisites remain unchanged. W2 is not complete.

### W2 shared-runtime anisotropic reduction (2026-12-07)

Implementation 2ee11e57cca9 fixes minimum/maximum anisotropic sampling
for 2D and 2D-array images. A shared footprint helper reduces taps
component-wise instead of averaging them; ordinary weighted averaging,
footprint planning, texel offsets and selected array layers are preserved.
The shared 2D filtering path also excludes zero-weight bilinear texels
and zero-weight upper mip levels from minimum/maximum reduction, as
required by the
[D3D12 filter contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_filter).

Three independent numerical JIT regressions fail before the fix and pass
afterward: anisotropic 2D/array footprints, zero-weight texels on either
axis, and integer versus fractional mip weights. Signed channels test
component-wise extrema; weighted controls preserve normal filtering.
The existing anisotropy control also passes. Corrected baseline and
four-case passing evidence are in
`build-rel\w2-aniso-corrected-before-tests.log` and
`build-rel\w2-aniso-final-tests.log`. The initial captures include a test
setup assertion, not valid anisotropic numerical baseline evidence;
both JIT entry points must be registered before resolving either one.

The actual `check-feme` target passes 4,573 expanded cases (1,500 physical
PASS records, 15 skipped, 10 unsupported) in 762.21 seconds, using two
workers, a 900-second per-test timeout and verified FeMe CPU Vulkan
identity (`build-rel\w2-aniso-check-feme.log`).

At clean 2ee11e57cca9, the rebuilt native compiler and refreshed Windows
package pass owned source/device/resource provenance with matching DLL
hashes (`build-rel\w2-aniso-native-provenance.log`). All 2,920 existing
public sampler/comparison/cube controls pass in 1,041.86 seconds
(`build-rel\w2-aniso-public-samplers.log`), including all 1,728 previously
selected mirrored/compressed controls. The 8,125 registrations, 8,091
public compiler names and 8,070 required gates remain unchanged. This
is a targeted production-runtime regression sweep, not a new complete
8,091-case public sweep or new native anisotropic acceptance evidence.

This repairs runtime behavior, not the complete native anisotropic
MIN/MAX acceptance matrix. Other dimensions, addressing/comparison/
anisotropy boundaries, cube seams and remaining admitted-operation
matrices stay open. No profile, registration, production admission,
sharing or residency policy changes; W2 remains incomplete.

### W2 root-signature creation after device removal

The native creation callback returns the retained removal cause before
reserving metadata or publishing a root signature. The regression checks
untouched private storage, the root registry, and exact quota recovery.
Shader and pipeline creation and broader queue-removal coverage remain open.

### W2 pipeline creation after device removal

The native pipeline creation callback returns the retained removal cause
before checking the shader registry, reserving metadata or acquiring a
compiled pipeline. The compiler-backed DDI regression checks the exact error,
untouched private storage, live pipeline/shader counts and exact quota.
Shader creation and broader queue-removal coverage remain open.

### W2 shader creation after device removal

The native shader creation callbacks report the retained removal cause
before registry lookup, quota reservation or compiler-worker launch. The
compiler-backed DDI regression checks the reported error, untouched private
storage, the live compiled-shader count and exact quota. Broader
queue-removal coverage remains open.

### W2 wide-binding fault runs after device removal

Root-signature removal guarding broke the count-sized wide-binding fixture,
whose deliberate execution faults retain a removal and then reused the device
for creation validation. Faulted runs now assert that root-signature creation
reports the retained cause with untouched storage and no published root;
creation validation stays in the non-faulting runs.

### W2 stock render-target and depth-stencil share imports

Stock WARP exports render-target and depth-stencil textures with those bind
permissions and pads each mip's texel width and height up to even values.
Rows are then aligned to four bytes, slices of arrayed textures to 16 bytes,
and subresources to 16 bytes. FeMe now imports these shares without a FeMe
trailer:

- Render-target and depth-stencil bind permissions are accepted but grant
  nothing.
- Allocation-info sizing ignores the resource's output flags.
- D16_UNORM and D32_FLOAT map to their R16 and R32 storage families.

FeMe-owned creation of output resources stays unsupported.

The new gates exercise RGBA8 and R8 render targets and D32 and D16 depth
textures, each single, mipped, arrayed, and mipped-arrayed. They run both
stock-to-stock and stock-to-FeMe, 32 gates in total. Native DDI tests check
the hand-derived padded strides, including R8 array-slice rounding, as well
as pitch refusal, allocation info, and owned-creation refusal. The
shared-texture-process route is used because FeMe cannot export these
resources. Two-plane depth formats and the other stock-only descriptor
variants are covered in the sections below.

### W2 interleaved depth-stencil share imports

Stock WARP stores D24_UNORM_S8_UINT and D32_FLOAT_S8X24_UINT as one
interleaved texel: 4 bytes with stencil in byte 3, or 8 bytes with stencil in
byte 4. Both D3D12 planes address that same padded output geometry. Stock
plane copies move only the plane's bytes. Buffer footprints use R32_TYPELESS
for depth and R8_TYPELESS for stencil, and a D24 depth read zero-fills the
footprint's top byte. FeMe now matches this:

- The formats join the R24G8 and R32G8X24 families with 4- and 8-byte
  elements, two planes each, and stock-padded geometry without a FeMe trailer.
- Subresource queries report the shared plane geometry plus a texel stride,
  offset and byte count. Texture copies walk texels with those strides,
  copying the overlapping bytes and zero-filling the rest of a wider
  destination.
- Footprints in the family's typeless format take the selected plane's texel.
- Imports drop the UAV permission. Interleaved resources refuse Texture3D,
  UAV flags and views, because FeMe has no view of either plane.

The new gates exercise both formats, each single, mipped, arrayed, and
mipped-arrayed, both stock-to-stock and stock-to-FeMe: 16 gates in total.
The stock-to-stock runs establish the expected readback, including the zeroed
D24 X8 byte. Native DDI tests check the padded strides, plane count and texel
access.

### W2 imported share mapping and refused variants

A two-process variant matrix, with the system WARP 10.0.26100.9711 and the
reference WARP 1.0.19 as exporters, settles which remaining variants apply:

- Stock refuses P208, V208 and V408 in D3D12: feature support returns
  E_FAIL and creation returns E_INVALIDARG. D3D11 WARP export of them fails
  too, so there is nothing to import.
- Stock refuses to export custom CPU-visible heaps (write-back or
  write-combine, L0), shared heaps with custom properties, cross-adapter
  buffers and cross-adapter heaps.
- The runtime reports every opened share as a custom write-back L0 heap.
  Stock maps opened buffers. Stock refuses `Map` on imported textures with an
  unknown layout (E_INVALIDARG).

FeMe refused to map opened heaps, so mapping an imported buffer removed the
device. FeMe now creates opened heaps as CPU-visible write-back, matching
stock. The shared-buffer gates now map the imported buffer and compare the
payload. Against the previous package the FeMe import gate fails with
DXGI_ERROR_DEVICE_REMOVED.

Stock exports and imports cross-adapter row-major textures, MSAA render
targets and depth buffers, and 64KB undefined/standard-swizzle textures. FeMe
now opens the cross-adapter textures
([cross-adapter imports](#w2-cross-adapter-row-major-texture-imports)). MSAA
imports depend on W3 multisampling. W4 slice 4 opens the 64KB undefined and
standard-swizzle textures in both directions
([W4 tiled resources](#w4-tiled-resources)).

### W2 cross-adapter row-major texture imports

A private-data dump of stock exports (`D3DKMTQueryResourceInfoFromNtHandle`,
identical on the system and reference WARP) shows what a cross-adapter
row-major texture looks like:

- The allocation flags add write-combine (bit 11) and CPU-visible (bit 21) to
  the usual in-aperture and shared flags. Stock does not set the
  `m_CrossAdapter` allocation bit (bit 9).
- The layout field is 0 (linear), and the pitch is 128-byte aligned (7x5
  RGBA8: pitch 128, 64 KiB allocation).
- Bind flags are shader resource and unordered access.

When it opens the share, the runtime first calls
`CheckResourceAllocationInfo` with the `CROSS_ADAPTER` resource flag and a
`ROW_MAJOR` required layout with a 128-byte aligned row pitch. FeMe refused
both: the flag returned E_NOTIMPL and the pitch was required to be 256-byte
aligned. FeMe now ignores the flag for allocation info and accepts 128-byte
aligned required row pitches. `OpenHeapAndResource` accepts the stock flag
set only for single-subresource 2D textures of non-block, non-planar,
non-interleaved formats, and it addresses them with the allocation pitch.

The process gate `reference-to-owned-shared-texture-process-rgba8-xadapter`
creates the texture in stock and opens, copies and compares it in FeMe. Stock
also runs it stock-to-stock. Both shared texture routes now map the imported
texture and read back each subresource with `ReadFromSubresource`. FeMe and
stock agree on which imports refuse `Map` (depth-stencil shapes return
E_INVALIDARG). The native DDI test covers the allocation-info pitch, and the
heap test covers the open path, the rejected flag sets and multi-mip shapes.
With the old flag test the native test fails.

The probe also accepts `rgba8-64kb-undefined` and `rgba8-64kb-standard`.
Stock exports them with layout fields 3 (linear 64KB tiles) and 6 (standard
swizzle), and the runtime calls `CheckResourceAllocationInfo` with the
corresponding tiled layout. FeMe opens both since W4 slice 4
([W4 tiled resources](#w4-tiled-resources)), and both are gated in every
route.

### W2 cross-adapter heaps (HLK CrossAdapterResource)

The HLK `CrossAdapterResource` class (D3D12Conf, ge_616) passes 151/151 on
stock WARP. FeMe initially passed 1/151. The first FeMe error removed the
device, so most of the failures were cascades. Each fix below matches stock:

- Heaps accept `COHERENT_SYSTEMWIDE`, and resources accept `CROSS_ADAPTER`.
  FeMe storage is already shareable as is.
- `OpenExistingHeapFromAddress`/`FileMapping` opens arrive as cross-adapter
  buffer allocations. The traced flags are 0xa08: bits 3, 9 and 11. FeMe opens
  these as row-major buffers.
- A cross-adapter heap's backing buffer keeps the application's unrounded
  width. Placements may use the whole 64KB-rounded heap.
- `R10G10B10_XR_BIAS_A2_UNORM` joins the 10:10:10:2 cast family.
- RGBA8/BGRA8 sRGB resources may carry UAV permission. sRGB UAV views are
  still rejected.
- Block-compressed and 4:2:2 pair textures may be 3D. Pair formats may use
  committed and placed 64KB layouts without the TILED format bit. Reserved
  resources still need it.

After these fixes FeMe passes 151/151. One gap remains: SRVs of 3D BC and 3D
pair textures are still refused, so only their creation and copies are covered.

### W2 unbound bindings and GPU-based validation (HLK DebugLayerScenarios)

The HLK `DebugLayerScenarios` class passes 608/608 on stock WARP. FeMe
initially passed 49/608. Most tests enable GPU-based validation (GBV), whose
instrumented shaders are large and read descriptors the application never
bound. Each fix below matches stock:

- An unset root argument, an unbound or wrong-namespace register and an
  unbound runtime-sized range all read as null descriptors. Dispatches no
  longer fail on them. A runtime range without an extent has zero
  descriptors, and its out-of-range indices already resolve to null. Type
  mismatches are left to GBV, not the driver.
- A `NULL` CBV view, an unsized CBV and an unbounded array covered by a root
  descriptor or static sampler are accepted.
- Bindings carry a `DescriptorHeapEntry` flag, so GBV's heap-entry reads
  resolve (ABI version 47). Descriptor bytes are deterministic: the binding
  structs have explicit reserved fields, and descriptor slots are zeroed
  before they are filled, so re-creating a descriptor yields identical bytes.
- The compile deadline is 600 seconds instead of 30. Stock has none, and
  instrumented shaders take tens of seconds under load. The deadline is only
  a backstop for hangs.
- Linearize flattens a post-loop diamond that becomes divergent only after
  the loop's exit is masked, even when its arm stores. The store's existing
  mask is narrowed.
- A hull shader's patch-constant function runs as a single invocation, so
  its divergent-looking branches read their condition through
  `WaveReadLaneFirst` and stay uniform. Uniform loop nests with mask-affecting
  operations no longer need a recognized exit check.
- An unbounded range's runtime extent stops at the heap's highest written
  slot, instead of binding every slot of a large heap per stage.
- `CalculateLevelOfDetail(Unclamped)` on `Texture1D`, `Texture1DArray` and
  `Texture3D` lowers to the runtime's 1D and 3D LOD queries. GBV's
  instrumented `SubresourceStateValidation` and `SubresourceLayoutValidation`
  pixel shaders use it.

Sparse descriptor heaps: `BindingInitialized` and `ValidResourceState` write
slots 0 through 500000 of a 1,000,000-descriptor heap. FeMe used to expand
each runtime-sized range into per-slot bindings, about 4.5 million per draw,
which exceeded the 1 GiB budget at `Close`. Runtime-sized ranges now travel
as supplied descriptors only. The worker lays each class's physical heap out
in demand-zero pages (zero is the null descriptor), writes only the supplied
slots, and hands the result to every stage as a materialized
`DispatchStorage`. Finite ranges keep their dense layout.

Two further costs made both tests time out after the memory fix:

- GBV-instrumented shaders reach about 230,000 IR instructions, and the
  greedy register allocator took minutes on them. Functions larger than
  20,000 instructions after optimization now use the fast register
  allocator; the largest compiles in about 5 s.
- Tiled and multisample shadows synchronized far more often than needed.
  Refresh now compares each run with its tile and copies only changed or
  written runs. Barriers skip synchronization when no command ran since the
  last one. A heap counts as directly written only when it holds residents
  other than tiled shadows and the resource created with the heap: an
  application heap's creation resource is the runtime's unaddressable backing
  buffer. A flush marks other shadows stale only if they share a heap with a
  different writer, or are reserved and may alias themselves.

Both tests now pass in about 415 s each; stock WARP takes about 25 s and
20 s. The remaining time is mostly single-threaded compare and refresh of
self-aliased reserved resources.

A per-device compiled-shader cache keeps GBV tests from recompiling the same
instrumented shader repeatedly.

### Full D3DConf_12 conformance reconciliation

A full HLK `D3DConf_12_*` run on FeMe left 222 failures that stock WARP
passes. Each fix below matches stock WARP's source or observed behavior:

- **Barriers and views.** Ranged barriers validate their subresource range
  rather than the whole resource. A typed UAV declared over a raw or
  structured view reads 32-bit elements of the declared class. A DXBC
  structured buffer records its stride, so a root descriptor without a view
  still learns it.
- **Heaps and allocations.** Resources may be placed in small (4 KB aligned)
  heaps. `GetResourceAllocationInfo` reports kernel-mode allocations the way
  stock does. Tiled atomic copies refresh their shadows. Descriptor-heap
  locks follow one order, which removes a queue/descriptor deadlock.
- **Nodes and queues.** A nonzero single-node `NodeMask` is accepted. Any
  pipeline may be bound on any command list type; stock does not reject a
  PSO by queue type.
- **Root signatures.** Descriptor-table ranges of different classes may
  overlap, and amplification and mesh stages honor their deny-root-access
  flags.
- **Copies.** Partial copies between multisample textures (ProgrammableMSAA)
  copy the requested region only.
- **Shaders.** Several Linearize fixes:
  - Nested-cycle mask phis survive until the enclosing cycle has narrowed
    them.
  - Loops containing volatile or atomic accesses keep their guard.
  - Patch-constant conditions built from loads stay uniform.
  - A single-invocation patch-constant function keeps its uniform CFG
    instead of being linearized. Flattening it computed an inner loop's
    masks from `true` rather than from the enclosing switch case, so
    ray-query atomics ran for unselected cases (`RayQuery` `SkipFlags`).

  A noreturn any-hit shader returns after lowering.
- **Memory budget.** The automatic device budget is half of physical memory,
  so large copies and overlapping-resource tests fit, as they do on stock.
- **Ray tracing.** Acceleration-structure builds read only position bytes,
  so packed XYZ vertices of four-component formats are accepted.
- **Mask-less image queries.** `QueryLevels`, `QuerySamples` and the other
  mask-less image queries carry their flattened region's live mask as a
  `feme.divergence.mask` bundle. SIMDize validates their descriptor only for
  the lanes that reach them. GBV guards a destroyed `Texture2DMS`'s
  `GetDimensions` with a branch; the query used to be validated for every
  lane and removed the device (`DebugLayerScenarios`
  `NonResourceStateValidation`).

One failure is environmental:
`MeshShaders2::GenericProgramRayQueryMeshWithAmplification`. The test builds
its acceleration structure on the hardware device, and that build crashes
inside the NVIDIA user-mode driver (`nvwgf2umx.dll`) before WARP or FeMe runs.
Stock WARP crashes the same way, and also fails the other three RayQuery
mesh tests on this host.

The final full run has 2455 tests: 2148 passed, 198 skipped, 99 failed and
10 blocked. Nine failures are FeMe-only. In isolation, four of them pass
(`CrossAdapterResource::CopyStdSwizzle2D` sets 6 and 7,
`ResourceBindingAdditional::RelaxedCasting` and
`TimingData::BundleMarkersDisabled`); they fail only under full-suite load.
Besides the mesh test above, whose crash also drops that class's `LeakTest`,
the remaining ones are accepted deviations:

- **`LatestUMDVersions::ConsistentWDDM2_4Support` and `2_7Support`.** Both
  create a D3D11 device on the adapter, and FeMe has no native D3D11 DDI,
  which is a separate scope decision.
- **`TimingData::TimestampRange`.** Stock WARP writes per-call timestamps into
  DXGK history buffers and submits them to the kernel with
  `pfnSubmitCommandCb` or `pfnSubmitHistorySequenceCb`; dxgkrnl then emits the
  history-buffer ETW events that the test requires. FeMe executes command
  lists in user mode and never submits DMA buffers, so no such events exist.
  Stock fails four of the other history-buffer tests on this host as well.

`WorkGraphs::RootSig` sets 0 and 1 also fail on FeMe, but stock WARP crashes
the test host there, so they have no stock baseline.

### W2 worker job-bounded memory (routing A)

Under compiler routing decision A, the worker's job limit bounds the worker's
own memory, so the device cap no longer charges for it. The supervisor stopped
reserving the 256 MiB worker window. Startup-image pinning and inspection
still verify and pin the worker image and its 16 dependency DLLs, but they no
longer charge their extents: an 87.6 MiB image, a 10 MiB stack reserve, about
108 MiB in total, plus the parent inspection mapping. `CompilerStartupImage`
keeps metered mode (`ChargeExtents`) for its unit tests. The device cap still
charges the artifact arena, supervisor scratch, shared transport, process
attributes, and transported parent results.

As a result, the 4 MiB public submission fixture and the eleven-phase memory
fixture now run under the service:

- The submission gate needs no 1 GiB override and no shared-import pre-fill.
- Under the service, the memory gate requires the parent executable-arena,
  reflection, and shader-adoption denials instead of in-process JIT mapping,
  native reflection, and groupshared construction diagnostics.
- The service compiler gate reaches its initial denial using 64 KiB shared
  owners after the coarse fill. It retires those calibration owners before the
  recovered dispatch.

Isolation tests check that the supervisor leaves the worker window and startup
extents uncharged and that charged denial and rollback are exact. The service
package passes all five admission/quota gates. Service groupshared quota proof,
the persistent per-process worker, and default routing remain open.

### W2 persistent serialized worker (routing A)

The runtime service now compiles through one persistent worker per process.
Protocol version 15 adds a `PersistentControl` mapping. The worker started
with `--persistent` waits for each job's transport handle, serves it, closes
it, and acknowledges idle. The supervisor serializes jobs under a process
lock. For each job it charges and duplicates the transport, re-verifies the
loaded image, stack and job membership, and then requires an idle
acknowledgement with one active process and an advanced job count. The
control mapping, events, job object and session state are fixed per-process
overhead and are not charged. Job kill-on-close ends the worker at process
exit.

Any unclean result retires the worker: exit, failed verification, timeout,
or worker out-of-memory. If retirement cannot be verified, the session is
leaked and its image pins are retained. A worker out-of-memory on a reused
worker is retried once on a fresh worker, so earlier jobs' heap growth cannot
fail a later compile. A transport close failure after an idle acknowledgement
retains that transport's charge, as the one-shot route does.

The worker job limit is now 1 GiB rather than the earlier experimental
256 MiB. The maximum-stride (2048) record-counter compute shader is a
7,375-word program whose compile peaks at 444 MB of private commit, so it
failed with `E_OUTOFMEMORY` on both one-shot and persistent routes. Both
stride-2048 record-counter service gates now pass. Isolation tests cover
reuse (same process id), relaunch after an external kill with an unchanged
budget, and retirement. Default service routing and the service groupshared
quota proof remain open.

### W2 service groupshared quota dominance

Public pipeline creation under the service compiles first and only then
reserves pipeline groupshared workspace. The native service fixture now
binary-searches the smallest headroom at which the groupshared shader
compiles. It then measures the retained shader charge and the exact pipeline
charge. The compile peak (656,368 bytes) exceeds the retained shader
(394,208 bytes) plus the pipeline charge plus the largest legal groupshared
extent (32 KiB). So for this fixture, any budget that admits the public compile
also admits its groupshared workspace, and public over-cap creation is denied
cleanly at the compile phase (covered by the service compiler admission
gate). The fixture fails if a compiler change lets the released compile
transients drop below that margin. The existing exact one-byte pipeline-phase
denial and recovery check remains. This closes the service groupshared quota
proof; default service routing remains open.

### W2 default service compiler routing

The standalone interposition package now defaults `FEME_WARP_COMPILER_SERVICE`
ON. A package built with a compiler DLL uses the runtime-only DLL and the
persistent job-limited worker unless the legacy in-process compiler is
requested explicitly with OFF. The capability profile reports
`compiler_backend` `admitted-worker` and `compiler_policy_final` true for the
service, and false for the legacy package. Supplying the compatibility DLL
under the default fails configuration with a pointer to the OFF setting.
Configuring without a compiler DLL still builds only the prototype harness.
The selected worker policy, job-bounded memory, persistent worker and
groupshared dominance slices above are the prerequisites. The full
service sweep passed 11,011 of 11,011 gates.

### W2 compiler worker retirement

The supervisor reuses verified worker job retirement during cleanup instead
of querying again and possibly retaining quota on a redundant query failure.
Early exits still require join and retirement before releasing worker charges.
Production compiler routing, public pipeline groupshared denial, and complete
worker address and retained compiler lifetime accounting remain open.

### W2 worker relocation bookkeeping

The worker allocates its COFF section table from the measured section count
before requesting the parent arena or mapping relocation storage. Recording
a mapped section no longer grows a vector. Live relocation managers link
through their existing objects rather than a separately allocated registry.
Other compiler allocations and worker address lifetimes remain open.

### W2 worker reflection staging

The compiler worker sizes the complete reflection payload before allocating
and constructs range records, sorted requirements, indices and metadata in
one buffer inside the worker's existing committed-memory limit. The wire
format and parent admission are unchanged. This removes staging growth, not
the remaining compiler construction and lifetime accounting.

### W2 compiler reservation measurement

The supervisor rechecks the original worker stack reservation at readiness
and successful compilation completion, while the worker is parked and before
artifact adoption. Native coverage requires the same charged extent and
allocation base at both checkpoints. Additional stacks and transitions
between snapshots remain outside this check.

Worker reservation measurement rejects free addresses instead of counting
free pages as a live allocation. Native controls verify rejection of a free
address and measurement from inside a reservation containing both reserved
and committed regions. This hardens extent checks without closing broader
worker thread and address lifetime accounting.

### W2 descriptor copy scratch

CPU descriptor copies validate all ranges before writing, then copy directly
between the validated ranges without temporary descriptor storage. The
[D3D12 binding specification](https://microsoft.github.io/DirectX-Specs/d3d/ResourceBinding.html)
excludes overlapping source and destination ranges. Native tests cover
split and gathered ranges, a zero-sized range, and rejection of an invalid
later range without changing the destination. Other binding and residency
acceptance remains open.

### W2 object creation after removal

Query and descriptor heap creation return the retained device-removal
cause before quota reservation or object publication, as resource heap
creation already does. Native tests verify unchanged private storage,
registries, and quota after rejection. Other object creation and general
removal wakeup coverage remain open.

Command pool, recorder, and command list creation now also reject the
retained removal cause before reserving quota or publishing an object.
Native regression checks cover untouched private storage and live counts.

### W2 resource state-history admission

Committed and placed creation and shared import now allocate split and
execution history before publishing the resource. Native failure injection
verifies that each path rolls back quota and that first access and first
split execution still succeed when history allocation is denied. This
removes those allocations from execution; it does not close the remaining
resource-state or residency matrices.

### W2 shared-texture allocation reporting

The KMT debug allocation query reports the full backing extent, including
the private layout trailer for versioned shared textures. Resource access
still excludes that trailer. Native coverage compares the reported extent
with the KMD allocation size on creation and import, including imports
without a trailer. This does not resolve the unknown foreign-layout contract.

### W2 planar cache-barrier ranges

Finite cache-barrier ranges targeting a single row-major NV12, P010 or P016
subresource now stop at its selected plane's padded rows. The array-layer
stride includes both planes and cannot bound either one. Native tests cover
both planes across two layers, accepting the last byte and rejecting the
first byte past the plane. Whole-resource ranges and non-planar bounds are
unchanged.

### W2 query resolve byte offsets

The native query resolve uses a 64-bit byte offset for each result, matching
the 64-bit range checked at recording and execution. This prevents a result
past 4 GiB from wrapping back into the beginning of a valid destination
range under an explicit large budget. The focused public query and
predication suite exercises ordinary ranges; it does not allocate a 4 GiB
fixture on the shared host.

### W2 worker completion image admission

The admitted worker supervisor now checks identity and full mapping extent
again at a successful result, while the worker is parked and its startup
allowances are still held. Without an inventory change this check found
`bcryptPrimitives.dll` loaded after startup on Windows x64, and correctly
rejected the result before adoption. The launcher now pins and measures
that dependency and inspects its import closure before creating the worker.
The successful-result check is covered by the worker isolation test.

The startup and completion checks are snapshots. They do not account for
transient image mappings between those checks, additional stacks or other
address lifetimes, or finalize production compiler routing.

### W2 native service groupshared admission

The compiler-free native DDI fixture now compiles a groupshared DXIL shader
via the admitted worker, then measures the PSO charge after that worker has
retired. One byte below the measured charge must fail at the actual
groupshared workspace reservation, leaving private pipeline storage
untouched, the shader live, and the ledger unchanged. Exact headroom admits
the same PSO and fills the budget; retirement restores the pre-test charge.
This isolates the native pipeline allocation phase without releasing any
live worker liabilities. It does not replace the required public PSO quota
test: public creation combines the transient compiler and PSO phases.

### W2 public service dispatch and submission quotas

Service profile249 adds a public dispatch gate that compiles each pipeline
before applying memory pressure. At the explicit 1 GiB fixture cap, known-layout
shared imports retain quota without allocating a new backing for each owner.
Bounded upload and timestamp-query holders then reach the actual runtime
workspace, compiler workspace, and CPU dispatch heap failure sites. Each
command-list `Close` must return `E_OUTOFMEMORY` without removing the device.
After retirement, the retained pipeline must execute four fenced replays with
fresh data. The final replay is held while the public list, allocator, and
pipeline references retire. Each case checks the separate shared payload,
guards and backing recovery.

The existing public submission gate also runs under the service. Originally
its 4 MiB fixture could not initialize an admitted worker, so the service used
a 1 GiB cap with shared-import pressure. Since [job-bounded worker
memory](#w2-worker-job-bounded-memory-routing-a), it runs at 4 MiB. The same
immutable recording and queue-cell failure/recovery checks
execute, including two guarded copies on separate queues.

This adds acceptance evidence, not a policy change. Default routing and the
compatibility eleven-phase gate are unchanged. The service compiler sweep
also requires the actual parent control-block admission diagnostic, already
reproducible at the fine metadata boundary. Service groupshared quota proof,
complete construction/lifetime admission and
production routing, unknown foreign layout handling, and the remaining W2
operation matrices are still open.

### W2 CPU dispatch heap quota boundary

The public memory-admission and service dispatch-admission gates stopped
reaching the CPU dispatch heap denial on both compiler routes. The runtime
still reserves the heap correctly; the fixture's fixed 335-slot query slack
had drifted. Close admits the runtime workspace (856 bytes here), compiler
workspace (616), compiler dispatch arrays (512), CPU dispatch heap (120) and
then two immutable recording cells (40 and 56). Each timestamp slot is 16
bytes. Slack 335 left 504 bytes after the two workspaces, 8 bytes short of
the arrays charge, so the third case repeated the array denial. The same
`dispatch workspace admission failed` text hid the miss.

The CPU heap case no longer uses a fixed slack. With the device under the
same holders, it scans down from 64 slots above the compiler-workspace
slack. Each attempt records a dispatch, closes the list, and rebuilds the
allocator and list. The first clean `E_OUTOFMEMORY` marks the boundary;
these attempts fail only on the trailing recording cells, never the heap.
The final case removes ten slots below the last admitted Close, inside the
7-13 slot heap window. Its only possible denial is the heap reservation, so
earlier charges can grow without breaking the case. Each attempt still
requires a healthy device and clean OOM or success.

Both service-package gates now pass, as does the in-process
`owned-memory-admission` gate. The final denial reports `request=120`, prints
`CPU dispatch heap admission failed` once, and the existing allocator/list
recovery and held replays still pass. Driver and runtime admission code are
unchanged. This closes finite-list row c12.

W3 broke both gates again without an admission bug. Stream-output queries
(slice 6) added a `Storage` counter to every query slot, so a timestamp slot
now charges 24 bytes, and the runtime dispatch workspace grew to 864 bytes.
The fixture's 16-byte slot counts then overfilled the budget at "Admit
retained query storage" and moved every later quota window. The driver
charges the larger slot correctly, so only the fixture changed.

The fixture now measures the slot charge instead of assuming it: replacing a
64 KiB upload holder with a 128 KiB one changes only the 64 KiB-aligned
backing, and the drop in query capacity gives the slot size. Retained query
storage uses three quarters of the measured capacity, and the remaining fixed
windows keep their original byte sizes. Each dispatch workspace case
binary-searches the smallest admitted Close slack. It then backs off by the
reservations after its target plus half the target, so each denial lands in
the middle of the runtime workspace, compiler workspace or CPU heap. Earlier
charges may grow freely, and any listed reservation may drift by up to half
its size. The in-process groupshared case also locates its last admitted
pipeline creation and denies in the middle of the 32 KiB groupshared
reservation. On the worker route, parent-side charges already deny that
pipeline, as before. The denials report `request=864`, `616` and `120`, and
in-process `32915`.
### W2 public parent reflection/adoption quotas (checkpoint308)

Commit61d72409a502 extends the separate service compiler quota control,
without private-ledger access or changing the old eleven-phase gate. After
coarse recovery, imports of a second64KiB backing reach parent reflection
denial. At most1024 public timestamp-query owners then binary-search the
last successful compilation count; exactly one additional owner must cause
clean OOM/null output, and retiring only that owner restores success.
The recovered program dispatches with remaining fine owners live, followed
by the existing retained-payload/guards/fence/backing-recovery oracle.

The SDK experiment first reaches a genuine65544-byte MetadataReserve denial
at26 fine imports and recovery at25. Query refinement independently finds
321 denied/320 recovered; actual712/104/72-byte failures reach parent
ownership/adoption. The integrated fixture finds296 denied/295 recovered,
with five actual parent-reflection and three parent-adoption failures.
These are observations, not hardcoded expected owner counts or policy limits.
Worker/startup liabilities remain held through the supervisor completion
observer; diagnostics preserve original errors, rollback and ownership.

Service profile247 extends the same gate, retaining default profile244 and
compiler_policy_final=false. Initial public quotas pass2/4.08s, ordinary
service raw/DXIL3/1.35s and compatibility sharing/quota/commands3/1.43s.
Actual committed check-feme passes six affected startup/native/raw-DXIL/
vertex/runtime fixtures23.29s; committed service quota/raw-DXIL5/5.08s.
All three source revisions match61d72409a50219339fb1614d79c15a9efe5ad4a4,
packaged DLL/worker hashes match main, and actual final runtime/native
frontend links remain compiler-free. Both inventories have all unique
required gates backed by generated tests (10956 default/10957 service).

Evidence: `build-rel\feme-w2-service-compiler-{fine,metadata}-probe.log`
and `build-rel\feme-w2-parent-adoption-{focused,public,public-trace,smoke,
legacy-public,committed-focused,committed-public,committed-trace,
provenance,worker-revision,final-links}.log`. Latest complete check-feme
remains checkpoint304's4620/906.47s; this is focused evidence.

This closes the missing public parent-reflection/adoption denial proof,
not every equivalent service quota phase or final worker policy. Continue
executable-arena and operation quotas, all loader/construction/thread/address
lifetimes, production routing, unknown-layout contract and remaining W2
operation matrices before claiming milestone completion.

### W2 public service compiler quota phases (checkpoint307)

Commit2eede7c634fe adds a separate service-only compiler-admission gate,
reusing checkpoint306's public shared-buffer oracle and low-backing owners.
The explicit1GiB fixture cap permits initialization; imported owners then
retain quota and the real payload across actual public pipeline failures.
Require E_OUTOFMEMORY, null pipeline and healthy device before/after eviction
and residency. Retire owners in bounded4MiB steps until compilation succeeds,
then require native dispatch, bounded fence, no in-process FeMe compiler DLL,
retained193-byte payload/3904-byte guards and backing recovery.

The initial SDK-only experiment observes91 clean compiler denials:
63 private-window,21 inspection and7 final startup-image requests, recovering
with162 owners. The integrated trace observes94 denials (66/21/7), retires92
owners and passes all execution/payload/recovery assertions. Diagnostics are
emitted only at the three actual failed admissions, preserving original
results, callback snapshots and cleanup; no legacy JIT/reflection markers
are synthesized.

Service profile246 adds exactly the separate gate; default profile244 and
compiler_policy_final=false remain. Both retain the old eleven-phase gate,
its13 required strings and180-second timeout. Registering a second180-second
fixture exposed duplicate generation of its shared lit configuration; generate
that configuration once per directory/timeout, preserving both tests.
Compatibility sharing/quota controls pass4/71.51s, including the complete
eleven-phase gate; service quota controls pass2/1.89s and raw/DXIL execution
passes3/1.31s.

After rebuilding committed source and refreshing both packages, actual
check-feme passes all six affected startup/native/raw-DXIL/vertex/runtime
fixtures in23.41s. Committed service quota/raw-DXIL controls pass5/2.84s.
All three revision exports match2eede7c634fe8e4e3b69661718d0b1df6b3de059;
packaged DLL/worker hashes match main. Actual final runtime/native frontend
links exclude compiler/IR/ORC/Object and the compatibility import library.
Inventories contain10956 default and10957 service unique required names,
all backed by generated tests; this is not complete public-suite execution.

Evidence: `build-rel\feme-w2-service-compiler-coarse-probe.log` and
`build-rel\feme-w2-service-phase-{focused,package-build,
package-build-fixed,public,public-trace,legacy-public,smoke,
committed-focused,committed-packages,committed-public,provenance,
worker-revision,final-links}.log`. Preserve the initial duplicate-generation
failure separately. Latest complete check-feme remains checkpoint304's
4620/906.47s;307 adds focused evidence, not another complete run.

Parent-adoption denials need finer public holders around the coarse recovery
boundary; do not assume window/startup allowances retire before adoption.
Other equivalent service quota phases, final loader/thread/address/default
worker policy, unknown-layout import/refusal and remaining operation matrices
still block W2. The old four-MiB service fixture remains unaccepted.

### W2 public shared-import quota holders (checkpoint306)

Commit5183a0a094b8 adds the independently named
os-routed-warp-compiler-owned-shared-quota-admission gate, reusing the actual
shared-buffer copy/fence oracle. One4MiB known-layout backing supplies
distinct opened owners until clean public E_OUTOFMEMORY, null output and a
healthy device; retiring one import must admit a replacement before the
original source retires. Actual execution then preserves193 payload bytes
and3904 guard bytes, and retiring imported/recorded owners permits fresh
backing admission.

The fixture explicitly selects16MiB in the compatibility package and1GiB
in the experimental service package, not a new product/default worker policy.
Profiles244/245 add exactly this gate and keep compiler_policy_final=false.
The existing eleven-phase memory-admission identity, all13 required strings
and its generated180-second timeout remain unchanged in both packages.

A separate SDK-only probe first verifies two legacy imports with unchanged
8212480-byte private usage, and254 service imports with private usage rising
4939776 to5480448 bytes, only528KiB. Both use the same small backing, real
payload/guard copies, bounded fences, clean denial and retirement/recovery,
without private-ledger access or large distinct-backing pressure. An earlier
explicit-transition/alias-barrier setup failed Close and remains separate
unclassified probe evidence, not a passing result or a diagnosed provider bug.

The integrated service selection passes8/2.12s; compatibility passes9/65.58s,
including the complete legacy quota gate and all existing shared-buffer/
heap owned/reference controls. An earlier service run passed its actual
quota/copy/recovery operations but failed the old fixed native-audit total.
The final exact heap/residency expectations derive from successful public
imports, not observed private counters; map/unmap balance, paging queue,
clean destruction and execution checks remain strict.

After rebuilding committed provenance, service quota/command controls pass
2/1.56s and compatibility quota/export controls pass2/1.29s. All three source
revisions match5183a0a094b89250e7017f242ce2a8ddbeb605f6; both package
DLL/worker hashes match main and the actual service shim link remains
compiler-free. Generated inventories have10956 unique required gates,
including exactly one new alias gate, and every required name has a generated
test. This is inventory validation and focused execution, not a full public
suite pass.

Evidence: `build-rel\feme-w2-shared-quota-{legacy-probe,service-probe,
invalid-alias-barrier,before-audit-update,service-tests-fixed,
legacy-tests-fixed,committed-service-tests,committed-legacy-tests,
committed-provenance,final-link}.log`. The most recent complete check-feme
remains checkpoint304's4620/906.47s; checkpoint306 changes the standalone
public fixture, not the native compiler implementation.

This establishes low-distinct-backing public quota holders. It does not
replace the still-failing four-MiB service compiler quota, prove equivalent
worker/inspection/startup/adoption denial phases, approve final worker
policy or close the remaining W2 lifetime/operation/import/refusal gates.

### W2 caller-admitted dependency paths (checkpoint305)

Commita112f1ab0ecc replaces the startup dependency resolver's remaining
32768-wchar path array with captured-callback TransportStorage. Its65536-byte
rounded backing is admitted before path resolution; the65544-byte charge
retires after pinning/identity processing, not as retained child backing.
Keep this temporary separate from the already formatted worker command,
preserving command contents and original error ordering.

Direct startup controls verify the exact first request, actual OOM/non-OOM
denials, untouched unpublished image state, callback snapshots despite source
descriptor poisoning, full rollback and subsequent successful initialization.
The generic callback fixture now denies dependency-path and inspection
admissions independently. Existing real mapping/growth/failed-unmap controls
retain their exact charge assertions while allowing the additional live path
during import parsing; final pre-create and retained-child totals do not gain
this already retired temporary.

The actual focused check-feme target passes6/22.22s; after the functional
commit, the same six startup/native/raw-DXIL/vertex/runtime fixtures pass22.59s.
Four refreshed service execution/metadata controls pass5.26s and the default
compatibility export/provenance control passes1.04s. All three source-revision
exports matcha112f1ab0ecc99750fbf46a54e1958a5e72b81c4; both packages' DLL and
worker hashes match the main binaries. Actual final runtime/native/shim links
remain compiler/IR/ORC/Object-free.

A direct public service command control also executes successfully with
three actual worker launches and no in-process FeMe compiler DLL. Measured
startup extents are87621632 image bytes,10027008 stack bytes and107216896
root/dependency image allowance. These are this build's evidence, not fixed
product limits or final worker policy.

Logs are `build-rel\feme-w2-dependency-scratch-{focused,committed-focused,
public,legacy-public,provenance,final-links,public-trace}.log`. The most recent
complete suite remains checkpoint304's4620/906.47s; do not describe the
six-fixture305 selection as another complete run. Final worker policy,
loader/thread/address lifetimes, equivalent service public quota phases and
the other W2 operation/import/refusal gates remain open.

### W2 caller-admitted supervisor scratch (checkpoint304)

Commit81f5754c956c replaces three independent maximum-length wide stack
buffers with one caller-admitted TransportStorage allocation. Command
formatting and suspended/loaded image-path verification borrow its checked
span sequentially. Admission occurs before the private worker window and
native job/process resources. The rounded backing is65536 bytes, with a
65544-byte ledger charge including its reservation token.

Actual OOM/non-OOM first-scratch denials preserve the original error,
make exactly one admission request and restore the whole ledger. Existing
callback traces, exact pre-create totals and one-byte-short worker/startup
controls now include that liability. Failed-join retained totals deliberately
exclude the parent-only temporary, while keeping uncertain child backing,
transport, startup allowance and pins retained.

Five focused integration fixtures pass17.64s. The actual complete committed
`ninja check-feme` passes4620 cases in906.47s:4646 discovered,15 skipped,
11 unsupported, no failures. The earlier related sweep was cancelled after
exposing outdated fixture totals, not counted as a completed failing run.
Logs are `build-rel\feme-w2-supervisor-scratch-{focused,suite}.log` and
`feme-w2-supervisor-scratch-before-fixture-update.log`.

Both standalone packages were refreshed from that committed build. All three
revision exports match81f5754c956c05074ee03cb9af77c99b5cfcb224, and packaged
DLL/worker hashes match the main binaries. Actual final runtime DLL, native
frontend and public shim links remain compiler/IR/ORC/Object-free. Four
service execution/metadata controls pass5.04s; six default public controls,
including the unchanged eleven-phase quota gate, pass74.27s without a timeout
override. Evidence is in `build-rel\feme-w2-scratch-{provenance,final-links,
service-public,legacy-public}.log`.

This closes the bounded shared supervisor-scratch change, not PE dependency
path storage, complete construction/loader/thread/address accounting, final
worker policy, equivalent public service quotas or the remaining W2
operation/import/refusal contracts. W2 remains incomplete.

### W2 opt-in runtime-only public package (checkpoint303)

Commit5d45477a539a adds FEME_WARP_COMPILER_SERVICE to the standalone
interposition build, default OFF. An explicitly selected separate build uses
the true runtime DLL/import library and sibling worker, not a renamed legacy
DLL. Wrong-module and mixed-directory configurations reject before building.
The public harness verifies the exact seventeen runtime exports, module path,
revision and absence of the in-process FeMe compiler DLL; legacy mode retains
its twenty-one-export audit. Schema243 identifies the experimental backend
and actual module, with compiler_policy_final=false; default schema242 and
its legacy route remain unchanged.

Twenty-two distinct public controls pass: five owned/reference/refusal
controls in1.67s, seven raw/DXIL command/root/fence controls in20.45s and ten
image/sampler/counter/indirect controls in10.14s. These include wide transported
image metadata, comparison and large static samplers, FP16 cube arrays,
guarded replay and held ownership. Actual shim, runtime-DLL and native-host
links exclude compiler/IR/ORC/Object and the compatibility import library.
The harness can intentionally load independent D3DCompiler/DXC or Vulkan;
no claim excludes those separate compilers from the application process.

After rebuilding committed provenance, all three revision exports match
5d45477a539ad75bf319649a547aa3290b0bdf77. Runtime/worker and legacy/worker
package SHA256s match their main-build binaries. Four affected service
execution/metadata controls pass5.52s, and all six default public controls,
including every eleven-phase quota requirement, pass77.14s. The actual
check-feme target's final six integration controls pass18.27s after revision
refresh. Evidence is in `build-rel\feme-w2-service-{public-smoke,
public-execution,public-metadata,committed-public,provenance}.log`,
`feme-w2-legacy-committed-public.log` and
`feme-w2-native-committed-final.log`.

The experimental package's unchanged four-MiB quota fixture fails before
device creation: the initialization shader cannot admit the enforced
256MiB worker private window. This actual failure is preserved in
`build-rel\feme-w2-service-quota-baseline.log`, not counted as passing
admission or waived by the successful default gate. Finish selected worker
policy, complete loader/thread/address/construction lifetime accounting and
equivalent phase-specific public denial/recovery before default production
selection. Unknown-layout import/refusal and the remaining W2 operation
matrices remain open; W2 is not complete.

### W2 native admitted shader creation (checkpoint302)

Commit6182af8ce4a2 routes the actual native createShader entry through the
runtime service under an opt-in definition. Pre-admit the heap-backed wide
worker path, discover beside the runtime DLL, pass the actual native ledger's
atomic transfer callback and use the generic stage service without fallback.
The runtime-only native host covers raw/original-DXIL compute and vertex,
path/first-artifact denial, untouched unpublished caller storage, original
non-OOM compiler errors, healthy recovery/recreation and exact retirement.
A shared test-only borrowed fixture selector introduces no LLVMObject or
replacement for strict production container/root validation.

An actual full run exposed an existing tight-worker OOM assertion: allocating
a regex in MLIR's namespace validator could turn allocation failure into a
false invalid-namespace assertion. Outside-only commitbf010fbd4969 replaces
it with the identical allocation-free ASCII grammar. An isolated MLIRIR-linked
probe preserves twelve grammar results while reducing C++ allocations12 to0;
all five Dialect units pass. Three real low-limit worker runs then require
tagged E_OUTOFMEMORY, allocation-failure=1 and zero active children, without
changing limits, slack or exit classification.

After that fix, actual full `ninja check-feme` passes4620 expanded cases in
970.77s:4646 discovered,15 skipped,11 unsupported and no failures.
Six focused native/runtime/dispatch fixtures pass17.57s. The earlier failed
full run remains separate evidence rather than a passing classification.
See `build-rel\feme-w2-native-service-suite-fixed.log`,
`feme-w2-native-dxil-focused.log`, `feme-namespace-{before,after,units}.log`
and `feme-namespace-worker-direct-{1,2,3}.log`.
This completes the bounded native route, not final worker policy/accounting,
default production selection or the other W2 contracts.

### W2 compiler-free service DLL (checkpoint301)

Commit26a7e82ec129 links the admitted service/runtime leaves into a distinct
feme_warp_runtime.dll. Its version1 request ABI is additive to unchanged
bridge24 and carries an explicit atomic transfer adapter without extending
the existing memory-callback record. Requests/callbacks are snapshotted before
admission; failures preserve Info, clear output and retain the original error.
Sibling-worker discovery is relative to the runtime DLL. There is no direct
compiler fallback.

The actual DLL link contains no compiler, IR, ORC or Object libraries; the x64
artifact is1586688bytes versus87370752 for the compatibility compiler DLL.
The new DLL deliberately omits direct compilation and serialized-container
root validation, preserving those unchanged compatibility exports and their
strict reader. A new import-library-linked process proves the old compiler DLL
is absent before and after actual worker compilation, then retains and replays
guarded raw-UAV code after compiled-wrapper destruction. Invalid requests,
non-OOM admission refusal, descriptor snapshots and full ledger retirement
pass alongside the existing isolation and direct dispatch controls:3/9.91s.
The actual `check-feme` target passes4620 expanded cases in927.71s:
4646 discovered,15 skipped,11 unsupported and no failures. Before the final
deadline edge case, this adds exactly the new runtime-service fixture.
The infinite-timeout rejection regression fails without its guard, then the
final actual `check-feme` selection passes all three affected controls in5.10s.

After committing, all three rebuilt revision exports match26a7e82ec129;
packaged compiler/worker SHA256s match the main binaries, the runtime's actual
link is reaudited and legacy export names/ordinals are unchanged. The refreshed
legacy public package again passes all six controls, including eleven genuine
quota phases and recovery, in69.01s. Evidence is in
`build-rel\feme-w2-runtime-{suite,final,public,provenance}.log`; the deliberate
pre-fix deadline failure is preserved separately.

This is a physical packaging boundary, not production DDI routing or final
worker policy. The existing public compiler-profile package still uses the
compatibility DLL. Full construction admission, production integration,
unknown-layout import/refusal and the remaining W2 operation matrices stay
open; W2 is not complete.

### W2 independent public compiler quota calibration (checkpoint300)

Commit1afb4a58f37c repairs the x64 public memory-admission gate without
changing production admission or the earlier holder sizes. After the existing
recording, groupshared and dispatch-workspace cases retire, bounded public
query-heap/pipeline attempts locate the shader's actual success boundary.
A finite query-count window then requires genuine reflection and
shared-control-block denials, null outputs, continued device health and a
successful compiler recovery. No driver-ledger reads, synthetic failures,
global pressure, relaxed diagnostics or target-specific JIT-size guesses.

The registered gate now passes all eleven required phase diagnostics plus
runtime-owned residency/fence operations. Its five adjacent owned/reference
buffer, reserved-buffer/MSAA and invalid-budget controls also pass:6/76.41s
on x64 (`build-rel\feme-w2-quota-final.log`). The longer gate alone has a
180-second bound; all other standalone probes retain30seconds. Separate
generated configurations preserve the existing public gate names, and
reconfiguration removes old generated test copies. The initial prototype
also passes3/77.30s; earlier failed experiments remain separate evidence.
ARM64 execution is not rerun here.

This closes the newly reproduced x64 phase-calibration failure, not complete
compiler construction admission. Public ABI, profile242, capability reporting,
production routing and sharing/refusal policy are unchanged. Compiler-free
production packaging/routing, unknown-layout clean refusal and the remaining
W2 operation matrices stay open.

### W2 Windows x64 regression repair and acceptance audit (2026-12-13)

The Windows x64 baseline has 53 failing `check-feme` cases: 4564 pass,
15 skip and 11 are unsupported. Isolated LLVM commit5dbd4ab816da repairs
signed x64 COFF REL32 addends without changing unsigned ADDR32NB handling.
FeMe commit63491482359b replaces imported shader triples before native JIT
optimization, restoring floor/round libcalls. Commit2e3b327d7006 registers
compiler-rt's correctly ABI-compiled half conversions for generic Win64 AOT
objects without requiring F16C. The new half edge/partial-wave/replay fixture
and four original AOT failures pass; all12 JITEngine cases pass. The new
math regression fails without native retargeting and passes with it.

The actual assertions-enabled, sccache-backed, PCH-disabled `check-feme`
target now passes4619 expanded cases in950.82s:4645 discovered,15 skipped,
11 unsupported and no failures. This is the original baseline plus the two
new regressions, without adding skips. The launching shell verifies the FeMe
CPU Vulkan Device through its explicit build-tree ICD. Ninja uses four workers
and lit two; evidence is `build-rel\feme-suite-repaired.log` and
`build-rel\feme-suite-vulkan-preflight.log`.

Commit a28d59e64a4f also removes the obsolete `ShTest` constructor argument
that prevented the standalone Windows public probes from starting.
In the initial compiler/worker package audit, five owned/reference buffer,
reserved-buffer/MSAA-refusal and invalid-budget controls pass. The complete
public memory-admission control fails before checkpoint300: x64 reaches mapped-JIT denial
instead of the required reflection and shared-control-block denials. Missing
phase diagnostics are not clean acceptance evidence for those phases.

A bounded public-success-boundary calibration experiment reaches those
compiler phases, but exceeds the existing timeout and changes later
groupshared headroom enough to admit the intended over-cap pipeline.
It is fully removed, including rebuilding the packaged harness. Keep the
failed/time-out evidence separate from the current six-control result:
five pass and one fails in10.22s. Main/package compiler and worker hashes
match; the compiler reports implementation revision2e3b327d7006.
Evidence is in `build-rel\feme-w2-public-current.log`,
`build-rel\feme-w2-package-provenance.log` and the separate
`build-rel\feme-w2-quota-*` experiment logs. No new native quota gate passes.

The remaining closure work is not narrowed by these regression repairs:

| Boundary | Required next implementation or acceptance evidence |
|---|---|
| Compiler admission and production routing | Done under routing decision A: the standalone package defaults to the runtime-only DLL and one persistent job-limited worker per process, with the worker's memory bounded by its job limit and parent transport/results charged. See [default service compiler routing](#w2-default-service-compiler-routing). |
| Public quota acceptance on x64 | Checkpoint300 satisfies the bounded eleven-phase scenario, including null outputs, device health, recovery and runtime-owned residency/fence operations, without perturbing later groupshared/workspace cases. Preserve those phase-specific controls during production compiler isolation; they do not establish full construction accounting. |
| Unknown foreign layouts | Decided: match stock WARP import behavior. Single-plane RT/DS textures ([stock share-import parity](#w2-stock-render-target-and-depth-stencil-share-imports)) and interleaved D24S8/D32S8X24 ([interleaved depth-stencil imports](#w2-interleaved-depth-stencil-share-imports)) are done. Opened heaps map like stock. Stock refuses P208/V208/V408, custom CPU-visible heaps and cross-adapter buffers/heaps ([refused variants](#w2-imported-share-mapping-and-refused-variants)). Cross-adapter row-major textures are done ([cross-adapter imports](#w2-cross-adapter-row-major-texture-imports)). The remaining stock-accepted variants need resource features FeMe does not create yet, so their imports move with those features. MSAA moved to W3 slice 5: FeMe-exported MS render targets open like stock ([W3 multisampling](#w3-multisampling)), and stock MS exports are refused without device removal. 64KB undefined/standard-swizzle textures are done in W4 slice 4 ([W4 tiled resources](#w4-tiled-resources)); reserved resources may map tiles of any heap the runtime opens. |
| Remaining admitted operations | Complete the W2(a-d) binding/view/counter, resource/format/plane/sampling/footprint, state/query/indirect and cross-queue/removal matrices listed in the closure tables below, with owned public execution and independent controls. |

W2 remains incomplete. The static-sampler filter-mode decision remains the
only approved clean-refusal exception; no capability, admission, sharing,
residency or production-routing policy changes are made.

### W2 shared borrowed serialized-root validation (checkpoint299)

RootSignatureView decodes raw RTS0 payloads without allocating records,
diagnostics or scratch. Share framing and structural rules with the owned
RootBindingPlan parser, retaining 1.0/1.1 parameter/range/flag/cost/visibility/
overlap/static-sampler semantics and resolved APPEND offsets. Borrowed views
require unchanged live source bytes; owned conversion copies every field.
Its streaming cursor retains table-offset state without rescanning prefixes.
The internal C++ cursor changes, not any public/wire ABI.

All37 root unit cases pass, including four new borrowed cases, all-field
conversion, source lifetime, coverage/sampler modes and300-row APPEND traversal.
Existing malformed/truncated controls exercise both entry points. Compiler-free
native controls execute both versions and check coverage, prefixes, flags and
cleared failure output. Focused native controls pass5/54.90s.
The public serialized-root export still uses the original strict container
reader; this raw decoder does not remove its LLVMObject dependency. Production
routing, complete admission and remaining W2 public gates stay open.

### W2 compiler-free graphics runtime exports (checkpoint298)

FeMeGraphicsRuntime physically separates Pipeline.cpp and ImageFixture.cpp
from Graphics compiler/IR readers, linking only CPU runtime and LLVM Support.
Move public vertex-pipeline creation/destruction and UAV-clear packing into
FeMeWarpShaderRuntime. Its zero-color-attachment vertex pipeline now passes
empty blend storage rather than allocating the constructor's default blend
vector outside admission; its owner lease remains live through deallocation.
Public ABI/protocol/profile and visible pipeline behavior are unchanged.

The compiler-free isolation executable checks original non-OOM refusal,
invalid descriptors before admission, callback snapshots, clear normalization/
NaN handling and complete guards. Its vertex pipeline alone retains native
storage after shader/reference destruction. Actual raw/DXIL vertex service
controls also execute through pipeline-only retained ownership after worker
and shader-wrapper retirement. Focused five-file controls pass9.00s.
Production frontend routing, serialized-root runtime extraction and all
remaining admission/public quota/operation/refusal gates remain open.

Clean a936b3d2276b passes native16/202.53s, the additional DXIL vertex case,
ten compute/ten vertex service cases, four direct stage cases, six metadata/
six stage-kind checks and all32 signature tests. Actual check-feme passes4600
expanded/1513 physical cases in587.75s,15 skipped/10 unsupported, preserving
the exact297 physical names. The static runtime-only link includes the new
graphics leaf without compiler/IR/ORC/Object; exports and compiler/worker
package source/hash provenance remain unchanged and verified.

### W2 admitted conventional-stage transport (checkpoint297)

Private protocol14 carries actual stage/native groups, signature element
count and invocation-mutex requirement. Metadata backing admits exact counted
signature-record and ID scratch before allocation; malformed counts reject
before admission. Structural and framing validation reuse the borrowed
decoder. Compute still requires an empty signature, valid compute dimensions
and cooperative guard. Noncompute public groups remain zero, independently
of retained native groups; imported requirements remain compute-only.

compileShaderWorker adopts conventional stages through the existing admitted
transaction; compileComputeWorker remains strict. Original raw/DXIL vertex
controls execute worker-produced code after wrapper destruction, preserve
borrowed signatures and input/output guards, and cover callback poisoning,
non-OOM refusal, late cleanup failure and primary-error precedence. Six
metadata controls cover counted scratch, malformed packets and retirement;
protocol controls cover all six conventional program kinds. Production
routing, broader stage execution and all remaining W2 gates stay open.
Final focused compute/vertex/raw/DXIL/general controls pass5/15.92s.
Clean71e02bfe649f passes native16/215.09s, the additional DXIL vertex case,
ten compute and ten actual transported vertex service cases, six metadata
cases, six stage-kind checks, four direct stage cases and all32 signature
tests. Actual check-feme passes4600 expanded/1513 physical cases in595.93s,
15 skipped/10 unsupported: exact296 names plus the DXIL vertex fixture.
Runtime-only links, unchanged compiler exports and packaged compiler/worker
source/hash provenance pass. These results do not close production routing
or the remaining W2 gates.

### W2 shared borrowed signature decoding (checkpoint296)

FeMeSignatureRuntime provides a shared ABI9 decoder and structural rules for
owned and borrowed signatures. Borrowed names reference the serialized bytes;
element records and ID-sorting scratch belong to the caller. Null-diagnostic
validation allocates no storage. Reject impossible record counts before the
owned parser reserves memory. Compute reflection uses the shared decoder
without relaxing its empty-signature requirement or adding scratch admission.

All32 signature tests, including four borrowed-decoding cases, and focused
raw/DXIL/general controls pass3/16.82s. Rich round trips compare every field;
borrowed lifetime, scratch refusal, malformed framing/enums and structural
rejection are covered. This is a runtime-only validation prerequisite, not
admitted nonempty transported signatures or production all-stage routing.
Those tasks and the other W2 acceptance gates remain open.
Clean8029863ff7c4 passes native16/211.92s, all32 signature cases, four direct
stage cases, ten service cases and actual check-feme4599 expanded/1512
physical PASS in582.85s,15 skipped/10 unsupported, exact295 physical names.
Runtime-only links include FeMeSignatureRuntime without compiler/IR/ORC/Object;
compiler exports and packaged compiler/worker source/hash provenance pass.

### W2 stage-aware admitted runtime construction (checkpoint295)

RuntimeShaderDesc/adoptShader retain conventional stage identity, borrowed
reflection and native ownership instead of forcing Compute. Imported binding
requirements retain the public frontend's compute-only semantics, and
adoptComputeShader remains a strict compute wrapper. Admission callbacks are
snapshotted before construction. Four direct runtime cases cover retained
native vertex execution, poisoned callback descriptors, control-block refusal,
strict compute rejection and invalid-stage cleanup, with full ledger recovery.
Focused raw/DXIL/general controls pass3/16.08s.
Clean0f175d5d5149 passes native16/210.19s, four stage cases, ten service
cases and actual check-feme4595 expanded/1512 physical PASS in595.01s,
15 skipped/10 unsupported, exact294 names and verified packaged provenance.

These are trusted runtime-descriptor controls, not transported vertex shaders.
Stage-aware wire validation, admitted serialized I/O validation and production
routing remain prerequisites; the compute transport is not loosened.

### W2 dedicated compiler worker and discovery (checkpoint294)

The existing worker branch now builds from WarpCompilerWorker.cpp as
feme-warp-compiler-worker.exe, independently of the test facade. The service
resolves its sibling from a supplied module address, not the process executable
or current directory. Controls distinguish DLL-relative discovery and reject
invalid/truncated paths; the existing raw/DXIL service and transport cases use
the dedicated executable.

Compiler-profile packaging requires that worker beside its input compiler DLL,
tracks it as a link dependency and copies it beside the packaged DLL. Build
the feme-warp-compiler-worker target before configuring/building the package.
The worker's --revision control permits exact packaged provenance checks.
Focused raw/DXIL/general controls pass3/15.82s and packaged worker hashes match.
Clean38d00ddba87c passes native16/206.67s, ten service cases and actual
check-feme4595 expanded/1512 physical PASS in594.72s,15 skipped/
10 unsupported, exact293 names and verified compiler/worker provenance.
This completes packaging/discovery prerequisites only: all-stage validation,
production frontend routing and other W2 gates remain open.

### W2 admitted compute service (checkpoint293)

The experimental FeMeWarpCompilerService composes generic admitted artifact
ownership, worker supervision and runtime compute adoption. It snapshots
request/callback descriptors before admission and publishes a shader only
after native cleanup succeeds. Adoption failure takes precedence over later
cleanup failure; otherwise failed cleanup destroys the unpublished shader.
Raw and DXIL controls cover workspace-only retained execution, cancellation
and recovery, poisoned source descriptors, adoption refusal, late native
cleanup failure, combined failure and first-owner admission refusal.
The existing unresolved-symbol protocol reply remains legal only when the
artifact records that miss; other positive callback results remain errors.
Clean2175aa996e11 passes native16/283.18s, ten standalone service cases
and check-feme4595 expanded/1512 physical PASS in796.41s, with exact292
passing names,15 skipped/10 unsupported and matching packaged provenance.

This is not production frontend routing. All-stage metadata/signature
validation, runtime-only packaging and module-relative discovery still
precede integration; construction/address/stack/loader accounting, public
quota phases and remaining operation/refusal matrices keep W2 open.

### W2 reusable admitted worker supervisor (checkpoint292)

The actual transaction now calls FeMeWarpCompilerSupervisor with an admitted
artifact, explicit worker path, matching private-transfer adapter and scoped
completion/packet/ready callbacks. Startup image inspection/pins and native
handle ownership take explicit callbacks/cleanup accounting. Shared typed job
retirement preserves query errors/deadlines instead of depending on test code.
Worker discovery, owner creation, fixture oracles and diagnostic control
selection remain in the test facade. The core has no bootstrap-ledger identity,
test-global cleanup counter or compiler/IR/ORC/Object dependency.

Per-job native cleanup accounting prevents success even without an external
counter, while preserving an earlier primary failure. Six direct invalid
requests invoke no admission callback; actual caller-owned jobs verify both
otherwise-successful cleanup failure and earlier E_ABORT with cleanup failure,
restoring imports/handles and the ledger. Existing eleven typed/sealed cases
and startup/window controls pass in the focused three-file run,5.94s.

Follow-up status validation treats positive ready/packet callback codes other
than S_OK as E_UNEXPECTED, never successful work. Two additional real
counter-free worker cases preserve that primary failure through failed native
cleanup; the focused three-file run passes5.31s.

Clean44e1883e56d1 passes native16/211.90s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Standalone controls, exact runtime-only
links/exports and matching main/package DLL/source provenance pass. Actual
same-shell FeMe check-feme passes4595 expanded/1512 physical cases in620.37s,
15 skipped/10 unsupported, exact291 names. Subsequent c7181daf626b adds the
positive-callback correction validated by the focused three-file5.31s run;
the comprehensive result belongs to44e1883e56d1, not that later revision.

This is a reusable internal experimental compute boundary, not production
packaging or routing. The worker's256MiB/30-second choices remain experimental,
not selected product shader limits. Module-relative discovery/packaging,
all-stage frontend compatibility, complete construction/stack/address/loader
admission and public quota/operation/refusal gates remain open. No ABI,
protocol, profile or selected residency/refusal policy changes; W2 is incomplete.

### W2 reusable admitted executable artifact (checkpoint291)

The actual supervisor now uses FeMeWarpCompilerArtifact for admitted executable
sections, retained reflection/ranges, module inventories/pins, protection,
unwind registration, validation and runtime descriptions. Caller callbacks and
cleanup accounting are explicit; the component has no bootstrap-ledger
identity, fixture selector or compiler/IR/ORC/Object dependency. Fixture
execution, identity checks and missing-symbol injection stay in the test.
Counted arena plans still replace inline section storage;32 inline rows are
not a production section limit. Physical scratch/arena reservations remain
fully charged.

Runtime description handoff seals further transfers before they can allocate,
pin a module or mutate retained metadata/code. The direct generic transaction
test attempts a valid symbol request after sealing, checks rejection without
side effects, then dispatches/cancels/recovers after the shared reply retires.
The existing packet-count guard retains its control allowance independently
of fixture binding counts. Focused three files pass12.55s, including
actual general-compute adoption and existing native storage/retirement faults.

The typed supervisor itself, production runtime-only packaging/frontend
routing, remaining admission lifetimes and W2 public quota/operation/refusal
gates remain open. No ABI, protocol, profile or selected policy changes.

Clean5ac464659248 passes native16/253.82s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Sealed generic handoff and all standalone
controls pass; exact runtime-only links now include the artifact component
without compiler/IR/ORC/Object. Exports and main/package DLL/source provenance
remain correct. Actual same-shell FeMe check-feme passes4595 expanded/1512
physical cases in756.26s,15 skipped/10 unsupported, exact290 names.

### W2 typed compiler transaction boundary (checkpoint290)

Separate the actual admitted worker transaction from the fixture's expected
result/execution oracle. The transaction now returns HRESULT directly,
preserving callback, startup, native creation, transfer, compilation and timeout
results. A scoped completion callback can move the admitted artifact owner;
shared reply/accounting references cannot escape it. Final successful metadata
is revalidated after worker retirement. Later cleanup failure prevents an
otherwise successful transaction from reporting success, without replacing an
earlier primary failure. Cleanup diagnostics retain the native error.

Eleven direct cases cover invalid input framing, calibration, successful
compilation, invalid program, unrelated worker exit, actual active timeout,
bounded worker OOM, generic artifact adoption and native cleanup failure.
The generic case deliberately disagrees with the fixture group-size selector,
destroys shared metadata and dispatches through retained runtime ownership
after the transaction returns. Existing admission controls now assert exact
E_ABORT, E_OUTOFMEMORY, E_INVALIDARG and native access-denial HRESULTs.
Focused two files pass5.35s, including unchanged fixture/owned behavior.

This boundary is still internal to the experiment, with diagnostic controls
and global cleanup accounting; it is not a production supervisor API or
frontend route. Extract reusable artifact/supervisor ownership and route the
real compiler without dropping existing shader-stage behavior. Remaining
admission lifetimes, public quota phases and W2 operation/refusal gates remain
open. No ABI, protocol, profile or selected policy changes.

Cleanb24637f760e4 passes native16/223.21s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. The11 standalone typed-transaction cases,
exact runtime-only links, unchanged exports and main/package DLL/source
provenance pass. Actual same-shell FeMe check-feme passes4595 expanded/1512
physical cases in946.87s,15 skipped/10 unsupported, exact289 names.

### W2 startup and inspection HRESULT propagation (checkpoint289)

The actual startup image read/extent/dependency/inspection/admission chain now
preserves HRESULTs instead of collapsing failures to bool. Caller denial,
inspection growth admission, opaque-token transfer and native mapping/query/
cleanup failures retain their distinctions. Invalid image metadata returns
invalid-data failure, not fabricated OOM. Cleanup preserves an earlier primary
error while still reporting failures and retaining unreleased backing charges.

Direct controls preserve E_ABORT at first inspection and final startup
admission, forced inspection extension and transfer. They also verify native
invalid-handle and malformed-span errors, reentrant callback snapshots,
repeated initialization and complete retirement. Existing inspection controls
now assert exact admission/cleanup HRESULTs. Focused two files pass2.96s.

These are precise internal startup outcomes, not a complete generic
HRESULT-returning supervisor or production frontend. Production routing,
remaining admission lifetimes, public quota phases and W2 operation/refusal
gates remain open. No ABI, protocol, profile or selected policy changes.

Clean5ea9f23ead73 passes native16/195.74s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Exact runtime-only links, unchanged exports,
matching main/package DLL/source provenance and standalone startup-result
controls pass. Actual same-shell FeMe check-feme passes4595 expanded/1512
physical cases in734.12s,15 skipped/10 unsupported, exact288 names.

### W2 reusable HRESULT-returning launch storage (checkpoint288)

The actual compiler supervisor now uses shared CompilerProcessAttributes and
CompilerSharedTransport ownership, rather than test-local bool initialization.
Both preserve callback/native HRESULTs, capture caller admission before native
allocation and retain charges through cleanup. Shared mappings round their own
requested extent. Process attributes are deleted before backing release.
Failed native cleanup or unverified worker retirement still retains its charge.

Four direct callback cases preserve E_ABORT, reentrant callback snapshots,
rounded extents, repeated-initialization rejection and complete retirement.
Existing actual fault controls now also assert exact native allocation and
cleanup HRESULTs, preserving ERROR_NOT_ENOUGH_MEMORY rather than relabeling it.
Focused two files pass3.10s; actual external-DXIL transport passes all controls,
retained workspace dispatch, unwind, recovery and unchanged accounting.

This compiler/IR/ORC-independent component is reusable launch storage, not a
complete supervisor or production frontend. Startup/inspection and transaction
HRESULT propagation, production routing and other W2 gates remain open.
No public ABI, protocol version, profile or selected policy changes.

Clean8db012d053c9 passes native16/206.54s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Exact runtime-only links, unchanged exports
and matching main/package DLL/source provenance pass. Actual same-shell FeMe
check-feme passes4595 expanded/1512 physical cases in726.79s,15 skipped/
10 unsupported, exact287 names.

### W2 generic successful compute-info validation (checkpoint287)

The actual compiler supervisor validates successful compute information through
the reusable protocol component, separately from its fixture group-size oracle.
The predicate checks the active bridge/artifact/wave contract, compute stage,
exact native-entry marker and absent cross-process callback pointer. Legal
logical Direct3D dimensions are nonzero, at most1024/1024/64 and at most1024
threads together, checked without multiplication overflow.

Nonzero but incompatible artifact versions and nonbinary entry markers are no
longer accepted. General validation admits legal dimensions not belonging to a
fixture; existing fixture-specific expectations remain execution-test checks.
Twenty-seven focused cases cover legal partial waves/unseen groups/boundaries,
zero/oversized/overflowing groups and malformed information. Focused four files
pass54.84s, including actual general/native-heap transported execution and
standalone controls.

This is successful-info validation, not a production frontend or complete
HRESULT-returning supervisor. Production routing, remaining admission lifetimes,
public quota phases, unknown-layout clean refusal and other W2 gates remain
open. No public ABI, protocol version, profile or selected policy changes.

Clean71f07dd746aa passes native16/207.31s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Exact runtime-only links, unchanged exports
and matching main/package DLL/source provenance pass. Actual same-shell FeMe
check-feme passes4595 expanded/1512 physical cases in565.37s,15 skipped/
10 unsupported, exact286 names.

### W2 reusable worker HRESULT classification (checkpoint286)

The actual compiler supervisor now calls a shared, compiler/IR/ORC-independent
protocol component to classify joined-worker outcomes. Preserve returned native
errors and parent transfer failures. Only the matching native exit and recorded
allocation-failure marker establish tagged worker OOM; unrelated exits remain
distinct. Confirmed timeout termination retains its timeout HRESULT.

Reject malformed protocol/status markers and contradictory successful failure
records. Positive nonzero compile/transfer/calibration statuses become
E_UNEXPECTED rather than success. Existing actual worker controls use this
same classifier;17 focused status cases cover those distinctions. Focused two
files pass3.15s and actual external-DXIL transport passes all controls, retained
workspace dispatch, unwind, recovery and unchanged accounting.

Clean9b12c61f1201 passes native16/201.68s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries. Exact runtime-only links, unchanged exports and matching main/package
DLL/source provenance pass. Actual same-shell FeMe check-feme passes4595
expanded/1512 physical cases in601.20s,15 skipped/10 unsupported, exact285 names.

This extracts terminal HRESULT behavior, not a complete generic supervisor or
successful-reply validation. Fixture reply checks, production frontend routing,
other admission lifetimes, public quota phases and W2 operation/refusal gates
remain open. No policy, protocol version, profile or milestone-status change.

### W2 reusable protocol and fixture-independent admission (checkpoint285)

Extract the existing native compiler protocol into a reusable private header.
Both peers consume the same unchanged protocol13 declarations, control values,
arena/packet records and message layout. This does not select a production
compiler entry or add a new public ABI.

Artifact transport admission now validates complete canonical reflection without
imposing a fixture's binding shape. Keep those shapes as explicit execution
oracles for legacy and owned tests. Actual retained native entries, including
native-heap capability transports, remain valid when only the fixture selector
changes; fixture execution still rejects the mismatched shape. Counted metadata
also verifies general admission, rejection of incomplete transfer and recovery.
Final focused four files pass48.89s.

Clean defecf21a588 passes native16/202.56s, rebuilt main/package provenance,
matching DLLs, unchanged exports and exact runtime-only supervisor/window links.
Nine original transports verify90 plans; twelve owned transports pass72 cases/
plans and all12 fixture-independent native-entry controls with complete
retirement. Private windows and standalone ownership/object-buffer/inspection/
arena/module/metadata controls pass. Actual same-shell FeMe Vulkan-preflight
check-feme passes4595 expanded/1512 physical cases in569.50s,
15 skipped/10 unsupported, exactly284's physical names.
Logs: build-rel\w2-v285-*.

Generic worker transaction/HRESULT behavior, production frontend integration,
general loader/stack/address lifetimes, public quota phases and W2 operation/
refusal gates remain open. No policy, protocol version, profile or milestone
status change; W2 is incomplete.

### W2 caller-admitted startup and inspection storage (checkpoint284)

The actual compiler supervisor's retained image/initial-stack allowance and
temporary bounded image-inspection mappings now use captured caller leases.
Inspection growth transfers only extension payload to the mapping lease;
the extension's actual token stays charged until its own destruction. Failed
unmap/close or unverified worker retirement retains backing and token charges.
Use the native opaque-token transfer adapter by default only for the exact
native callback identity; other callers must explicitly supply a matching
private adapter. The public Reserve/Release ABI is unchanged.

Controls reject an unpaired adapter before admission, inject E_ABORT at the
first inspection and final startup reservations without creating a process,
recover with an actual worker and preserve copied callbacks through retirement.
Native inspection exact-fill/growth/failed-unmap and startup close/join controls
include token costs. Focused three files pass4.12s; actual external-DXIL
transport passes with552730704 retained-fault/946536568 precreation charges.

Clean9d4c7dd0646d passes native16/201.66s, rebuilt main/package provenance,
matching DLLs, unchanged exports and exact runtime-only supervisor/window links.
Nine original transports verify90 plans; twelve owned transports pass72 cases/
plans with complete retirement. Private windows and standalone ownership/
object-buffer/inspection/arena/module/metadata controls pass. Actual same-shell
FeMe Vulkan-preflight check-feme passes4595 expanded/1512 physical cases in
569.99s,15 skipped/10 unsupported, exactly283's physical names.
Logs: build-rel\w2-v284-*.

This completes these prototype ownership migrations, not a generic production
supervisor or in-process frontend replacement. General loader/additional-stack/
address lifetimes, public quota phases and W2 operation/refusal gates remain
open. W2 is incomplete; no public ABI, protocol or policy change.

### W2 caller-admitted worker launch storage (checkpoint283)

The actual compiler supervisor now reserves its enforced worker window and
shared transport through the same captured caller callbacks as the artifact.
Process-attribute backing reuses TransportStorage. Snapshot callback identity
before the first reservation; subsequent worker/transport/attribute allocations
must not revisit the caller's mutable callback struct. Each native token adds
its actual8-byte cost. Failed free/unmap/close/join keeps backing and token
charges; release worker allowance only after verified job retirement.

Controls inject E_ABORT at each of the three launch-storage admissions, require
zero process creation and complete rollback, poison the original callback struct
on its first successful reservation, then recover with a real worker. The
captured process is already signaled when its window callback retires. Focused
three files pass3.49s; actual external-DXIL transport passes all controls.
Measured retained-fault baseline is552730688; precreation is946536544.

Clean4730f6564d3e passes native16/204.33s, rebuilt main/package provenance,
matching DLLs, unchanged exports and exact runtime-only supervisor/window links.
Nine original transports verify90 plans; twelve owned transports pass72 cases/
plans with complete retirement. Private windows and standalone ownership/
object-buffer/inspection/arena/module/metadata controls pass. Actual same-shell
FeMe Vulkan-preflight check-feme passes4595 expanded/1512 physical cases in
763.42s,15 skipped/10 unsupported, exactly282's physical names.
Logs: build-rel\w2-v283-*.

Startup/image-inspection ownership still uses the native ledger. Reusable
production supervisor extraction, frontend integration, general loader/stack/
address lifetimes, public quota phases and W2 operation/refusal gates remain
open. This is not production compiler admission or W2 closure; no policy or ABI
change.

### W2 caller-budget stopped-worker partitioning (checkpoint282)

Extract CompilerMemoryLease into an LLVM/compiler/IR/ORC-independent component
and add a private opaque-token transfer operation without changing the public
Reserve/Release ABI or lease layout. Native split/merge/whole-move operations
retain the global charge, include actual token storage and preserve source/
destination ownership on failure. Cross-identity and invalid transfers reject.

The actual stopped-worker experiment now uses those same caller leases. Reduce
the enforced worker ceiling before transferring parent-arena/token allowance.
Windows rounds ceilings down to system pages: retain the rounding residue in
the worker window until join rather than charging invented destination padding.
Native allocation failure merges the complete destination token back before
restoring the worker ceiling. Normal, cancellation and delayed-retirement
controls verify full-budget backing, guards, exact65544-byte retained arena/token
ownership and charged-through-free retirement. Final focused five files pass8.10s.

Clean92c9eca38da1 passes native16/205.75s, matching rebuilt main/package DLLs,
source provenance, unchanged exports and exact runtime-only supervisor links.
The standalone window links only FeMeWarpCompilerMemory among FeMe libraries.
Nine original transports verify90 plans; twelve owned transports pass72 cases/
plans with complete retirement. Private windows and standalone ownership,
object-buffer/inspection/arena/module/metadata controls pass. Actual same-shell
FeMe Vulkan-preflight check-feme passes4595 expanded/1512 physical cases in
885.02s,15 skipped/10 unsupported, exactly281's physical names.
Logs: build-rel\w2-v282-*.

This closes the private callback partition primitive, not production worker
integration or general process/image/stack/address accounting. Public quota
phases and remaining W2 operation/refusal gates remain open. No policy, protocol,
bridge or public callback ABI change.

### W2 caller-admitted artifact owner and executable backing (checkpoint281)

The artifact self-owner and executable arena now use TransportStorage through
the same copied caller callbacks as metadata/import backing. Snapshot the callback
struct before the first reservation, including reentrant callbacks. Hold the
self mapping in a local owner before placement construction and after artifact
destruction; never free its own storage while its destructor still needs it.
Failed native free/unwind retirement retains backing and token charges.

Controls inject non-OOM denial before owner/arena OS allocation, poison the
original callback struct during the first successful reservation, recover and
verify exact charged-through-free retirement. Native allocation/free/unwind,
planned-arena exact-fill and worker-precreation checks include both new tokens.
Measured retained-fault baseline is552730648; precreation is946536480.
Focused four-file tests pass6.51s; actual owned external-DXIL transport passes
all six adoption cases and zero final ledgers.

Clean fb735c2f6adb passes native16/200.60s, rebuilt main/package provenance,
matching DLLs, unchanged exports and exact compiler/IR/Object/ORC-free supervisor
links. Nine original transports verify90 plans and the measured token-inclusive
baselines; twelve owned transports pass72 cases/plans with complete retirement.
Both private windows and standalone object-buffer/inspection/arena/module/
metadata controls pass. Actual same-shell FeMe Vulkan-preflight check-feme
passes4595 expanded/1512 physical cases in812.50s,15 skipped/10 unsupported,
exactly280's physical names. Logs: build-rel\w2-v281-*.

This completes caller-callback backing for these artifact storage classes, not
process/worker/transport/startup admission or production frontend integration.
Compiler construction, loader/stack/address lifetimes, public quota phases and
remaining W2 operation/refusal gates remain open. No policy or ABI change.

### W2 caller-admitted import and module-inventory backing (checkpoint280)

Transported import references and temporary executor module inventories now use
the artifact's copied caller callbacks through TransportStorage, rather than raw
probe-ledger arrays. Typed module growth admits replacement backing before
copying live references and retiring the old backing. Preserve the old view on
admission failure and retain failed-free charges while reporting the native
error. Native callbacks charge one real reservation token per live mapping:
65544 bytes per65536-byte mapping, including overlap during growth.

Controls inject E_ABORT at initial reservation, growth and temporary inventory
admission; verify unchanged old references, recovery, copied callback identity
and complete retirement. Existing actual native allocation/free/quota controls
now include token storage: successive retained failures hold65544/131088 bytes.
Seventy real symbol lookups retain pinned imports through retirement. Focused
three-file tests pass4.54s, and actual owned external-DXIL transport passes all
six adoption cases with zero final ledgers.

Clean aee0e775917a passes native16/205.01s, rebuilt main/package provenance,
matching DLLs, unchanged exports and exact runtime-only supervisor links. Nine
original transports retain90 plans; twelve owned transports pass72 cases/plans
with complete retirement. Both private windows and standalone regression/
admission controls pass. Actual same-shell FeMe Vulkan-preflight check-feme
passes4595 expanded/1512 physical cases in738.26s,15 skipped/10 unsupported,
exactly279's physical names. The retained-log audit was corrected from70 to71
symbol markers because the new recovery control adds one lookup; native commands
had passed, so they were not rerun. Logs: build-rel\w2-v280-*.

This removes import/inventory backing's raw-ledger dependency, not loader-image
or general supervisor/process/worker admission. Compiler construction, public
quota phases and remaining W2 operation/refusal gates remain open. No bridge,
private protocol, residency policy or refusal exception changes.

### W2 caller-admitted transport metadata backing (checkpoint279)

Replace retained metadata's test-ledger-specific array with reusable mapped
TransportStorage. It pre-admits the allocation-rounded backing through retained
caller callbacks, preserves native allocation/deallocation HRESULTs, and keeps
both backing and callback-token charges after failed cleanup. Artifact creation
copies an injectable metadata callback identity. Descriptor/code owners and
worker reservations are not migrated by this step.

Controls verify non-OOM E_ABORT denial, rounding, successful recovery and release
through the original callback identity even after the caller's callback struct
changes. Existing native allocation-denial, map failure, incomplete/corrupt
metadata, failed-free retention and owned-runtime retirement controls remain.
Account explicitly for the native callback's8-byte reservation token: retained
metadata failure now holds131080 bytes, not131072. The physical mapping remains
131072. Focused four-file tests pass15.85s; final metadata/general tests pass2.04s.

Clean0c9d19df54f4 passes native16/293.34s, rebuilt main/package provenance,
matching compiler DLLs, unchanged exports and exact runtime-only supervisor
links including FeMeWarpTransportStorage. Nine original transports retain90
plans; twelve owned transports pass72 cases/plans with complete retirement.
Both private windows and object-buffer/inspection/arena/module/metadata controls
pass. Actual same-shell FeMe Vulkan-preflight check-feme passes4595 expanded/
1512 physical cases in719.11s,15 skipped/10 unsupported, preserving278's exact
physical names. Logs: build-rel\w2-v279-*.

This removes a concrete metadata-storage dependency on the probe ledger, not the
complete supervisor/process/worker callback integration. Compiler construction,
remaining storage/loader/stack/address lifetimes, public quota phases and W2
operation/refusal gates remain open. No policy, protocol13 or bridge24 change.

### W2 reusable canonical compute reflection (checkpoint278)

Extract the private reflection schema, checked layout and allocation-free
validation into a compiler/IR/ORC-independent component. Protocol13 requires
canonical (space, register, namespace) ordering, dense finite heap prefixes and
correct variable-range table indices. The worker sorts original requirements;
duplicate declarations retain their separate original function names. The parent
validates exact view/count agreement, spans, signature, flags, class/namespace/
kind relationships, register bounds, heap bounds, overlap and original-range
coverage in linear time without allocating. Fixture-specific declarations stay
separate rather than becoming production limits.

A real DXIL shader now transports two noinline helpers that reuse a12-byte
structured SRV, plus a typed SINT SRV, CBV and raw UAV across unrelated register
spaces and a2x2x1 group. Retained production pipeline/workspace APIs enumerate
duplicate original requirements, validate one normalized root binding per
identity, and execute independent data/guard/rebinding/denial/cancellation/
unwind/recovery oracles after outer-owner transfer. All six adoption cases pass.
The65-row metadata controls additionally reject short view counts, shuffled rows,
overlapping heaps, invalid classes and overflowing register spans, and validate
variable-range indices and the legal register endpoint without new allocations.
Canonical focused five-file validation passes84.13s; final metadata tests pass.

Clean03014ee23dfc passes rebuilt main/package provenance, matching DLLs,
unchanged exports and exact runtime-only supervisor dependencies, now including
FeMeWarpCompilerReflection. Native16 passes207.18s. Nine original transports
retain90 plans; twelve owned transports verify72 adoption cases/plans with
complete retirement and zero final ledgers. The new general object packs
9252/656/0 bytes in16 sections and a262144-byte arena. Both private windows and
object-buffer/inspection/arena/module/metadata controls pass with unchanged
admission allowances. Actual same-shell FeMe Vulkan-preflight check-feme passes
4595 expanded/1512 physical cases in583.36s,15 skipped/10 unsupported: exactly
277's physical names plus the new general fixture. Logs: build-rel\w2-v278-*.

This removes fixed-declaration assumptions from reusable reflection validation,
not the complete public compiler-worker boundary. General native code/object/
symbol lifetimes, production integration, full quota phases, foreign-layout
refusal and remaining public-operation gates stay open. W2 remains incomplete;
public bridge24/profile242 and admission/refusal policies are unchanged.

### W2 transported native-heap capability metadata (checkpoint277)

Private protocol12 carries the compiler's exact native image/sampler-heap flag
through admitted reflection storage into owned runtime adoption. Do not infer it
from reserved bound image/sampler heap sizes: those describe different bindings.
Reject non-boolean wire values and unexpected native-heap flags in the existing
finite executable fixtures.

Both real SM6.6 direct-image and direct-sampler DXIL fixtures now use owned
transport. After dropping shader/caller pipeline references, verify that retained
runtime storage preserves the flag and that production dispatch retains its
existing E_INVALIDARG refusal before execution. Each fixture exercises all six
adoption denial/error/recovery cases and complete retirement. Synthetic metadata
controls cover invalid flags and descriptor projection. Focused three-file
validation passes58.82s.

Clean10c605b93d59 passes rebuilt main/package provenance with matching compiler
DLLs, unchanged public exports and exact compiler/IR/Object/ORC-free supervisor
dependencies. Native15 passes195.30s. Nine original transports still verify90
plans; eleven owned transports verify66 adoption cases/plans and zero final
ledgers. Both private windows, object-buffer and inspection/arena/module/metadata
controls pass with unchanged admission allowances. Actual same-shell FeMe
Vulkan-preflight check-feme passes4594 expanded/1511 physical cases in699.83s,
15 skipped/10 unsupported, preserving276's exact physical name set. Logs:
build-rel\w2-v277-*.

This preserves an existing runtime capability restriction; it does not add
native direct-heap execution, general reflection validation, production UMD
worker integration or a new authorized public refusal. Public bridge24/profile242
and residency policy remain unchanged. W2 remains incomplete.

### W2 owned bound/mixed/wide production dispatch (checkpoint276)

Extend owned adoption through actual production pipeline/workspace APIs to the
raw-UAV/groupshared, resolved-CRT, mixed image/sampler/CBV and65-SRV-wide shapes.
Reuse independent existing data/guard/rebinding/null/failure/unwind/recovery
oracles instead of replacing them with dispatch-success checks. Private
nonempty original requirements now exercise production binding/root-address
queries and normalized-root match/mismatch/reader-error recovery after outer
ownership transfer. Workspace capacities come from retained reflection.

All nine empty/bound/external/mixed DXBC/DXIL and wide DXIL transports run six
owned adoption cases each, including independent quota denial, preserved E_ABORT,
malformed callbacks and successful recovery. The wide production fixture admits
two counted input mappings totaling131072 bytes and restores them exactly;
production workspace heaps remain separately admitted. Focused seven files pass
117.20s. Preserve the initial FileCheck failure: OWNED-EMPTY collides with its
built-in EMPTY directive; rename that shape prefix OWNED-ZERO. Native execution
was not repaired or relabeled by this harness correction.

Clean19b8b2e5a867 passes rebuilt main/package provenance and matching DLL hashes,
unchanged exports, native14/151.28s, both private windows and inspection/
arena/module/metadata controls. Nine original transports still verify90 object
plans; nine owned transports additionally verify54 cases/plans with zero final
ledgers. Timeout controls handle10356-10999 requests and stop at1000ms.
Native admission measurements and compiler/IR/Object/ORC-free dependencies stay
unchanged. Actual same-shell FeMe Vulkan-preflight check-feme passes4594
expanded/1511 physical cases in763.60s,15 skipped/10 unsupported, preserving
275's exact physical name set (build-rel\w2-v276-*).

This establishes owned production-runtime execution for those transported
shapes, not production UMD worker integration, general shader/signature support,
complete compiler/loader/stack/address admission or the remaining W2 public
acceptance matrices. W2 remains incomplete; no policy/ABI change.

### W2 owned transported compute-stage adoption (checkpoint275)

Add a private compiler-free runtime adoption boundary for a validated admitted
compute artifact. A separately allocated executable stage takes the entire
transport owner, including code, unwind tables, imports and borrowed metadata.
Runtime requirements use the counted reader backed by that same owner; existing
compiler-owned requirements remain unchanged. Preserve bridge24/public exports.
Reserve exact shader/stage headers, wrapper and shared control block before
their allocations; consume and retire the incoming owner on failure.

Actual retired-worker empty DXBC/DXIL stages now execute with the outer fixture
owner relinquished. After shader/caller pipeline release, the workspace keeps
code and reflection alive. Check private entry name/signature after shared
overwrite, generated unwind, cancellation/recovery, final code/metadata/owner
unmapping, unwind deregistration and exact allowance restoration. Independently
deny all three adoption reservations, preserve a control-block E_ABORT rather
than reporting OOM, and reject malformed callbacks before admission. Fresh
workers then demonstrate successful adoption. Focused root-compatibility/DXIL/
isolation/vertex passes4/45.87s; direct DXBC verifies all six adoption cases.
Measured adoption payloads are704/64/96 bytes on this ARM64 build.

Clean67a19927d2c6 passes rebuilt main/package provenance, matching DLL hashes,
unchanged exports, native14/126.79s, both private windows and inspection/
arena/module/metadata controls. Nine original transports still verify90 object
plans; deadlines handle10375-10892 requests and terminate at1000ms. Both
standalone owned transports pass all six adoption cases. Static/PE audits retain
compiler/IR/Object/ORC-free supervisor linkage with the runtime-only ownership
helper. Native admission measurements remain unchanged. Actual same-shell FeMe
Vulkan-preflight check-feme passes4594 expanded/1511 physical cases in556.34s,
15 skipped/10 unsupported, preserving274's exact names
(build-rel\w2-v275-*). Correct an over-escaped new audit regex against preserved
successful native logs, then run only the full suite at unchanged source.

This removes the live-outer-owner dependency for these empty stages, not general
production worker integration. Bound/mixed/wide production-runtime dispatch,
complete compiler/address/loader lifetimes and all other W2 gates remain open.

### W2 compiler-free production compute runtime (checkpoint274)

Separate actual production compute pipeline/workspace/dispatch and wrapper
ownership code from compiler construction. Both the compiler DLL and compiler-
free supervisor use the static runtime library; preserve bridge24 and public
exports. Actual retired-worker empty DXBC/DXIL stages now execute through
production APIs with the workspace as the remaining wrapper owner after shader/
caller pipeline release. Verify generated-frame unwind, cancellation, recovery
and complete restoration of wrapper/workspace allowance. The fixture's outer
artifact owner stays alive; this is not general artifact adoption.

Focused root-compatibility/DXIL/isolation/vertex passes4/48.74s; direct DXBC
also verifies the production runtime markers. Initial extraction misses two
format-helper declarations; move/shared-declare them correctly and preserve
the failed build log. Corrected build has no compiler warnings. Native
admission measurements remain unchanged. Cleanec8a7476fe7c passes rebuilt
main/package provenance, matching DLL hashes and unchanged public exports,
native14/124.36s, both standalone windows and all inspection/arena/module/
metadata controls. Nine exact transports verify90 object plans; timeout
controls handle3542-10694 requests and terminate at1000ms. A new audit's
mistyped expected allocation-call count is corrected against preserved
successful native logs; resume only the full suite at the same clean source.
Actual same-shell FeMe Vulkan-preflight check-feme passes4594 expanded/1511
physical cases in567.13s,15 skipped/10 unsupported, preserving273's exact
names (build-rel\w2-v274-*). Static/PE audits verify compiler-free linkage.
Bound/mixed/wide production-runtime dispatch, complete metadata/artifact
ownership, production worker integration and all other W2 gates remain open.

### W2 shared production compute-binding consumer (checkpoint273)

Production binding queries, normalized root checks and root-buffer address
validation now share a compiler-free counted original-requirement reader.
Compiler-owned records and validated private transported metadata project into
the same consumer without allocating or copying another table. Preserve native
ABI fields, end-of-enumeration/output behavior, structured strides, CBV alignment,
64-bit register-end arithmetic and null-address behavior.

Actual empty/buffer/mixed/wide transported execution validates binding fields
and root addresses after worker retirement and shared overwrite. The65-row
storage control additionally checks stride12, the UINT32_MAX register edge,
CBV alignment, invalid/empty readers and unchanged error/end outputs.
Focused startup/wide/root-compatibility/DXIL passes4/106.77s. A worker-only
unused fixture constant warning is fixed by keeping it in the parent branch;
the final rebuild is warning-free.
Cleanb4330c43d56e passes rebuilt main/package provenance with matching DLL
hashes, native14/126.85s, both standalone windows and all inspection/arena/
module/metadata controls. Nine exact transports verify90 object plans and
the shared consumer on0/1/5/65/66 private requirements; active timeout controls
handle10233-10568 requests and terminate at1000ms. Accounting and compiler-free
linkage remain unchanged. Actual same-shell FeMe Vulkan-preflight check-feme
passes4594 expanded/1511 physical cases in581.39s,15 skipped/10 unsupported,
preserving272's exact names (build-rel\w2-v273-*).
This is a shared production consumer, not production isolation/adoption,
complete compiler/lifetime admission or W2 closure; other acceptance gates
remain unchanged.

### W2 wide compiler-reflection execution (checkpoint272)

Execute an actual finite DXIL compute shader with65 distinct live raw SRVs in
separate register spaces and one UAV after worker retirement. All66 ranges,
original requirements and static indices survive private transport and shared
overwrite. Weighted scalar output distinguishes binding permutations; guarded
buffers verify rebinding, denied access, cancellation, recovery and original-bank
preservation. Native invocation records, logical bindings and physical heap
rows are count-sized and precharged196608 bytes, restored after execution.

The wide shape retains19 existing controls, including malformed reflection,
original records, spans and signatures, real quota/exit/timeout behavior and
fresh final execution. This is actual66-row execution, unlike271's synthetic
storage/root control, but only one finite compute fixture, not general shader
or production broker acceptance.

Initial unweighted execution passes1/11.63s; weighted direct execution also
passes. Formatting exposed a dangerous lit-directive reflow: the4/29.49s run
did not execute its wide RUN and is not wide evidence. Protected directives
restore actual weighted native/FileCheck execution; startup/empty/mixed/wide
passes4/35.24s with shown commands. Codify the formatter hazard in instructions.
Actual wide object packed50936/256/0, section bound7 and arena262144 are measured;
owner/transport/startup/precreation and retained-fault accounting are unchanged.
Clean2f6554fb2912 passes rebuilt main/package provenance with matching DLL
hashes and no compiler warnings, native14/126.66s, both standalone windows
and all inspection/arena/module/metadata controls. Nine exact17/19/21-control
transports verify90 object plans; active timeout controls handle9301-10720
requests and terminate at1000ms. A nested audit-template quoting error is a
harness failure, not a native failure; correct the audit against preserved
logs, then resume only the full suite at the same clean source revision.
Actual same-shell FeMe Vulkan-preflight check-feme passes4594 expanded/1511
physical cases in854.87s,15 skipped/10 unsupported, preserving271's exact
names plus Tools/warp-compiler-wide.hlsl (build-rel\w2-v272-*).
General signatures/shaders, multiple objects/common/synthetic execution,
complete loader/stack/address accounting, production/public integration and
other W2 acceptance gates remain open. No product acceptance or refusal
policy changes; W2 is not complete.

### W2 count-sized compiler reflection rows (checkpoint271)

Private protocol11 replaces the64 inline range/requirement/index rows with a
checked canonical counted prefix before the name/signature bytes. The parent
admits both complete wire storage and an aligned native converted-range tail,
starts trivial row lifetimes before byte copies, and lends private counted
views through stage retirement. Reset every view before free/retained cleanup.
The normalized-root fixture reader now reads original counted requirements
directly instead of building another64-row table.

A65-row storage/root control transports every range, original requirement and
static index, converts native ranges and verifies matching/mismatched/read-error
root validation without executing shader code. Its65536 wire bytes plus1560
native range bytes require131072 admitted bytes, so native converted storage
cannot hide inside a wire-only charge. Existing65561-byte two-packet controls,
short quota, native-error rollback, overflow, malformed metadata, shared
overwrite and failed-free retention remain.

Startup/empty/mixed passes3/29.25s and3/29.29s after adding the native-tail
rounding boundary. Owner/transport65536/131072, retained-fault552730624,
precreation946536448 and image/startup/object-plan allowances are measured
unchanged. Cleanf7b441bbb713 passes rebuilt main/package provenance, matching
DLL hashes and no compiler warnings, native13/122.59s, standalone windows and
all inspection/arena/module/metadata controls. Eight exact17/19/21-control
transports verify80 plans, compiler-free linkage and unchanged baselines;
active timeout controls handle9711-10740 requests and terminate at1000ms.
Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in682.08s,15 skipped/10 unsupported, preserving270's exact names
(build-rel\w2-v271-*). Fixture descriptor heaps,
general signature/shader and multiple-object/common/synthetic execution,
complete loader/stack/address accounting, production/public integration and
the other W2 acceptance gates remain open.

### W2 count-sized compiler metadata bytes (checkpoint270)

Remove the candidate's inline64KiB name/signature storage. Private protocol10
uses64-bit byte spans, a reserve request and ordered packet-sized byte copies.
The worker's variable staging storage remains inside its enforced private
window. The compiler-free parent snapshots the reflection header, admits the
actual allocation-rounded byte extent before mapping, rejects incomplete,
duplicate, oversized or nonsequential transfers and validates its private copy.
Stage views survive shared-header/payload overwrite and retire before backing
allowance. Failed cleanup clears views and retains charge.

Reuse269's tested native allocation/growth mechanics for pointer rows and bytes.
Five metadata controls cover short quota, native error8, overflow, exact-full
two-packet65561-byte transport, private-header/span/signature validation and
failed-free retention with repeated-release safety. These storage controls do
not execute a large-metadata shader. Existing empty/bound/mixed executable and
malformed-reflection controls continue to run through the new transport.

Startup/empty/mixed passes3/30.45s after native handshake-error preservation
(earlier3/31.43s). Measured owner/transport storage falls to
65536/131072; the retained-fault baseline is552730624 and precreation946536448.
Image/startup allowances and object-derived code arenas are unchanged.
Cleanc49464329618 passes rebuilt main/package provenance and matching DLL
hashes without compiler warnings, native13/126.06s, standalone windows and all
inspection/arena/module/metadata controls. Eight exact17/19/21-control transports
verify80 plans, compiler-free linkage and the new baseline; active timeout
controls process10436-10821 symbol requests before termination at1000ms.
Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in709.89s,15 skipped/10 unsupported, preserving269's exact names
(build-rel\w2-v270-*). Fixed64-row range/requirement/index and
fixture invocation storage, general signature/shader coverage, complete loader/
stack/address lifetimes, production broker integration/public quotas, unknown
foreign-layout clean refusal and remaining admitted-operation matrices still
keep W2 open. No policy/profile/bridge change or new refusal exception.

### W2 count-sized executor module storage (checkpoint269)

Replace the candidate parent's64 import slots and256-module enumeration array
with fallible, allocation-granularity-rounded native rows. Charge before mapping
and preserve old/new overlap during growth; retain charge on failed free,
including failed old-buffer retirement after copying existing rows. Pre-admit
space for both temporary module references before lookup, retain references
whose cleanup fails, and release enumeration storage and pins in lifetime order.

Symbol requests no longer consume an unrelated fixed binding-count allowance.
An elapsed transaction deadline bounds active handshakes instead: the existing
timeout control continuously resolves a real parent symbol and must still
terminate its actual job after one second. Other fixture transactions retain a
30-second overall deadline. These are experimental test deadlines, not a new
production shader limit or residency policy.

Seven storage cases cover short quota, native error8, exact-full admission,
overflow, data-preserving growth with overlap charge, failed free and failed
old-buffer free. A real lookup rejects a one-byte-short storage quota without
native allocation, then retains/retires70 symbol references under a bounded
software allowance. These are repeated references, not70 loaded DLLs. Final
startup/empty/mixed passes3/29.02s (w2-v269-final-focused-lit.log).

This removes fixed module-row capacities, not new-DLL mapping/accounting gaps.
General reflection/signature/binding transport, multiple objects and common/
synthetic execution, loader/stack/address lifetimes, production broker/callback
integration, public quotas, unknown-layout clean refusal and remaining W2
operation gates are still open. Public bridge24/profile242/private protocol9
and the conservative residency contract are unchanged. W2 remains incomplete.

Cleanaf987af20550 passes rebuilt main/package provenance and matching compiler
DLL hashes, native13/123.10s, both standalone windows, object-buffer/inspection/
arena regressions and all seven module-storage cases plus70-reference quota/
retirement controls. Eight exact17/19/21-control transports restore the unchanged
552992768-byte baseline; their timeout controls process10090-10758 real symbol
requests before terminating at1000ms, exercising pin-table growth as well.
Image/startup/precreation,80 object plans and compiler-free linkage are audited.
Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in732.56s,15 skipped/10 unsupported, preserving268's exact names
(build-rel\w2-v269-*). This is not W2 completion.

### W2 object-derived section storage (checkpoint268)

Forward the prospective object buffer through the optional COFF allocator
factory. The worker inspects that actual object before reserving storage;
private protocol9 carries its source-section count plus one possible common
section. COFF stubs/import slots remain within source sections, and these COFF
backends do not allocate a separate GOT or IFunc section. This is a per-object
bound, not a new fixed shader-section limit or multiple-object acceptance.

The compiler-free parent's section rows now occupy a count-sized RW tail in the
same precharged native arena. Round that tail to allocation granularity so the
preceding shared-work slab retains its supported alignment. Copies, protection
changes and generated shared storage cannot overlap the metadata. Reset the
row view before native free or retained failed cleanup; a subsequent release
must not inspect unmapped rows. Only cleanup-fault fixtures retain32 inline rows.

The existing CPU failure regression verifies that the allocator receives a
parseable nonempty COFF object. Startup/empty/mixed passes3/34.49s. Expanded
standalone arena tests reject zero/unrepresentable counts before allocation
and exercise65 section allocations, descriptions, copies, finalizations and
guards at an exact full ledger, with RW metadata and charge through native free.
The computed arena is34013184 bytes. This is storage/protocol evidence, not
execution of a65-section or32MiB shader (w2-v268-plan-lit.log).

Count-sized imports/reflection/signatures/bindings, multiple objects and general
common/synthetic execution coverage remain required, as do complete loader/
stack/address lifetimes, production broker/callback integration, public quota
fixtures, unknown-layout clean refusal and the other W2 operation gates.
Public bridge24/profile242 and the residency contract are unchanged. W2 is open.

Clean30a673ac6232 rebuilds main/package provenance with matching compiler DLL
hashes and no compiler format diagnostics. Native13 passes112.75s, both
standalone window paths and the object-buffer/inspection/seven-case arena
regressions pass, and all eight exact17/19/21-control transports verify80 plans.
Object bounds are7 rows for empty,10/11 for buffer/CRT and25 for mixed; metadata
is65536 bytes, with196608-byte empty/buffer/CRT arenas and458752-byte mixed
arenas. Layout arithmetic,115081216-byte image allowance,946929664-byte
precreation,552992768-byte baseline, zero active children and compiler-free
linkage are audited. Actual same-shell-preflight check-feme passes4593 expanded/
1510 physical cases in726.31s,15 skipped/10 unsupported, preserving267's exact
names (build-rel\w2-v268-*). This does not close W2.

### W2 declared-size executable arenas (checkpoint267)

Actual transports now request arenas from RuntimeDyld's declared code/RO/RW
sizes and alignments, rather than always allocating16MiB. Checked capacity
includes the enforced section-count bound's canaries, alignment gaps and native
protection-page rounding, plus the existing shared-work slab. Reserve it before
native allocation; retain normal charged-through-free/failure behavior.
Precreation accounting no longer includes a code arena that has not been
requested. Worker private/startup, shared transport and parent-owner admission
are unchanged. Private protocol8 adds the plan; public bridge24/profile242 stay.

Focused plan tests cover malformed alignment, arithmetic overflow,
one-byte-short denial before native allocation, injected native error8 with
rollback, and a33816576-byte computed arena admitted at the exact full ledger
through native free. Duplicate plans cannot replace live storage. The large
plan is allocation-only evidence, not a32MiB shader-execution claim.

The fixture still has32 sections,64 binding/import entries, bounded reflection/
signature metadata, one object plan and an experimental worker private window.
General fallible transport, loader/stack/address lifetimes, production broker/
callbacks, public quotas, unknown-layout clean refusal and the other W2
operation gates remain open.

The first clean609e18e2a796 validation passes native13 but its standalone window
fixture observes a signaled exit0 with one active job member and correctly
retains allowance. Preserve the failure; full check-feme had not started.
Replace the immediate single read with the compiler probe's shared bounded
retirement check. A deterministic delayed-accounting regression fails before
the fix and passes after, with full charge at every native read and an actual
zero count before release. Timeout/query failures still retain charge.

Clean8ef815a6bcd0 passes rebuilt main/package provenance with matching compiler
DLL hashes, native13/111.62s and both standalone window paths. All eight exact
17/19/21-control transports verify80 actual object plans:262144-byte arenas for
empty/buffer/CRT fixtures and458752 for mixed resources, with exact layout
capacity arithmetic, unchanged startup/baseline and946929664 precreation bytes.
Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in713.51s,15 skipped/10 unsupported, preserving checkpoint266's exact names
(`build-rel\w2-v267-*`). W2 remains incomplete.

### W2 bounded native DLL-image admission (checkpoint266)

The compiler-worker candidate now pins and measures its static DLL closure
before child creation. Temporary native image inspections have enforced
MapViewOfFile3 address bounds and precharged capacity; growth requires another
actual allocation unit from the shared ledger. Charges survive unmap/close
failure, and all file pins survive unverified child retirement. Ready children
must match admitted file identities, unique mappings and measured extents.

Actual ARM64 KERNEL32 mappings exceeded rounded PE header sizes, so header-only
admission was rejected rather than blessed. A later focused run also found
Windows-inserted apphelp.dll outside the static closure; conservatively admit
that measured image and its static dependencies even when unused. Neither case
is a memory exclusion or another clean-refusal exception.

New isolated tests exercise denial before mapping, actual bounded native
mapping failure with denied extension, exact-full-cap success charged through
unmap, and failed-unmap retention. The current allowance is125108224 bytes,
including35258368 bytes for14 admitted DLLs; actual loaded image inventories
are checked independently on every child, not inferred from that allowance.

Cleanba5d299b9fc2 passes rebuilt main/package provenance with matching compiler
DLL hashes, native13/113.63s, both private-window paths and all eight unchanged
17/19/21-control transports. Each checks125108224 startup bytes and restores the
552992768-byte retained-fault baseline. Actual same-shell-preflight check-feme
passes4593 expanded/1510 physical cases/712.43s,15 skipped/10 unsupported,
preserving all checkpoint265 names plus Tools/warp-worker-startup.test
(`build-rel\w2-v266-*`).

This advances a test candidate, not production residency admission. General
dynamic loader/additional-stack/address lifetimes, general fallible transport,
production worker/callback integration, real public broker quota fixtures and
remaining binding/resource/state/query/indirect/removal matrices still prevent
W2 closure.

### W2 image pin through unverified retirement (checkpoint265)

The worker's startup allowance already survived failed retirement, but its
image-file pin did not. Retain both when native join/job retirement cannot be
verified; otherwise a still-live worker could outlast the file identity used
for precreation admission. The regression first runs this failure before the
independent close-failure fixture, completes the real child join, closes its
last captured process handle and verifies a write/delete open still fails with
ERROR_SHARING_VIOLATION. This prevents a different intentionally leaked pin or
live process from masking the missing lifetime. The new check fails before
the fix and passes afterward, with unchanged startup/ledger extents.

Clean6fe9d922cda6 passes native12/112.15s, refreshed owned package provenance
and matching compiler DLL hashes. All eight17/19/21-control transports verify
the new pin check, unchanged89849856-byte startup allowance and482476032-byte
baseline. Actual same-shell-preflight check-feme passes4592 expanded/
1509 physical cases/737.61s,15 skipped/10 unsupported, with exactly
checkpoint264's names (`build-rel\w2-v265-*`).

This fixes a test candidate's startup lifetime, not production worker
integration, general loader accounting or W2 completion.

### W2 stopped-worker private-window transfer (checkpoint264)

The shared admission reservation can transfer already-held allowance without
releasing it to competing admissions. A new compiler-free native fixture
repartitions a creation-time enforced job window while documented debug events
stop every child thread. It measures actual private usage before lowering the
ceiling: Windows can accept a ceiling below current usage, so successful native
configuration alone is insufficient. Parent allocation observes the reduced
kernel ceilings and the unchanged full ledger at its actual allocation boundary.
Below-current requests, invalid native handles and injected allocation failure
leave capacity/charges intact; allocation rollback restores both ceilings.
Normal retirement and cancellation of the stopped child drain debug events,
verify zero active children, retain the parent arena through child exit and
keep its charge through actual free.

Clean109343a5ae3f passes native12/109.10s, refreshed package/native provenance
and matching compiler DLL hashes, both window paths and all eight unchanged
17/19/21-control transports. Static/PE linkage remains compiler-free. Actual
same-shell-preflight check-feme passes4592 expanded/1509 physical cases/723.64s,
15 skipped/10 unsupported: exactly checkpoint263's names plus the window test
(`build-rel\w2-v264-*`).

The bounded16MiB/64KiB fixture is a private-window primitive, not a new product
cap, complete startup accounting or production broker integration. Remaining
work includes loader/additional-stack/address lifetimes, general fallible
artifact transport, production callbacks and the public quota and admitted
resource/binding/state/query/indirect/removal matrices. W2 remains incomplete.

### W2 transported compute-signature validation (checkpoint263)

The compiler-free parent now checks the serialized signature ABI version
against the shared Core constant and requires the canonical empty compute
I/O signature before importing code. Compute system values use frame fields,
not conventional user I/O signature elements. Valid-span packets with a wrong
ABI version or a nonzero element count reject without invoking generated code;
fresh normal execution still succeeds. Six focused fixtures pass65.03s.
Private protocol7 adds these two negative controls to every existing transport.
Clean30403bffe634 passes native11/154.73s and all eight17/19/21-control
transports. Actual same-shell-preflight check-feme passes4591 expanded/
1508 physical cases/860.89s,15 skipped/10 unsupported, preserving checkpoint262's
exact names. Static/PE linkage remains compiler-free and startup extents/
retained-fault charges remain unchanged. This does not generalize resource
metadata or implement production worker integration; W2 remains incomplete.

### W2 mixed-resource compiler-free execution (checkpoint262)

The isolated compiler-free parent now executes paired SM5.1/DXIL shaders
containing a divergent two-texture SRV array, texture UAV, sampler table,
raw UAV and CBV in independent register spaces. All five original declarations
and physical ranges survive worker retirement and shared metadata overwrite.
The parent checks unique declaration/range coverage, independent heap prefixes
and complete resource classifications before using the shared normalized-root
validator and borrowed dispatch preparation.

Independent point/linear/null sampling and CBV/raw-output oracles cover live
destination/CBV/sampler rebinding, real access denial, cancellation without
resource access, unwind, guarded storage and recovery. Duplicate logical ranges
with disjoint physical slots and incorrect image dimensions reject without
invocation. The strengthened paired fixtures pass52.48s. Clean f72d78adbd42
passes native11/104.32s, all eight exact transport controls and actual
check-feme4591 expanded/1508 physical cases/806.91s,15 skipped/10 unsupported.
Every checkpoint261 physical name is retained, plus the new mixed DXBC fixture.
Main/package provenance and matching DLL hashes pass; the startup admission
and482476032-byte retained-fault baseline remain unchanged.
Private test protocol6 adds only the mixed fixture selector;
bridge24/profile242 and production compilation remain unchanged.

This closes the empty/raw-only experimental metadata-fixture restriction,
not arbitrary metadata semantics, startup accounting, production worker
integration or the remaining W2 operation matrices. W2 remains incomplete.

### W2 compiler-free normalized root validation (checkpoint261)

The public compiler's existing normalized root projection/checker now lives
in a shared compiler-free helper. Both production validation and the isolated
parent consume that same allocation-free mechanism, rather than duplicating
root compatibility logic. The parent projects retained original requirements
after shared metadata has been overwritten and checks compatible roots,
wrong-space rejection, exact reader-error propagation and fresh recovery.
Six initial compiler/transport fixtures pass13.09s.
Clean guarded3210af44782d passes native10/57.60s, exact943 public controls/
330.84s, all11 quota phases,278 additional root controls/198.53s and both
calibrated allocation-free root observers. All six15/17/19-control transports
pass shared root checking after metadata overwrite. Actual check-feme passes
4590 expanded/1507 physical cases/522.84s,15 skipped/10 unsupported, preserving
checkpoint260's exact names. The guard-order regression and verified fix are
retained separately in the implementation log.

The parent adds only the borrowed DXIL binding runtime and its BinaryFormat/
TargetParser/Support dependencies, not IR, MLIR, ORC or the compiler DLL.
General signature/resource metadata fixtures, other startup lifetimes and
production worker integration remain required. W2 remains incomplete.

### W2 admitted worker executable and initial stack (checkpoint260)

The experiment pins its actual worker executable against write/delete, checks
bounded PE64 headers and reserves granularity-rounded SizeOfImage plus the
complete SizeOfStackReserve before CreateProcessW. These conservative charges
survive process/thread retirement and file closure; failed file close or
uncertain child retirement retains them. No image/stack multiplier or compiler
memory exclusion is introduced.

Before resuming each actual child, VirtualQueryEx measures the loaded main
image reservation and the complete initial stack reservation selected by its
real suspended-thread context. Both must fit their prior charges. Controls
check one-byte-short quota denial without process creation, an actual
write/delete sharing violation, native creation rollback, charge-through-close,
retained close/join failures, restored imports and recovery. Four focused
fixtures/all six paired transports pass8.84s.
Clean caa227bb8560 additionally passes native9/56.01s, all six15/17/19-control
transports and actual check-feme4590 expanded/1507 physical cases/518.59s,
15 skipped/10 unsupported, preserving checkpoint259's exact names. Each
startup allowance is89849856 bytes; every job restores the482476032-byte
explicit retained-fault baseline.

This covers the main executable and initial thread, not the loader's DLL
graph, additional threads/stacks or other address/startup infrastructure.
Shared-view address reservations, general metadata validation and production
callback integration remain required. W2 remains incomplete.

### W2 admitted process-attribute storage (checkpoint259)

The experiment now reserves a complete granularity-rounded committed
process-attribute allocation before VirtualAlloc, instead of uncharged
HeapAlloc storage. It keeps that charge through native list deletion/free;
failed allocation rolls back without publishing partial state and failed
free retains the charge. The existing actual allocation observer additionally
checks attribute quota denial, native null-return rollback, charge-through-free
and recovery. Every observed process creation includes this storage's charge.
Four focused fixtures/all six paired transports initially pass8.27s.
Clean c4326f8c60d4 additionally passes native9/50.54s, all six15/17/19-control
transports and actual check-feme4590 expanded/1507 physical cases/533.28s,
15 skipped/10 unsupported, preserving checkpoint258's exact names. Actual
attribute capacity is65536 bytes; every job restores the302776320-byte
explicit retained-fault baseline.

This admits the caller-owned attribute buffer, not additional OS/kernel
bookkeeping, image/full-stack/address/startup infrastructure, general metadata
or production integration. W2 remains incomplete.

### W2 admitted shared transport backing (checkpoint258)

The experiment now reserves its complete granularity-rounded shared
message/input/payload section before CreateFileMappingW and keeps that charge
through both parent unmap and section-handle closure. Native creation/map
failure rolls back without publishing partial output. Failed unmap/close or
uncertain child retirement retains the shared backing's charge; inherited
worker views cannot outlive a refunded allowance.

Actual executable-local observation verifies creation/map/unmap/close charges,
quota denial without native allocation, failure rollback, retained cleanup
failures, restored imports and fresh recovery. Each job's pre-creation charge
now includes its actual shared section. Four focused fixtures/all six
DXBC/DXIL transports initially pass8.86s. This is shared backing admission,
not per-view address-space/kernel bookkeeping, process attributes, images,
full stack/startup or production integration. W2 remains incomplete.
Clean2a42b166ac6e additionally passes native9/49.12s, all six15/17/19-control
transports and actual check-feme4590 expanded/1507 physical cases/523.72s,
15 skipped/10 unsupported, preserving checkpoint257's exact names.

### W2 admitted enforced worker window (checkpoint257)

The experiment reserves the real enforced256MiB worker private-commit ceiling
from the existing process-wide ledger before creating its job/process.
The child retains that lease through process join and verified zero active
job members. A failed join cannot refund the allowance; a lower tight-OOM
probe limit does not refund its originally reserved window prematurely.

Actual executable-local CreateProcessW observation verifies each job's
pre-creation charge and no creation on quota denial. A bounded native
creation failure rolls back fully. Two injected join failures exercise
retention with an actual child; a separately held process handle verifies
exit after job closure before testing fresh workers. All modified imports
are restored. Four focused fixtures, including all six DXBC/DXIL transports,
initially pass8.80s. Fixtures explicitly configure the existing1GiB override
to accommodate deliberately retained fault-control allowances on smaller
hosts; this is not a new production cap or actual256MiB pressure allocation.

This admits an enforced private-commit window, not total worker memory.
Shared transport, mapped images, full stack/address reservations, startup
and other infrastructure, general metadata and production integration remain
required. The public in-process counterexample and other W2 gates remain open.
Clean36cadfc75fd7 passes native9/51.34s, every six-transport pre-creation/
retirement assertion and actual check-feme4590 expanded/1507 physical cases/
564.27s,15 skipped/10 unsupported, preserving checkpoint256's exact names.

### W2 admitted parent artifact storage (checkpoint256)

The compiler-free experiment now reserves its actual granularity-rounded
metadata/stage owner before a fallible committed VirtualAlloc and its complete
16MiB executable/groupshared arena before allocation, using the existing
process-wide ledger. Metadata views remain pinned to the stable owner.
Charges survive destruction through actual VirtualFree; failed frees retain
their charges, and failed unwind-table removal retains the referenced mapping
and imports rather than freeing registered backing.

Actual executable-local import observation checks pre-allocation charges,
zero allocation calls on quota denial, unchanged output, native allocation
failure rollback, charge-through-free and recovery. Bounded failure controls
deliberately retain one owner and two arenas until supervisor exit, including
a genuinely registered unwind table; their charges cannot be reused.
Every compiler job must return to that explicit retained baseline. The shared
ownership allocator test reuses the same private import-slot helper.
Initial native9 pass54.53s; the additional registered-unwind control also
passes. These are experimental owner/mapping lifetimes, not production
compiler integration or admission of worker, startup, images, full stacks,
shared transport and remaining runtime infrastructure. W2 remains incomplete.
Clean344acfb1a854 additionally passes native9 and all six15/17/19-control
DXBC/DXIL transports, including allocation order, retained failures and every
job's restored ledger. Actual check-feme passes4590 expanded/1507 physical
cases/541.66s,15 skipped/10 unsupported; exact checkpoint255 names are preserved.

### W2 reusable process-wide admission ledger (checkpoint255)

The existing budget policy/reservations and retained-memory callbacks now live
in a standalone Windows source, without heap/DDI/compiler dependencies.
Every native heap consumer links that same implementation once; the compiler's
existing callback getter delegates to its common provider. The compiler-free
supervisor can reuse the policy without linking a second implementation or the
UMD. Automatic/explicit caps, headroom checks, token accounting and release
order remain unchanged.

A supervisor control checks real callback charging, over-cap denial with null
output, full release and fresh recovery against the same ledger snapshot.
Main/package builds and native9 initially pass53.84s. This is prerequisite
reuse, not parent artifact/worker admission: actual owner/mapping charging and
full worker/startup/image/stack/shared lifetime integration remain required.
Clean c3f4e0377fa9 also passes native9, exact943 public controls and all eleven
quota phases,278 extra root controls, calibrated allocator controls and all six
transports. Actual check-feme passes4590 expanded/1507 physical cases/544.27s,
with15 skipped/10 unsupported and the same exact names as checkpoint254.

### W2 complete-field compute metadata transport (checkpoint254)

The compiler-free-parent experiment now preserves every original binding
requirement field rather than enumerating the lossy public binding ABI. Its
private protocol5 also retains entry names, complete root-constant coordinates/
minimum offset, sampler-heap usage, static heap indices, signature bytes and
stage side effects. Parent-owned fixed metadata storage backs borrowed stage
views; overwriting the retired worker's transport names/signature/indices/
requirements leaves invocation metadata intact.

Existing paired empty/raw-UAV/CRT transports initially pass; the actual DXIL
buffer control retains memory-write flags16, an8-byte compute signature and
one static heap index. New malformed original-requirement and byte-span controls
reject before invocation with intact guards and fresh successful recovery.
Clean1dd4c1da5f07 passes native9/50.51s, exact943 public controls/331.13s
(941 required), all11 quota phases and278 additional public root controls/
130.72s. All six15/17/19-control transports pass metadata overwrite, malformed
record/span, invocation and retirement checks. Actual same-shell FeMe-preflight
`check-feme` passes4590 expanded/1507 unique physical in535.54s,15 skipped/
10 unsupported; every physical name equals253. The supervisor still links only
CPU runtime/LLVM Support/Demangle, with no compiler or original-getter export.
Capacity limits remain checked test-prototype limits, not production admission
or general shader/graphics acceptance. Complete general metadata validation and
fixtures, fallible charged parent ownership, worker production integration,
startup/image/stack/shared lifetime accounting and other W2 gates remain.

### W2 native normalized-root consumer (checkpoint253)

Native compute pipeline validation now projects the retained root's actual
parameters, ranges and samplers under its existing registry lock. It no longer
reconstructs an owned frontend root plan. Remove the unused serialized owner,
leases, scratch copies and native D3D12 serializer call. Native creation now
checks known/local flag combinations and cross-class table-slot overlap before
publication, preserving the serializer/frontend checks being removed;
same-class slot aliases with disjoint registers remain valid.

Focused DDI controls cover malformed flags, local-root combinations, adjacent/
APPEND/aliased/unbounded table slots, unchanged private outputs and recovery.
Native9 pass47.68s after updating the empty-root admission expectation to its
actual smaller ownership. The packaged warning-clean build also audits the new
compiler export. Removing real storage changes quota alignment: three fewer
timestamp rows restore the measured control-block denial window, and all11
distinct denial diagnostics/recovery pass. Clean2b12f9a48172 passes native9/
48.50s, exact943 public controls/327.76s (941 required), and278 additional
public root/unbounded/indirect controls/134.42s. All six worker transports and
actual native/normalized-root allocation controls pass. Actual same-shell
FeMe-preflight `check-feme` passes4590 expanded/1507 unique physical in535.47s,
15 skipped/10 unsupported, preserving every physical name from251.
This removes a concrete native construction/reparse gap, not general compiler
construction, full worker/lifetime admission or the other W2 gates.

### W2 normalized-root bridge (checkpoint252)

An additive private bridge projects borrowed normalized root records into the
shared checker against complete retained shader requirements. It validates all
declared rows, preserves reader error classes (including late failures), rejects
S_FALSE within declared counts and emits bounded scalar diagnostics without
constructing LLVM errors. Existing serialized-root APIs and bridge24 remain.
The existing retained-wrapper compatibility matrix compares both paths,
including2033 static samplers; malformed-reader and recovery cases also pass.
An actual compiler-import probe calibrates four requests/192 bytes, observes
one504-byte request in the old positive parser, and zero requests in normalized
positive, uncovered, malformed and recovery calls. Imports are restored.
Checkpoint253 above integrates the native UMD and removes its serialization;
this additive foundation does not close production compiler admission or W2.

### W2 native root-validation scratch (checkpoint251)

The actual Debug UMD validator still made one unadmitted CRT allocation for
every nonempty root before its retained-storage leases. A calibrated actual
native-function probe observes this for accepted CBV/table/sampler roots and
overlap rejection, including2033 samplers and a last-record duplicate. The
validator now replays only the previously validated original input prefix
instead of allocating a binding-extent array. Existing order, error classes,
overlap/visibility rules and quadratic comparison complexity are preserved,
with constant stack storage.

The same nine actual-function controls now observe zero allocations; the CRT
positive calibration remains one. Initial native9 pass in49.49s. Clean
ddcda959e45a additionally passes exact943 public controls/348.60s (941 required),
native9, all11 quota phases and all six paired transports. Its actual
same-shell-preflight `check-feme` passes4590 expanded/1507 unique physical in
521.04s,15 skipped/10 unsupported, with the exact same physical names as250.
The nine actual root probes still allocate zero on that committed source.
This removes native root-construction scratch,
not the public pipeline's separate serialized-root frontend reconstruction or
general compiler/worker admission. Complete normalized native projection,
original binding/reflection/signature transport, production worker/lifetime
integration, unknown-layout clean refusal and remaining admitted-operation
matrices still gate W2.

### W2 shared normalized-root checker (checkpoint250)

Root coverage and shader/root compatibility now share a borrowed normalized
layout checker in a separate BinaryFormat/Support-only library. Readers project
the owner's actual binding/sampler records, without rebuilding LLVM containers.
Validation returns structured failures without allocating error strings; the
compiler wrapper preserves existing detailed diagnostics. Finite/unbounded
coverage, class/space/visibility, static sampler reduction modes, root descriptor
eligibility and native heap flags use the same algorithm.

All33 root tests initially pass, including the existing IR/captured-requirement
matrix and two direct flat-layout controls with no parser. The latter also
prove that refreshed validation reads the actual owner records. Clean
af422e78057a passes exact943 public controls/335.74s (941 required), native9,
all11 quota phases and all six paired transports. Actual same-shell-preflight
`check-feme` passes4590 expanded/1507 unique physical in547.57s,15 skipped/
10 unsupported; complete DXIL gtest partitions and unchanged other physical
names are audited. The runtime object imports only visibility validation,
assertion and stack-cookie support, not allocators/LLVM Error/IR.
The native public bridge still reparses serialized
roots: integrate a checked projection over its existing normalized records,
with native diagnostics, before claiming allocation-free public root checks.
Full original binding/signature/reflection transport, fallible parent ownership,
production worker/lifetime admission, unknown-layout clean refusal and remaining
admitted-operation matrices remain. This is a shared semantic foundation, not
compiler admission or W2 closure; no bridge/profile/policy change is made.

### W2 runtime-stage public and graphics storage (checkpoint249)

Shared public shaders and all software graphics stage slots now retain
ExecutableStage, including tessellation/geometry/task/mesh paths. Existing
compiled shared pointers convert without a second control block. Runtime binding
helpers accept borrowed reflection; signature and fragment-side-effect lookups
avoid copying full artifact metadata. The graphics library depends on the CPU
runtime, with compiler dependencies explicit at compilation/test producers.

A native vertex stage with no JIT is retained through a graphics pipeline,
consumes its borrowed signature and reflected nonzero descriptor slot, executes
permuted invocations, and retires its metadata owner exactly once. Initial
graphics431 pass in12.365s; native9 pass in52.62s. Clean16da880dfe9a additionally
passes native9/46.97s, exact943 public controls/352.53s (941 required),
all11 quota phases and all six paired transports with stage retirement.
The full build exposes one Vulkan test's transitive compiler-header dependency;
68a16b69c5dc corrects its explicit include without changing production sources.
Its actual same-shell-preflight `check-feme` passes4588 expanded/1506 unique
physical in545.78s,15 skipped/10 unsupported; complete graphics partitions
and unchanged non-graphics physical names are audited. Complete original
binding/reflection/signature transport, fallible
parent artifact construction, normalized root validation and production worker/
full lifetime admission remain, alongside unknown-layout clean refusal and
other admitted-operation gates. W2 remains incomplete.

### W2 compiler-free stage runtime (checkpoint248)

Native ownership, borrowed typed reflection/signatures, resource preparation and
invocation now have a separate Support-only runtime library. Ordinary compiled
stages derive from the runtime stage while retaining their existing owned
metadata and JIT. Custom moves rebind borrowed views after short-string and
container moves. The transport parent now uses the real runtime stage and
checked borrowed descriptor preparation instead of duplicating its raw ABI.
Stage retirement owns executable mappings, unwind registrations and executor
module references; paired DXBC/DXIL fixtures require actual release.

Clean `9d3a44afbefe` passes native9 in47.07s, exact943 public controls in322.25s
(941 required), all11 quota phases and actual allocator/ownership probes.
All six paired transports retire runtime-owned code, unwind tables and module
references. The parent's static link includes only the runtime and LLVM
Support/Demangle, not compiler/IR/MLIR/ORC libraries. Actual same-shell-preflight
`check-feme` passes4587 expanded/1506 unique physical in535.57s,15 skipped/
10 unsupported. The first public sweep's quota-window regression is preserved
and corrected without weakening phase checks; the extra gtest partition is
audited against the successful run, not mistaken for a test failure.
This is not public compilation isolation or complete
admission. Next, convert public/shared graphics stage storage to the runtime
type; transport complete reflection/signatures and original binding requirements
into fallibly owned parent storage; reuse normalized root validation without
LLVM container reconstruction; integrate production workers and charge all
worker/parent/shared/startup/image/full-stack/artifact infrastructure. Preserve
public denial/recovery, unknown-layout clean-refusal and remaining admitted-
operation gates. W2 remains incomplete; no policy exclusion or new product
capacity is introduced.

### W2 executor-symbol transport (checkpoint247)

An actual grouped DXIL sine shader exposed the next transport blocker:
ordinary worker compilation succeeded, but remote compilation rejected sinf.
Explicit COFF linking can now replace process-symbol lookup with executor lookup,
without falling back to worker addresses. The compiler-free parent resolves and
holds its own module exports through artifact retirement. Paired DXBC/DXIL
fixtures check real sine results through the existing180-word groupshared,
rebinding, access-denial, cancellation, recovery and unwind controls.

Seventeen external-shader controls additionally require genuine missing-parent
symbol failure, malformed symbol-packet rejection, no invocation and fresh
recovery. Ordinary empty/buffer experiments retain14/15 controls. This does not
change ordinary public compilation or establish full import/artifact transport.
Clean `4b3216a384ba` passes native9 in47.47s, exact943 public controls in329.74s
(941 required), all11 quota phases and actual allocator/ownership probes.
All six direct14/15/17-control transports pass. Actual same-shell-preflight
`check-feme` passes4586 expanded/1505 unique physical in523.74s,15 skipped/
10 unsupported. The production585-request/152444-byte pre-admission compiler
counterexample is independently reproduced, not closed by this transport hook.
Finish general reflection/signature ownership, other binding classes/stages,
synthetic/common/multi-object handling, production integration and complete
worker/parent/shared/startup/image/full-stack/artifact admission. Unknown-layout
clean refusal and remaining admitted-operation gates remain; W2 is incomplete.

### W2 parent-bound buffer transport experiment (checkpoint246)

The compiler-free parent can now consume pointer-free actual range, binding and
groupshared reflection for matching DXBC/DXIL raw-UAV shaders. After worker
retirement, six5x3x2-thread groups exchange data through parent groupshared memory
and read/write180 guarded words. Scalar checks cover every word, changed
descriptor storage, unchanged old storage, real access denial, cooperative
cancellation and fresh recovery. Actual Windows unwinding remains mandatory.
Invalid heap-slot reflection is rejected before invocation after successful
native compilation; buffer runs have fifteen controls, empty runs retain14.

Clean `7ee1fcbfccb4` passes native8 in46.01s, both direct fourteen-control
empty transports and both fifteen-control buffer transports. Actual
same-shell-preflight `check-feme` passes4585 expanded/1504 unique physical
cases in508.15s,15 skipped/10 unsupported. Production sources are unchanged
from checkpoint245; its943 public controls/all11 quota phases remain pinned
to that earlier run, not relabeled as fresh evidence.

This is a fixed-capacity, single-raw-u0 diagnostic slice. Finish general binding/
reflection/signature transport, external symbol resolution, synthetic/common
and multi-object handling, production public compilation and complete admission
of worker/parent/shared/startup/image/full-stack/artifact infrastructure from the
same process-wide cap. Unknown-layout clean refusal and remaining admitted-
operation gates remain. No production compiler implementation, profile/bridge,
registration, policy exception or accounting exclusion changes; W2 is incomplete.

### W2 executable-section transport experiment (checkpoint245)

The kernel-limited worker can now relocate real code for a distinct, compiler-free
parent address space. A bounded packet protocol transports allocated sections
and their original logical sizes separately; the parent applies final memory
protections and owns unwind registration. Both raw DXBC and DXIL must execute
the transported empty compute shader after the worker and its LLVM/ORC stage
have retired. Parent guard/cancellation callbacks and actual table-driven
unwinding through generated code are required, not inferred from compilation.

Fourteen controls retain the original eight worker controls and add actual
parent execution, rejected oversized logical metadata, rejected oversized
writes, rejected entry addresses, rejected mixed admission and fresh transport
recovery. Rejection phases, intact canaries, no accidental invocation and
zero active job members are mandatory.

Clean `fdb0904d6bd9` passes both direct fourteen-control experiments and native7
in45.45s. The exact943 public controls pass in395.69s (941 required), with all11
quota phases, ownership recovery and calibrated allocator probes intact.
Actual same-shell-preflight `check-feme` passes4585 expanded/1504 unique physical
cases in523.83s,15 skipped/10 unsupported. This is scoped validation, not a new
complete public compiler-gate sweep or CTS execution.

This is not public compilation or full shader transport. Finish runtime-binding/
reflection and external-reference transport, synthetic/common and multi-object
handling, and production admission of enforced worker ceilings plus parent/
shared/startup/image/full-stack/artifact infrastructure from the same existing
process-wide cap. Establish public denial/recovery without rebuilding LLVM/ORC
in the parent. Unknown-layout clean refusal and remaining admitted-operation
gates remain open. No new refusal exception or accounting exclusion is selected;
profile242/bridge24 remain unchanged and W2 remains incomplete.

### W2 kernel-limited compiler-process experiment (checkpoint244)

The new persistent raw-DXBC and DXIL gates exercise the real compiler inside a
creation-time Windows job with a hard256MiB private-commit ceiling. They verify
the actual single worker PID, configured process/job limits, retained native
stage destruction, unchanged input/guards and zero active members after join.
A calibrated real allocation denial precedes successful compilation, genuine
tight-quota compiler OOM, recovery, native invalid-input failure, unrelated exit,
timeout and a final fresh-worker recovery. No host-wide pressure is generated.

Clean `6258ad353a13` passes native/compiler/isolation7 in45.77s and both direct
eight-control worker experiments. Actual `check-feme`, after the same-shell
FeMe Vulkan identity preflight, passes4585 expanded/1504 unique physical cases
in515.84s,15 skipped/10 unsupported. Main/package compiler hashes match and the
public native provenance control identifies that exact source revision.

This is an experimental prerequisite, not the public compilation path or a
complete memory boundary. Finish checked executable/reflection/binding transport
and parent loading/execution without unaccounted LLVM/ORC construction; pre-admit
worker ceilings, parent/shared transport, infrastructure and complete retained
lifetimes from the same existing process-wide allowance. Job private commit
alone does not cover shared mappings, image mappings or reserved stacks.
The256MiB test ceiling and current-commit-plus64KiB failure probe are not product
admission settings or shader-size multipliers. Public quota denial/recovery,
unknown-layout clean refusal and remaining admitted-operation gates stay open.
Profile242/bridge24 and the public inventory are unchanged; W2 is incomplete.

### W2 shared-control-block pre-admission (checkpoint243)

Implementation `ac682e3848c9` replaces the late shared-JIT-control-block charge
with exact admission before allocation. The rebound standard-library request
and its aligned callback/lease header are charged together. Quota denial
preserves the native error without allocating that control block; a real null
malloc result becomes E_OUTOFMEMORY, destroys the incoming stage and rolls back
the lease. Weak references retain the charge until storage is freed. A narrowly
scoped exception-enabled helper contains these failures; compiler/LLVM flags
remain exception-disabled, cached and assertion-enabled.

The new persistent regression calibrates its own executable's actual malloc
import, measures zero allocations before reservation, zero control-block calls
on quota denial and one failed call after admission. It verifies exact requested
bytes, destruction/rollback, malformed callbacks and weak-tail accounting, then
restores the import. `afff915dbc66` subsequently replaces hard-coded PE64 types
in that test with native Windows aliases; the exact test passes again in0.40s.
This is not a new capability/profile: profile242/bridge24 and10955 required/
10976 compiler/11010 total public-package registrations remain unchanged.

Clean `ac682e3848c9` passes943 exact public controls in377.49s (941 required),
native/compiler/ownership6 in40.43s, all11 quota phases, both at-limit markers,
owner/cell recovery, both trace modes and three calibrated allocation probes.
Actual same-shell-preflight `check-feme` passes4584 expanded/1503 unique physical
cases in493.55s,15 skipped/10 unsupported. The updated persistent allocator
regression is included in that full run; the later native-PE alias adjustment
has its separate focused result above.

The broader compiler counterexample remains: warmed simple DXIL still requests
585 direct CRT allocations/152444 cumulative bytes before its first admission
callback, even when that callback denies all allowance. Exact control-block
admission does not cover parser/import/LLVM/ORC construction, exception-runtime
infrastructure or all retained JIT metadata. Unknown-layout public clean refusal
and other admitted-operation prerequisites also remain open. No accounting
exclusion or isolation architecture is selected; W2 is not complete.

### W2 explicit sampler mip LOD (profile242)

Adds256 required RGBA32 FLOAT2D/2D-array controls: all eight basic min/mag/mip
filter combinations via four paired patterns, full/fractional sampler clamps,
typed/typeless storage, dynamic/static samplers and owned/reference normal/held
routes. Twelve lanes exercise source LODs-1,-0.25,0,0.5,0.75,2 with sampler
bias+0.25 and both mips visible. Independent literal spatial values and
fractional-mip blending check bias/clamp/filter ordering without nearest-mip
half ties. D3D11.3 explicitly honors sampler bias for `sample_l`; independent
stock controls agree.

Dimensions/mip counts, replacements, nulls, full physical mip/layer bytes,
padding, upload/output guards, replay and held teardown remain mandatory.
Initial numeric/storage/lifetime checks pass on both routes, but128 owned
controls fail the old copy-count audit; updating it to include the new physical
readbacks yields all256 PASS in141.27s. This is a fixture audit correction,
not a production runtime fix. Native/compiler and sampler-shader5 pass44.01s;
eight invalid fixture format/dimension CLI checks reject before device work.
Profile242/bridge24 has10955 required/10976 compiler/11010 total registrations.
No tolerance/capability/runtime/ABI change. Remaining admitted operations,
construction/accounting and unknown-layout clean refusal keep W2 open.

Clean `c19fcf176c90` passes all4531 exact sampler/residency/ownership controls
in1398.39s (4529 required), compiler/DDI and sampler-shader5 in44.96s,
all11 quota phases, both at-limit markers, owner/cell recovery, both trace
modes and three calibrated allocation probes. Actual same-shell-preflight
`check-feme` passes4583 expanded/1502 physical cases in492.52s,15 skipped/
10 unsupported. This is scoped coverage, not all10976 public compiler controls.

The bounded compiler-allocation follow-up confirms a closure blocker on this
same build: before its first admission callback, warmed simple DXIL issues585
direct CRT allocation requests/152444 bytes; the buffer fixture issues940/
203380. Denying the first reservation does not prevent these requests. A
calibrated process-local four-import observer forwards allocations unchanged,
restores every import, and checks native null-output OOM/lease rollback. Counts
are cumulative requests, not live/peak/total memory or public pressure proof.
Context/import/LLVM construction and ORC bookkeeping need an actual fallible,
lifetime-tracked allocation boundary; guessed scratch reserves or more passing
sampler gates cannot close this requirement. No architecture, exception or
accounting exclusion is silently selected.

### W2 sampled-only normalized sampler fixtures (profile241)

Adds672 required controls for the already-admitted RG8/R16/RG16 UNORM formats,
using separate sampled-only metadata rather than extending typed UAV fixtures.
Each format has112 normal controls over seven shapes,80 mirrored controls over
five noncube shapes and32 cube/cube-array seam controls, with typed/typeless,
dynamic/static and owned/reference normal/held routes. Independent stored
integer decoding scales by255 or65535; original payloads, defaults, dimensions,
nulls, replacements, upload/output guards and replay remain required.
Owned numerical checks stay strict, and the stock-only linear corner bound
uses the actual format codepoint.

All672 exact new required controls pass initially in229.01s; compiler/DDI4 pass
in10.14s. Twelve CLI negatives preserve pre-device rejection of these names in
UAV and unrelated Load fixtures. All twelve existing typed uncompressed
filtering formats and fourteen typed BC formats now have standalone sampler
fixtures, not complete sampler-operation coverage. No production/runtime/
capability/ABI change. Profile241/bridge24 has10699 required/10720 compiler/
10754 total registrations. Remaining filter/address/comparison/plane and
binding/resource/state/query/indirect/removal matrices, construction/accounting
and unknown-layout clean refusal keep W2 open.

Clean `3b20a1535947` passes all5439 exact affected image/sampler/atomic and
residency/ownership controls in1620.25s (5437 required), compiler/DDI4,
all11 quota phases, both at-limit markers, owner/cell recovery, both trace
modes and all three calibrated allocation probes. An initial main run is
interrupted during linker execution and has no final result; the exact case
passes separately. A fresh same-shell-preflight `check-feme` passes4583
expanded/1502 physical cases in554.93s,15 skipped/10 unsupported.
This is not a new complete10720-case public sweep.

### W2 uncompressed cube seams (profile240)

Adds256 required controls for the other eight existing uncompressed sampler
fixture formats. All nine formats now have288 cube/cube-array typed/typeless,
dynamic/static, owned/reference normal/held seam controls using independent
literal edge/corner taps and scalar values. Point samples, nulls, dimensions,
live replacements, source/output guards and replay remain mandatory. Shared
filterability validation removes a duplicate whitelist, retaining integer and
noncube rejection before device work; six negative CLI checks pass.

Initial288 controls pass256 and fail32 stock-only R8/RGBA8 UNORM corner cases,
with maximum absolute error0.000010252. D3D11.3 section7.18.16.2 permits
format-precision fixed-point filtering. Only these reference stored-channel
linear corners use a one-UNORM8-codepoint bound; owned checks retain1e-6 and
the existing two-ULP corner floor. No point/edge, missing-channel, null,
floating/SRGB or BC check is relaxed, and no production filtering changes.
All288 controls then pass in58.14s.

Clean `28fedfc7f7a3` passes all1487 exact selected cube/residency/ownership
controls in291.69s (1485 required), including all1472 cube-sampler controls.
Compiler/DDI4 pass in8.18s; all11 quota phases, both at-limit markers,
ownership/cell recovery, both trace modes and three calibrated allocation
probes pass. Actual same-shell-preflight `check-feme` passes4583 expanded/
1502 physical cases in672.13s,15 skipped/10 unsupported. This is scoped
coverage, not a new complete10048-case public sweep.

Profile240/bridge24 has10027 required/10048 compiler/10082 total registrations.
Standalone sampled-only RG8/R16/RG16 UNORM fixtures, other admitted binding/
resource/state/query/indirect/removal matrices, full construction/accounting
and unknown-layout clean refusal remain open. W2 is not complete.

### W2 compressed cube seams and HDR cancellation (profile239)

The existing80-lane seam workload now covers all14 BC formats on cube/cube-array
typed/typeless storage, dynamic/static samplers and owned/reference normal/held
routes, adding448 required gates. Literal face/tap coordinates and independent
scalar/block oracles check all12 edges/eight corners, point controls, linear
face blending, nulls, dimensions, live replacements, replay and every source/
physical/output guard. BC6/BC7 use uniform independently known endpoint blocks;
existing multi-mode spatial decode controls remain unchanged.

Initial480 seam controls expose eight owned signed-BC6H cube-array failures;
stock passes. The old weighted corner blend loses a small residual after
cancelling opposite-sign HDR values. Shared CPU filtering now distributes the
ambiguous tap's weight over the three real taps and accumulates in FP64 before
FP32 conversion, only for weighted corners. No tolerance, noncorner/nearest/
comparison/MIN/MAX path, capability or ABI change. A focused uncompressed
all-eight-corners regression fails before the fix and passes afterward;
all26 cube runtime unit tests pass.

After the fix, all1216 exact required cube-sampler controls pass in239.04s,
including every448 new BC seam gate and all32 prior float seam gates.
Compiler/DDI4 pass in7.64s. Existing scalar tolerances and byte guards remain
unchanged; the eight failed controls are repaired, not skipped or relabeled.

Clean `a4a5fa499ee6` passes exact1231 combined cube/residency/ownership controls
in236.56s (1229 required), compiler/DDI4 in6.78s, all11 actual quota phases,
both at-limit positive markers, ownership/cell recovery, both trace modes and
three calibrated allocation-free probes. Actual same-shell-preflight
`check-feme` passes4583 expanded/1502 physical cases in665.77s,15 skipped/
10 unsupported. This is scoped coverage, not all9792 public compiler controls.

Profile239/bridge24 has9771 required/9792 compiler/9826 total registrations.
This closes a bounded BC seam gap, not all retained-shader/binding/filter
matrices, construction/accounting or unknown-layout clean refusal; W2 remains
in progress.

### W2 bounded residency handle scratch (profile238)

Native MakeResident/Evict use32 inline caller-stack handles, preserving duplicate
occurrences, input order, flags, one KMD call and original paging outputs.
Arbitrarily larger lists retain exact-size charged fallible storage, freed before
the reservation retires.32 is the measured inbox-runtime batch size, not a
universal DDI maximum. Native controls exercise1/32 inline calls at a completely
reserved allowance, genuine33/1024-handle denial, exact callback-time charges,
KMD failure rollback and recovery. The existing public4MiB gate additionally
requires1024 duplicate synchronous/queued requests at the metadata limit,
balanced evictions, exact fence completion and full payload/GPUVA preservation.

Initial compiler/DDI4 pass in7.50s and the public memory-admission fixture passes,
including all11 existing phase-specific denials and the new residency marker.
The unchanged calibrated observer measures zero native residency CRT allocations
across74 callbacks, versus72 previously, with3 allocations/1248 bytes in its
real native allocating calibrator and restored entry bytes.
Profile238/bridge24 retains9323 required/9344 compiler/9378 registrations.
Larger fallback denial is native evidence, not clean public late-OOM evidence.
General construction/accounting, unknown-layout clean refusal and remaining
admitted-operation matrices still block W2 closure.

Clean `4d1babaf39f0` passes all15 selected public controls in5.86s
(13 required and two existing placed-residency diagnostics), compiler/DDI4
in8.12s, all11 actual quota phases, owner/cell denial/recovery, both trace modes
and calibrated sizing8/submission6/residency74 allocation-free observations.
Actual same-shell-preflight `check-feme` passes4582 expanded/1502 physical
cases in664.83s,15 skipped/10 unsupported. Exact names, inventory, source/DLL
identity, original entry restoration and protected notes are audited.
This is not a new complete9344 public sweep; the complete9332 baseline stays
pinned to236, with scoped1372 planar coverage at237 and these15 at238.

### W2 measured planar interoperability (profile237)

The fifteen original stock captures and eighteen guarded process diagnostics
establish compact NV12/P010/P016 array-major adjacent planes: DWORD rows and
16-byte full-layer strides. Stock private height includes both planes; normalize
only an exactly validated canonical allocation. Owned outgoing height stays
logical. Charged version1 trailers remain; new interleaved tables must exactly
match canonical geometry, while older256-byte-row/512-byte-slice plane-major
metadata remains readable. Malformed larger imports never fall back.

Planar imports restrict unused allocation UAV permission without enabling UAV
states/views. Plane access checks use actual plane spans, preserving independent
states and splits. Native canonical/new-version1/legacy scalar/array controls
cover all three formats at8x6,6x4,10x8 and14x6 with malformed metadata/mapping
rollback and UAV-state rejection.

Profile237/bridge24 adds12 required cross-UMD process gates, for9323 required/
9344 compiler/9378 registrations and1248 sharing/830 process controls.
Initial compiler/DDI4 pass in8.27s; all1372 selected public controls pass in
124.55s, including every new gate and existing plane/state/sharing controls.
Clean `7e8beaa1c5be` passes the exact1372 required public controls in168.66s,
compiler/DDI4 in16.92s, all11 quota phases, ownership/cell denial/recovery,
both trace modes and both calibrated allocation-free probes. Actual
`check-feme` passes4582 expanded/1502 physical cases in667.65s,15 skipped/
10 unsupported. This is a scoped public run, not all9344 controls; the complete
9332 baseline stays pinned to236. Six stock source-copy controls remain;
stock-to-stock planar import still fails independently and is not claimed as
passing parity or a new refusal exception. Unknown-layout refusal, full
construction/accounting and remaining W2 operation matrices stay open.

### W2 measured BC shared layouts (profile236)

The168 independent guarded process measurements justify explicit admission of
all21 BC storage formats in2D mip chains/arrays. Implicit BC geometry retains
block rows and uses16-byte slices/mip starts; required pitches, uncompressed
color and planar geometry are unchanged. The canonical selector now lists60
nonplanar formats, independently of codec/capability growth. Native canonical
and older512-byte-slice imports cover every BC format with and without arrays,
retaining exact pitch/extent, original mapping, malformed metadata rollback
and unsupported UAV-state rejection.

Profile236/bridge24 adds252 required public gates (84 same-process/168 process),
for9311 required/9332 compiler/9366 registrations and1236 sharing/818 process
controls. BC shapes use block-valid12x8 top dimensions, four mips, three array
layers and simultaneous access. Full payload/padding/guards, upload preservation,
exporter retirement and fresh replay remain mandatory. Storage-only format
lookup selects the longest prefix; BC1D/3D shapes are not admitted.
Initial compiler/DDI4 pass in8.02s and all1245 focused required public controls
pass in126.72s, including every252 new gate and1236 sharing/818 process
controls. Clean `11825ffcfc90` passes all9332 public compiler controls in1821.81s,
including every9311 required and all252 new gates. Actual `check-feme`
passes4582 expanded/1502 physical cases in662.50s,15 skipped/10 unsupported.
Compiler/DDI4, portable layouts21, source/DLL provenance, all11 quota phases,
ownership/trace controls and both calibrated allocation-free probes pass.
Foreign planes, unknown-layout refusal, compiler/
construction accounting and remaining W2 operation matrices remain open.

### W2 complete admitted color sharing (profile235)

The explicitly measured canonical set extends from27 to all39 locally
supported uncompressed color storage formats:26 mapped typed, nine TYPELESS
and four sampled-only formats. The192 new process measurements preserve exact
larger mip/array/1D-array/volume shapes, complete padding/guards, unchanged
upload, exporter retirement and fresh imported-resource replay.

Stock allocation UAV permission is not proof of resource UAV support.
The sampled-only RG8/R16/RG16 UNORM and RGBA8 SRGB imports now restrict that
unused permission through the existing sampled-only predicate, just as BC
imports already do. Canonical and older packed-row metadata controls cover
all39 formats and retain unsupported initial UAV-state/transition rejection.
The extra storage formats do not expand mapped UAV codecs or capabilities.
No geometry, private-data ABI, KMD permission or runtime error mapping changes.

Profile235/bridge24 adds288 required public gates (96 same-process/192 process),
for9059 required/9080 compiler/9114 registrations and984 sharing/650 process
controls. Initial compiler/DDI4 pass in15.75s; all993 selected required public
controls, including every288 new gate and984 sharing/650 process routes, pass
in134.86s. Exact manifest/selected/required names are audited. Clean validation
then passes on clean `73808973af88`:993 required public controls in143.15s,
native compiler/DDI4 in6.41s and actual `check-feme`4582 expanded/1502 physical
in706.92s,15 skipped/10 unsupported. Provenance, all11 quota phases, ownership/
trace/fence controls and both calibrated allocation-free probes pass. This is
not a full9080 public sweep; the complete8792 baseline stays pinned to234.
Foreign BC/plane and unknown-layout refusal,
compiler/construction accounting and remaining W2 operation matrices stay open.

### W2 mapped typed sharing layouts (profile234)

The measured DWORD-row compact contract now covers all26 mapped typed formats,
with R32_TYPELESS retained from profile233. Implicit uncompressed color aliases
use DWORD rows,16-byte nonvolume slices/mip starts and packed volume slices.
The foreign selector explicitly lists the verified formats; adding a codec or
view does not silently expand it. Required pitches, BC/planes, original mapping,
exact canonical extent and version1 trailer handling remain unchanged.

All416 independent process measurements pass. Preserve the earlier failing
R8 byte-packed-row candidate; its row1 mismatch establishes why four-byte row
alignment is required. Native controls admit all27 canonical formats and older
byte-packed-row/512-byte-slice metadata in1D/2D/3D, retaining invalid-header/
pitch/format and truncated-mapping rollback. Final initial compiler/DDI4 pass
in7.05s. All705 initial sharing, ownership/quota, command, fence, trace and
removal controls pass in124.97s, including552 additional required gates.

Profile234/bridge24 has8771 required,8792 compiler and8826 total registrations.
All696 sharing controls include458 process gates; the new184 same-process and
368 process gates cover the remaining23 typed formats with larger simultaneous-
access shapes, full padding/guards, upload preservation, exporter retirement
and fresh replay. Clean `b562262f9f85` passes all8792 public controls in2240.39s,
including every8771 required and all552 new gates. Actual `check-feme`
passes4582 expanded/1502 physical cases in905.96s,15 skipped/10 unsupported;
portable geometry21, compiler/DDI4, provenance, both allocation-free probes
and native ownership/quota/trace controls pass. The original post-run physical-
count audit is corrected without rerunning or relabeling the successful tests.
Foreign BC/plane and unknown-format contracts, compiler/construction accounting and the
remaining W2 operation matrices are not inferred.

### W2 canonical R32-family sharing (profile233)

The strict compact foreign selector now admits independently verified
R32_TYPELESS/FLOAT/SINT alongside UINT. Exact pitch, rounded extent, validated
dimensions/permissions, original-mapping checks and version1 trailer handling
are unchanged. Other families and unknown foreign layouts are not inferred.

Before implementation,48 guarded process measurements pass with only a restored
process-local format-gate adjustment;12 unmodified imports reproduce removal.
Permanent public controls require no override. All153 selected sharing,
ownership/quota, command, fence, trace and removal gates pass in14.46s, including
72 new required controls. They cover the three formats through same-process
and all four cross-process owned/stock combinations, four mips and larger
array/volume shapes with simultaneous access, complete padding/guards,
exporter retirement and fresh
replay. The previously rejected11x7 three-layer four-mip FLOAT description now
executes. Native compiler/DDI4 pass in12.65s, including all four R32 formats
in1D/2D/3D and wrong-family/pitch, truncated-map and rollback controls.

Profile233/bridge24 has8219 required,8240 compiler and8274 total registrations,
including144 sharing gates. This implements the known R32-family contracts;
it does not establish general unknown-layout refusal or complete W2 acceptance.
The full profile232 baseline remains separately pinned below.

At clean2c5b598da871, all153 selected required controls pass in17.48s.
Native provenance and calibrated sizing/submission allocation diagnostics pass.
Actual full `check-feme` passes4582 expanded cases and1502 physical tests,
15 skipped and10 unsupported, in705.63s after same-shell FeMe Vulkan preflight.
This is not a full8240 public sweep. Further read-only work reproduces23 other
mapped typed import removals and measures a416-control DWORD-row compact
candidate; it is not yet implemented and does not close those remaining gates.

### W2 public submission admission (profile232)

The new required owned-runtime control forces the two ownership boundaries
through public D3D12 under the explicit4MiB cap. Bounded query-heap calibration
fills the allowance without reading private ledger state and separately
measures fixed queue cost. An already recorded copy then requires exact
immutable-owner Close OOM, a healthy device, failed-list destruction,
allocator reset and fresh-list recovery.

A separate aligned window allows fixed queue/stack admission but denies its
compatible closed-recording cell. Two consecutive creations require exact
OOM, null outputs and no removal; retirement of the holder must permit queue
creation again. Both compatible queues execute changed upload patterns from
the recovered closed recording, with full readback guards and preserved
source bytes. Required native owner/cell markers distinguish these denials
from an unrelated earlier quota failure. The original eleven memory-admission
phases remain separately required.

At clean c0764d1b3934, all8168 public compiler controls pass in2066.63s,
including all8147 required gates,72 sharing controls and the new ownership
boundary. Portable layout21, compiler/DDI4, native provenance/commands/fences,
both trace modes and actual sizing/submission allocation diagnostics also pass.
Actual `check-feme` passes4582 expanded cases and1502 unique physical tests,
with15 skipped and10 unsupported, in927.55s after same-shell FeMe Vulkan
preflight. This adds public acceptance evidence to profile231's native
ownership tests; compiler/construction/infrastructure accounting, foreign
refusal and remaining W2 matrices remain open. No global pressure test or
new exception is introduced.

### W2 pre-admitted immutable submission ownership (profile231)

Successful direct-list Close now admits an immutable owner and one cell for
each compatible live queue, then transfers the original admitted command chain.
Queue creation admits cells for existing closed recordings. Execute no longer
allocates pending-submission nodes or clones commands and payload arrays.
Pending occurrence counts retain old owners across reset and list destruction.
Queue-local cell identities and end-of-Execute markers travel in positive
Ready deltas, each protected by a matching Done wait. The worker preserves one
batch across all lists in each Execute and resets predication per recording.
There is no finite production submission FIFO or late admission fallback.

A session-only Debug CRT probe calibrates against the actual native allocating
layout helper (three allocations), then measures zero submitting-thread
allocations in all six actual native Execute callbacks during the guarded
trace. Its process-local entry redirect is restored and the DLL file is
unchanged. This does not claim that worker/compiler construction is allocation
free.

Native controls require exact list-local Close OOM, healthy device state,
allocator/new-list recovery, queue-cell denial with backend/allowance rollback,
and allocation-neutral duplicate submissions held across two list resets.
The ordered fake KMD retains every Ready/Done packet rather than coalescing
signals; duplicate and replacement recordings retire to the exact completion
value10 and original allowance.

Two required public owned/reference controls use an atomic counter and literal
tag trace `1,2,1,1,1,3`, complete readback guards and unchanged upload bytes.
They fence completed replay, then hold pending replacement recordings behind
a gate and release their list objects before opening it. Allocators and
referenced objects remain alive through completion. The initial proposed
unfenced replay/allocator-retirement experiment is not a valid stock oracle;
the documented D3D12 replay/lifetime contract governs the corrected control.
Native defensive duplicate-DDI coverage is not a public API extension.

Clean125e9a53141c passes portable21, focused4, all8167 public compiler
controls in1730.05s, including all8146 required gates and72 sharing controls
among8201 registrations. Actual `check-feme` passes4582 expanded cases/
1502 physical records in710.53s, with15 skipped/10 unsupported, after
same-shell FeMe Vulkan preflight. The control-block query holder changes
8454 to8445 to preserve that exact denial phase under the changed command
metadata; all eleven required quota markers and recovery checks pass.
Profile231 retains bridge24 and the in-progress product boundary.

This removes native submission snapshot storage, not compiler/LLVM/ORC
construction scratch, other infrastructure, foreign unknown-layout refusal or
the remaining admitted-operation matrices. W2 remains **in progress**.

### W2 allocation-free native resource geometry (profile230)

Portable prerequisite5258671c5d57 adds caller-owned layout output while
preserving the allocating vector API for existing clients. Native
implementation154b4269fc2d replaces resource geometry's vector with a fixed
16-entry table and an explicit mip/plane count. The admitted dimensions need
at most15 mip records, or two records for a supported single-mip planar
texture. Sizing fills stack storage; creation and opening retain the table
inside the actual charged resource private object. Buffers also pay that
complete inline size. No separate vector-capacity charge remains.
Compact/legacy layouts, explicit pitches, mapping validation and backing
ownership are unchanged.

A bounded Debug CRT probe first detects three allocations through the actual
native allocating helper, then observes zero in eight actual sizing callback
cases: mipmapped arrays, 1D arrays, volumes, maximum15-mip geometry, small
placement and NV12/P010/P016 arrays. The maximum geometry case queries size
only; it does not allocate that backing. All21 portable geometry tests,
four compiler/DDI fixtures, raw provenance/six-dispatch/fence/admission
controls and78 public sharing/quota/fence/removal controls pass.
The larger resource metadata changes the bounded fixture's remaining
signature admissions; increasing both narrow query-holder counts by53
restores the original reflection/control-block denial phases without
weakening their markers or recovery checks.

Clean154b4269fc2d passes all8165 public compiler controls in1829.77 seconds,
including all8144 required gates and72 sharing controls among8199
registrations. Actual `check-feme` passes4582 expanded cases/1502 physical
records in827.57 seconds, with15 skipped/10 unsupported, after same-shell
FeMe Vulkan preflight. Profile230 retains bridge24 and the in-progress
headless/product-feature-level boundary. This closes native resource-layout
construction scratch, not submission ownership, LLVM/ORC construction or
the other W2 prerequisites.

An independent valid stock R32_FLOAT11x7/three-layer/four-mip shared texture
exposes a separate refusal obstacle. Stock-to-stock import succeeds; owned
import instead returns0x887a0005 with removal0x887a0020. A session-only,
restored own-process sizing override provides valid private sizes without
changing the real open description; genuine open rejection still removes.
Separate exact open-callback overrides of E_NOTIMPL, DXGI_ERROR_UNSUPPORTED,
DXGI_DDI_ERR_UNSUPPORTED, E_NOINTERFACE, D3DDDIERR_NOTAVAILABLE and
DXGI_ERROR_NOT_CURRENTLY_AVAILABLE also remove. The E_OUTOFMEMORY control
alone among these tested values returns a null resource and healthy device.
Fabricating OOM for an unsupported layout is not a valid solution.
These are runtime-boundary diagnostics, not passing acceptance gates, an
exhaustive proof about every possible implementation, or an approved new
exception. Preserve the clean-refusal requirement pending a verified
additional foreign layout contract or an explicit policy/architecture
decision.

### W2 verified compact R32 shared layouts (profile229)

Implementation c4962856f2d6 closes the eight recorded cross-UMD failures
for R32_UINT mip chains, 1D/2D arrays and volumes. The independent physical
offset probes recorded with profiles227/228 establish compact mip-major
storage: packed four-byte rows, 16-byte-aligned array slices, packed volume
depth slices and 16-byte mip starts. Native implicit R32-family geometry now
uses those rules; the portable helper separates mip alignment from slice
padding while preserving all default Vulkan callers.

Canonical stock R32_UINT imports require exact base pitch and allocation
extent equal to the 64 KiB-rounded compact data size, plus existing
dimension/permission/state and original-mapping validation. FeMe complex
exports still reserve their separately charged 64 KiB version1 trailer.
Larger imports require valid explicit metadata and cannot fall back after a
malformed trailer. Older 512-byte-slice trailers, explicit required pitches,
other format families and planar layouts retain their behavior. Native tests
cover canonical and legacy imports, wrong canonical format/pitch, truncated
mappings, corrupt trailers and updated physical barrier extents.

Twenty portable geometry tests and four compiler/DDI fixtures pass; the
committed focused run takes 4.88 seconds. All 72 registered sharing controls
pass, including eight newly required process gates using the unchanged
payload/padding/guard oracle, exporter/list/allocator/handle release and
imported-resource replay. Clean committed source passes all 8,165 public
compiler controls in 2,098.81 seconds, including all 8,144 required gates
among 8,199 registrations. Actual `check-feme` passes 4,581 expanded cases
and 1,502 unique physical tests in 842.55 seconds; 15 skip and 10 unsupported
results are not counted as passes. Same-shell FeMe Vulkan preflight,
native provenance, six dispatches, full fence/sharing controls and bounded
admission also pass. Evidence: `build-rel\w2-v229-{public-regression,check-feme,
tested-unit,tested-focused,committed-native-*,before-final-audit}.log`.

This closes these eight interoperability failures, not all foreign-format/
plane contracts or unknown-layout refusal. Submission ownership, construction/
LLVM/ORC scratch, other execution infrastructure and remaining admitted-operation
matrices still prevent whole-W2 closure. No new acceptance exception is added.

### W2 prepared CPU dispatch heaps (profile228)

Prerequisite f33eaf229983 adds checked borrowed CPU preparation; implementation
1e3ac17a56c6 integrates it into the explicit bridge24 native prepared path.
Recording pre-admits exact physical buffer/image/sampler heaps and, for
unbounded declarations, the prepared range table. Capacities use reflected
reserved prefixes plus recorded unbounded extents, not descriptor counts as
physical heap sizes. A third lease survives actual storage deallocation.
Checked preparation validates all inputs and capacities before writes, resets
required prefixes and refreshes live data without replacement vectors.
Ordinary clients preserve owned-vector behavior and allocation order.

Thirty CPU tests cover mixed finite/unbounded heaps, short outputs without
partial writes, borrowed identity/refresh and independent owned copies.
Compiler controls separately deny owner, compiler arrays and CPU heaps one
byte short, require exact-cap recovery, and retain shared/distinct workspace
concurrency and final external pipeline retirement. Four focused fixtures pass
in 8.53 seconds; 34 native quota/fence/removal/BC controls pass in 19.72 seconds.
The bounded native fixture independently denies a real 120-byte CPU heap
request with 13 available, after owner and compiler arrays succeed. Public
Close returns E_OUTOFMEMORY without removal. All three workspace helpers
recover allocator/new-list recording and four changing scalar replays,
including held-source retirement.

At clean 1e3ac17a56c6, all 4,126 selected public controls pass in 1,279.33
seconds: 4,114 required and twelve extras. Full `check-feme` passes 4,578
expanded cases and 1,502 unique physical PASS records, 15 skipped and ten
unsupported in 793.60 seconds after same-shell FeMe Vulkan preflight.
This combined run includes profile227 below; it is not a separate full run at
that earlier commit. Inventory remains 8,136 required / 8,191 registered /
8,157 compiler names, bridge24 and a null product feature-level claim.
Submission ownership, LLVM/ORC bookkeeping/construction scratch, other
execution infrastructure and the independent W2 matrices remain open.

### W2 runtime-owned fence storage (profile227)

Implementation eb666104d2fb eliminates unused UMD fence placement copies and
their registry. Valid fence creation needs zero private bytes; runtime/KMD
values, pending waits, events and shared handles remain unchanged. Argument
validation and paired per-device liveness counters remain. This removes
unnecessary storage rather than excluding retained bytes or disguising a
failed fence allocation as admission.

Direct controls create multiple null-private fences in separate device states
with the ledger fully reserved, validate balanced destruction and unchanged
charges, and retain invalid-argument/owner controls. The public bounded fixture
executes CPU/GPU ANY/ALL completion on its existing queue at the metadata limit.
Four focused fixtures and 34 native controls pass at eb666104d2fb in 7.76 and
28.20 seconds. Profile228 supplies the combined broad/full regression above.
The current memory gate requires eleven quota diagnostics plus this full-cap
fence success, twenty-two public denial labels and three workspace recovery/
held-replay sets. The historical create/sizing OOM removals are not passes or
new acceptance exceptions.

### W2 recording-prepared compiler dispatch arrays (profile226)

Implementation 2549e9cd8616 extends recording admission across compiler bridge24.
Explicit create/destroy/prepared-dispatch APIs retain one compiler workspace
inside the shared native frontend owner. Checked owner/range storage and exact
binding-order, descriptor, access-context, guard, image-layout and sampler arrays
have separate leases. The workspace pins its pipeline; its lock covers live
input validation, reset and complete invocation. Compatible replays allocate no
replacement compiler arrays. Existing descriptor layouts and ordinary dispatch
clients retain their prior behavior, including unguarded eager BC decoding.
CPU PreparedDispatch vectors remain a separate allocation family.

Focused controls cover header/array one-byte-short rollback, exact allowance,
invalid shape/pipeline/group recovery, shared/distinct prepared workspaces,
legacy-client concurrency, fully reserved ledger execution and final external
pipeline-reference retirement. Four compiler/probe fixtures pass in 6.62 seconds.
The native callback reservation carrier now remains charged through its own
deallocation; exact-cap tests use observed ledger changes rather than assuming
callback charges equal requested payload bytes.

The bounded 4 MiB fixture independently denies real 512-byte compiler arrays
with 389 available, after header/range admission succeeds. Public Close returns
E_OUTOFMEMORY without removal. Failed-list/allocator/new-list recovery and four
changing scalar replays pass, including source-list/allocator/PSO retirement
while the final replay is held. The frontend workspace phase also remains
independent: 856 bytes requested with 733 available. The gate requires ten actual
quota diagnostics and twenty-one public denial labels. An initial strict-export
failure was fixed by adding exactly the three new exports to the existing
allowlist, not by weakening equality checks.

At clean 2549e9cd8616, all 4,126 selected public controls pass in 1,682.61 seconds:
4,114 required and twelve extras. Actual full `check-feme` passes 4,577 expanded
cases and 1,502 unique physical PASS records, 15 skipped and 10 unsupported in
819.59 seconds after verified FeMe Vulkan preflight. Thirty targeted native/BC
controls pass in 19.38 seconds. The 8,136 required / 8,191 registered /
8,157 compiler-name inventory and null product feature-level claim are unchanged.

Submission snapshots, CPU prepared vectors, LLVM/ORC bookkeeping and construction
scratch, other execution/worker infrastructure and fence metadata still need
resolution. Foreign layout/failure mapping and remaining admitted-operation
matrices independently prevent W2 closure. Separate protocol experiments suggest
eliminating unused fence metadata; that is not yet a production implementation.

### W2 recording-owned frontend dispatch workspace (profile225)

Implementation 129b57b1a3d1 pre-admits the native frontend dispatch workspace
after recorded binding identities are deduplicated. Checked owner/array extents
include slot maps, buffers/access spans, images/resources/fixed-capacity mip
layouts, samplers and per-class descriptor errors. Partial failure rolls back;
the lease survives actual array and owner deallocation. Zero-binding commands
need no workspace owner. The added owning reference is included in fixed-node
admission.

Original commands and recording/submission-domain copies share that intrusive
owner without another workspace allocation. A per-workspace lock spans live
resolution and the full direct/indirect loop; every iteration resets rows and
refreshes descriptors, errors, root constants and arguments. Volatile values
are not frozen at recording time. Compiler-side descriptor/context arrays and
CPU prepared vectors are separate remaining gaps.

The bounded 4 MiB public fixture denies a real 848-byte workspace request with
733 available. Public Close returns E_OUTOFMEMORY without removal. Failed-list
destruction, allocator reset and a fresh list recover; four exact scalar replays
pass, including execution held until after source list/allocator/PSO release.
The existing gate now requires nine actual quota diagnostics and twenty public
denial labels. An initial large shader instead exhausted captured bindings and
is not workspace proof. Fixed-node growth also shifted the old control-block
window; reducing its query alignment from 8,402 to 8,401 slots restores the
distinct control-block diagnostic instead of counting reflection twice.

Four compiler/probe fixtures pass in 8.63 seconds and the strengthened quota
gates pass in 4.36 seconds. At clean 4d4ee376a6e1 (scope wording correction only),
all 4,126 selected public controls pass in 1,312.11 seconds: 4,114 required
and twelve extra controls covering buffers, images, samplers, root promises,
indirect/bundle/query, residency and clears. Actual full `check-feme` passes
4,577 expanded cases and 1,502 unique physical PASS records, 15 skipped and
10 unsupported in 1,065.59 seconds. Bridge23, feature-level claim and the
8,136 required / 8,191 registered / 8,157 compiler-name inventory are unchanged.

Submission snapshots, compiler dispatch arrays/CPU prepared vectors, LLVM/ORC
bookkeeping and construction scratch, other execution/worker storage and fence
metadata remain. Foreign sharing/failure mapping and remaining admitted-operation
matrices still independently prevent W2 closure; this is not complete W2.

### W2 pipeline-owned groupshared admission (profile224)

Implementation 39465521c7f6 moves native groupshared workspace from dispatch
allocation to HRESULT-returning compute pipeline creation. Copied memory
callbacks opt into checked owner-plus-alignment-slack admission before either
allocation and before publishing the pipeline. Each PSO owns its workspace;
allocation-free retains share it through the final reference and actual
deallocation. A per-pipeline mutex protects zeroing and complete group invocation.
This intentionally bounds retained storage by serializing reuse within a PSO;
validation callbacks must not recursively dispatch the same pipeline.
Default compiler clients retain per-dispatch workspace.

Focused controls cover one-byte-short rollback, exact-cap creation, separate
PSO charges, final-reference retirement and three concurrent eight-replay streams
(two sharing a PSO) with the ledger fully reserved. Four compiler/probe fixtures
pass in 10.43 seconds. All 262 selected public grouped-buffer/CBV/atomic and
adjacent controls pass in 58.66 seconds: 258 required and four extra controls.
The strengthened quota and invalid-setting gates also pass independently.

The bounded native fixture denies a real 32 KiB groupshared workspace:
32,915 owner/alignment/payload bytes requested with 29,941 available. Public
PSO creation returns E_OUTOFMEMORY, null output and no removal, then recovers
after holders retire. All eight phase-specific diagnostics and 19 public
denial labels pass. A preserved initial calibration reached this new phase but
missed the old control-block phase after wrapper growth; reducing the final
compiler query alignment from 8,404 to 8,402 slots restores that distinct denial.
An earlier reflection failure is not counted as control-block evidence.
Actual full `check-feme` at clean 39465521c7f6 passes 4,577 expanded cases
and 1,502 unique physical PASS records, 15 skipped and 10 unsupported in
1,017.31 seconds.

Submission snapshots, dispatch descriptor/context arrays and other execution
workspace, compiler bookkeeping/construction scratch, worker infrastructure and
fence metadata still need admission. Independent foreign-layout/failure-mapping
and remaining operation matrices are unchanged; W2 remains incomplete.

### W2 bounded native BC execution storage (profile223)

Implementation 1dd854444482 removes image-sized decoded texel storage and
per-image block-cache allocations from native guarded BC execution. Checked
logical mip layouts remain in fixed per-image context arrays. Executed texels
validate their original compressed block and decode through 128-byte block
scratch and at most 16-byte runtime scratch; no new late quota request is added.
The opt-in read-guard extension preserves existing descriptor/ordinary-guard
layouts, decoder precision, swizzles and border defaults. Unguarded compiler
clients retain eager decode. Repeated reads may decode a block again; worker
policy is unchanged.

Two new focused runtime tests pass in 0.59 seconds, exercising all four
float/integer 2D/3D read helpers, validation-before-read ordering, inactive/OOB
suppression, explicit callback failure and opt-out direct storage. Four existing
compiler/probe fixtures pass in 6.68 seconds.
All 1,508 selected public controls pass in 635.77 seconds: every 1,350 required
BC-named case (including 1,008 sampler controls across all fourteen formats),
plus the existing 158 adjacent controls. Together these contain 1,504 required
gates and four extra controls, not a complete public-probe sweep.
Actual full `check-feme` at 1dd854444482 passes 4,577 expanded cases and
1,502 unique physical PASS records, 15 skipped and 10 unsupported in
1,058.80 seconds. Committed native provenance/commands and all seven existing
quota phases pass unchanged; no full-admission claim follows from eliminating
one execution allocation family.

Descriptor/context arrays and other execution/cache/worker storage still need
admission, alongside submission snapshots, compiler bookkeeping/construction
scratch and fences. The independent foreign-layout and remaining operation
matrices are unchanged; W2 remains incomplete.

### W2 variable recording-payload admission (profile222)

Implementation 4e7a9cc8d6dd pre-admits exact root range/static-sampler snapshots
and recorded binding/runtime-extent/static-sampler capacities. Checked array
hooks run before allocation, retain old/new overlap and roll back failed
staging without replacing the old snapshot. Owner leases outlive their arrays.
Original and bundle-recording UAV-clear nodes additionally reserve their clear
object and complete rectangle array before allocation. Submission snapshots
remain explicitly unaccounted; no late void-submission failure is introduced.

The bounded 4 MiB native fixture holds an independently healthy list while
timestamp nodes exhaust allowance. Binding a valid 128-range root on that list
creates no new command node and denies a real 2,560-byte snapshot with 1,321
bytes available. Public Close returns E_OUTOFMEMORY without removal. Failed-list
destruction permits allocator reset, a fresh list and successful root
bind/unbind/close before other holders retire. The required gate now demands
seven distinct diagnostics; all 18 explicit denial labels and recovery pass.
The two original recording phases independently deny 2,080-byte nodes at the
same remaining allowance. Rejected lists are never submitted.

Four focused fixtures, including preallocation-hook rollback and root snapshot
exact/short/overlap controls, pass in 5.84 seconds. All 158 selected public
compiler/root/query/indirect/bundle/seam/residency and focused UAV-clear controls
pass in 22.61 seconds: 154 required gates and four additional controls.
This is not a new complete public-probe sweep or independent native OOM proof
for every variable payload kind.
Actual full `check-feme` at 4e7a9cc8d6dd passes 4,575 expanded cases and
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
627.86 seconds.

Bridge23, registrations, product feature level and acceptance exceptions are
unchanged. Finish submission snapshots, compiler bookkeeping/construction
scratch, decoded images, execution/cache, remaining workers/fences and the
independent foreign-layout and admitted-operation gates. W2 remains incomplete.

### W2 original command-node admission (profile221)

Implementation 85fe634fbb0b centralizes pre-admission of complete fixed nodes
for original dispatch/indirect, buffer/atomic/texture/whole-resource copies,
immediate writes, queries, UAV clears, barriers and predication. Bundle-recording
copies select the same pre-admitted recording domain; submission snapshots
select a distinct domain and remain unaccounted. Every node lease remains
through retained pipeline/query release and variable owned-field destruction.
Recording allocation OOM uses the verified sticky list-local callback.

The bounded 4 MiB native fixture independently exhausts query and global-UAV-
barrier recording within 256 calls each. Both deny a real 2,056-byte node with
1,009 bytes available, return exact public Close E_OUTOFMEMORY without removal,
and permit allocator reset/new-list recording after failed-list destruction,
before other holders retire. Rejected lists are never submitted. Six required
diagnostics preserve queue-stack/JIT/reflection/control-block proof alongside
the two recording phases; all 17 explicit denial labels and recovery pass.

Four focused fixtures, including exact-cap/one-byte-short barrier controls,
pass in 8.50 seconds. All 138 selected public compiler/query/indirect/bundle/
seam/residency regressions pass in 27.06 seconds; 20 additional owned/reference
direct/compute raw/rect/structured/image UAV-clear controls pass in 7.40 seconds.
The combined 158 unique public cases contain 154 required gates and four
additional controls. This is not a new complete public-probe sweep.
Actual full `check-feme` at 85fe634fbb0b passes 4,575 expanded cases and
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
769.34 seconds.

No product feature level, bridge23, registration or acceptance-exception change.
Finish variable root/binding/clear payloads, submission snapshots, remaining
compiler/scratch/image/cache/worker/fence accounting and the independent
foreign-layout and admitted-operation gates. W2 remains in progress.

### W2 query recording admission and clean list-local OOM (profile220)

Implementation 89cb846a24be pre-admits original BeginQuery/EndQuery/
ResolveQueryData nodes before allocation and retains their leases through node
retirement. Lists preserve their actual runtime handle and sticky recording
error. `pfnSetCommandListErrorCb` is distinct from the device error callback used
by the earlier failed experiment; the latter does not establish this boundary.
Failed lists stop recording and cannot execute or be used as bundles.

The bounded 4 MiB native fixture denies a real 2,056-byte query node with
1,017 bytes available after at most 256 timestamp attempts. Public `Close`
returns exact `E_OUTOFMEMORY` with `GetDeviceRemovedReason() == S_OK`; the
rejected list is never submitted. Destruction allows allocator reset and a
fresh list's timestamp recording/close before retiring the other holders.
Focused controls cover one-byte-short rollback, exact-cap retention, a single
sticky list callback without a device callback and unmatched interval-begin
cleanup after end admission fails. Four focused fixtures pass in 5.81 seconds.
All 138 selected public compiler/query/bundle/seam/residency gates pass in
60.80 seconds (134 required plus four additional).
Actual `check-feme` at 89cb846a24be passes 4,575 expanded cases and
1,501 unique physical PASS records, with 15 skipped and 10 unsupported in
795.40 seconds.

The required admission checker now demands five separate diagnostics: queue
stack, mapped JIT, reflection, control block and query recording. Existing
compiler phases retain real quota failures after bounded alignment rebalancing;
all 16 explicit public denials and recovery controls pass. No injection,
private-layout guess, global pressure or acceptance exception is introduced.
This accounts for original query nodes only. Finish other original nodes,
bundle/submission copies and variable bindings, along with the remaining
compiler/scratch/image/cache/worker/fence and operation-matrix gates. W2 remains
in progress.

### W2 queue worker stack admission (profile219)

Implementation 088714597bf1 pre-admits each queue worker's full reserved stack
extent together with fixed queue metadata, before context/fence/event/worker
creation. Checked native executable PE reads preserve reserve/initial-commit
defaults and Windows rounding, rather than assuming a 1 MiB stack or changing
concurrency. The combined lease remains through worker exit/join and normal
backend teardown. Later stack growth needs no late quota admission.

The callback fixture independently measures a temporary default worker allocation,
covering this LLVM executable's nonstandard 10,000,000-byte reserve setting
rounded to 10,027,008 bytes. It requires full-stack minimum charging,
guarded one-byte-short and exact-cap outcomes, backend-failure rollback and final
release. Fixture correction b38044dd33ed accounts for the main thread's distinct
minimum. All four focused fixtures pass in 6.84 seconds; all 136 selected
public regressions pass in 34.21 seconds (132 required plus four additional).
Both additional owned/reference budgeted-residency gates pass in 0.69 seconds.
Actual `check-feme` at b38044dd33ed passes 4,575 expanded cases with
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
825.71 seconds. This is not a new complete public-probe sweep.

The native 4 MiB fixture now retains an idle queue across saturation.
After descriptor-window retirement it denies a real 1,048,752-byte queue/stack
request with 25,133 bytes free: fixed metadata alone would fit. The public call
returns E_OUTOFMEMORY/null/no removal. Retiring the held queue permits queue
and compiler recovery without releasing the upload holder. All fifteen explicit
public quota-denial labels are clean. The required gate checks the stack marker
beside mapped-JIT/reflection/control-block markers; all three compiler phases
still pass. The first query alignment became too loose after accounting for
stacks and is preserved as failed calibration, not acceptance.

Other LLVM/ORC bookkeeping, compiler construction scratch, dynamic
recording/submission, decoded images, execution/cache, other worker infrastructure
and fence admission remain. Foreign layout/refusal and the remaining operation
matrices still prevent W2 closure. See
[the implementation log](WARPImplementationLog.md#profile-v219-queue-worker-stack-admission).

### W2 allocation-time JIT mapped-storage admission (profile218)

LLVM prerequisite 5ffe80c0f906 makes RuntimeDyld code/data/common-symbol
allocation failures and null ORC manager factories recoverable rather than
fatal. Four architecture-independent ELF regressions pass without executing
foreign code; four existing x86-only tests skip on ARM64. FeMe implementation
ef974da8c52d preserves the existing COFF RuntimeDyld linker and flags through
an optional manager factory. It precharges fixed manager/mapper storage and
actual Windows allocation-granularity-rounded mapped code/data extents plus
tracking nodes. Leases remain until OS release; failed cleanup is diagnosed
and retains its allowance. Other CPU clients retain default linker selection.

The callback fixtures deny every new manager/mapping and final retained lease
one byte short, require complete rollback, succeed at the exact cap and verify
shader-first/shared-pipeline retention. All four compiler/output-checker
fixtures pass in 6.37 seconds; both selected CPU controls pass. All 136
selected public regressions pass in 44.10 seconds, including all 132 selected
required gates and four additional controls.
Actual `check-feme` at ef974da8c52d passes 4,575 expanded cases with
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
836.48 seconds. This is not a new complete public-probe sweep.

The bounded 4 MiB native fixture denies an actual 131,152-byte mapped-block
request with 3,493 bytes free. Retiring a separate code window reaches
708-byte reflection and 40-byte control-block denials with 625/13 bytes free.
All three public PSO calls return E_OUTOFMEMORY/null/no removal, followed by
successful compiler/list/signature/queue recovery. All fourteen explicit
public quota denials are clean. The required gate demands all three diagnostics;
bounded public holder calibration neither reads private ledger state nor
induces system pressure. Failed earlier calibrations remain separate evidence.

Other LLVM/ORC bookkeeping, compilation construction scratch, dynamic
recording/submission, decoded images, execution/cache, worker stacks and fence
admission remain unaccounted. Foreign layout/refusal and the remaining operation
matrices still prevent W2 closure; this is not full compiler peak-memory
bounding. See
[the implementation log](WARPImplementationLog.md#profile-v218-allocation-time-jit-mapped-storage-admission).

### W2 retained CPU shared-pointer control-block admission (profile217)

Implementation 8bf32d44e4d4 records the actual standard allocator's rebound
control-block extent rather than estimating a vendor-specific size. An
independently precharged intrusive accounting node is retained by allocator
copies, keeping node/control-block leases through actual deallocation without
a shared-pointer ownership cycle. Bridge23 and allocation-free compute retains
remain unchanged. Construction before the final lease remains compilation
scratch, not a proven peak-memory bound.

All four compiler/output-checker fixtures pass in 6.75 seconds, covering
one-byte-short reflection and control-block failures, complete rollback,
exact-total-cap success and existing shared-owner lifetime controls.
All 136 selected public regressions pass in 41.76 seconds, including all
132 selected required gates plus four existing additional controls.
Actual `check-feme` at 8bf32d44e4d4 passes 4,574 expanded cases with
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
599.55 seconds. This is not a new complete public-probe sweep.

The bounded 4 MiB native fixture denies a real 708-byte reflection request
with 617 bytes free, then a 40-byte control-block request with five bytes free.
Both public PSO calls return E_OUTOFMEMORY/null/no removal; metadata retirement
permits successful compilation. The required gate demands both phase markers.
All thirteen public quota denials are clean. The initial calibration rejected
reflection twice and is preserved as failed calibration, not acceptance.

LLVM/JIT/code, compilation construction scratch, dynamic recording/submission,
decoded images, execution/cache, worker stacks and fence admission still need
accounting. Foreign layout/refusal and the remaining operation matrices also
prevent W2 closure. See
[the implementation log](WARPImplementationLog.md#profile-v217-retained-cpu-shared-pointer-control-block-admission).

### W2 retained CPU stage and reflection admission (profile216)

Implementation d7f29c97e33f precharges fixed CPU compiled-stage storage through
the existing bridge23 UMD-ledger callbacks. After compilation it reserves a
separate retained-capacity lease for the entry name, static indices, bound
ranges, signature bytes and any reference-invocation mutex. The final derived
owner destroys the stage/reflection before returning these allowances.
Compute retains remain allocation-free.

All four compiler/output-checker fixtures pass in 4.33 seconds. Their quota
control reaches reflection admission with one byte too little and checks null
output, complete rollback of earlier reservations and unchanged existing shader
storage. Shared two-pipeline, shader-first and final-reference lifetime controls
remain. All 136 selected public regressions pass in 60.82 seconds, including
all 132 selected required gates plus four existing additional controls.

The 4 MiB native fixture now uses a finite six-range shader and bounded
descriptor/query holders to reach a real 708-byte post-compilation reflection
request with 697 bytes available. Public PSO creation returns E_OUTOFMEMORY,
null output and no removal, followed by recovery after metadata retirement.
Its required gate also checks the reflection-phase diagnostic, rather than
accepting any compiler or later wrapper OOM as equivalent evidence.

CPU shared-pointer control blocks, LLVM/JIT/code, frontend/requirement/reflection
construction scratch, dynamic recording/submission, decoded images,
execution/cache, worker stacks and fence admission remain unaccounted.
These retained leases do not bound compilation peak memory. Foreign
layout/refusal and the remaining operation matrices still prevent W2 closure.
See [the implementation log](WARPImplementationLog.md#profile-v216-retained-cpu-stage-and-reflection-admission).

### W2 shared compiler metadata admission (profile215)

Implementation c54aabd99659 adds bridge23 retained-storage callbacks sharing
the process-wide UMD ledger. Shader-private objects, compiler shader/compute/
vertex wrappers and captured binding metadata are charged before publication.
Conservative vector/function-name capacities include inline/SSO allowances.
Shared owners retain the metadata charge after public shader destruction;
compute retains are allocation-free, avoiding new late quota failures during
recording, dispatch capture or submission copying.

The DXBC compute/vertex and DXIL callback fixtures pass together in 6.30 seconds,
including exact cap, one-byte-short rollback, two-pipeline sharing, shader-first
retirement and final-reference recovery. Fixture correction c0440fe5d45b selects
the matching DXBC/DXIL compiler; production implementation remains c54aabd99659.
At a full ledger, compute retention succeeds without a new charge while new
pipeline creation rejects. All 136 selected public regressions pass in 39.98
seconds, including all 132 selected required gates.

The bounded 4 MiB fixture now denies an actual 800-byte compiler lease after
shader-private admission. Public compute PSO creation returns E_OUTOFMEMORY,
null output and no removal; retirement permits compilation with the upload
holder unchanged. The application supplies DXBC and the runtime passes DXIL
to the DDI. All twelve public quota denials remain clean. Signature/queue
recovery, not a requirement to fill every residual gap, proves successful
admission as the growing baseline changes.

CPU-backend stages/control blocks/reflection, JIT, frontend/requirement scratch,
execution/cache storage and dynamic recording/submission remain unaccounted.
These leases do not bound compilation peak memory or complete W2. Worker-stack
and fence admission, foreign layouts/refusal and the remaining operation
matrices are still open. Full-suite and provenance evidence is recorded in
[the implementation log](WARPImplementationLog.md#profile-v215-shared-compiler-metadata-admission).

### W2 fixed queue and command-signature admission (profile214)

Implementation c686afc3fbbd charges queue and indirect-command-signature private
storage before publication. Queue admission precedes backend context, monitored
fences and worker creation; backend failure rolls the charge back. Callback
controls cover exact-cap admission, another-object denial, guarded private
output and full ledger recovery.

The required 4 MiB native admission fixture admits 17 closed lists, two signatures
and two idle queues before their respective clean E_OUTOFMEMORY denials. Every
rejected output is null and the device remains healthy; all three classes recover
after retirement with the upload holder unchanged. Attempts are bounded to
32 lists, 16 signatures and eight idle queues, with no submitted work or global
pressure. Both callback fixtures pass in 2.89 seconds; all 136 selected public
regressions pass in 42.96 seconds, including all 132 selected required gates.

Fence-private admission remains blocked on a verified clean boundary:
E_OUTOFMEMORY from creation returned public device removal, and an earlier
sizing/error-callback check also removed with driver-internal error. These
bounded experiments were removed; production fence behavior is unchanged.
Worker stacks, compiler/JIT, dynamic command/submission, decoded-image and
execution/cache storage still need accounting. No additional removal exception
is accepted and W2 is not closed. Exact full-suite and provenance evidence is
recorded in [the implementation log](WARPImplementationLog.md#profile-v214-fixed-queue-and-command-signature-admission).

A distinct bounded shader diagnostic establishes clean E_OUTOFMEMORY/null/no
removal from public DXBC compute PSO creation when its void shader callback
reports OOM after healthy device/root creation. Unlike the fence/recording
results, this provides a measured compilation-entry failure boundary. The
injection was removed and production commands pass again; compiler/JIT
accounting and other shader/stage failure paths remain unverified.

### W2 fixed pipeline and command metadata admission (profile213)

Implementation 0e935197fec3 charges pipeline private objects, command pools,
recorders and command-list private objects before publication at their
HRESULT-returning creation callbacks. Allocator epochs have independent
reservations and remain charged until their final pool/recorder/list reference
retires. Pipeline duplicate-handle validation precedes admission.

Shared callback controls cover exact-cap creation, another-object denial,
guarded private output and ledger rollback. Pool controls separately cover
epoch reservation failure; a closed-list lifecycle proves epoch retention
after pool and recorder destruction. The 4 MiB public admission fixture now
adds clean closed-list E_OUTOFMEMORY, null output, no removal and recovery after
retirement, using at most 32 small creations with a bounded upload holder.
All nine existing/new public denials remain clean.

Both compute/vertex callback fixtures pass in 2.50 seconds. All 136 selected
public regressions pass in 19.50 seconds, including every 132 selected required
gates and four existing additional controls. Required gates/registrations
remain 8,136/8,191, with 8,157 compiler-prefix names. Exact full-suite and native
provenance evidence is in
[the implementation log](WARPImplementationLog.md#profile-v213-fixed-pipeline-and-command-metadata-admission).

This accounts for fixed private metadata, not compiled shader/pipeline/JIT
payload, dynamic root snapshots, recorded commands, submissions, decoded
images or execution/cache storage. Queue/fence/command-signature private
metadata also remains to be charged. Shader compilation currently precedes
pipeline acquisition in a void shader callback; its clean public failure
boundary needs separate verification, not inference from recording failures.
These requirements and foreign-sharing/remaining-operation gates still
prevent W2 closure. No shared-host pressure test or new refusal exception.

### W2 native cube edges and corners (profile212)

Implementation c869a3787bf0 adds 32 required owned/reference original-DXIL
RGBA32 FLOAT cube/cube-array controls: typed/typeless resources, static/dynamic
samplers and ordinary/held execution. All twelve edges use a nonzero third
coordinate to expose adjacent-face orientation; all eight corners require
three-face averaging. Point controls select an unambiguous major face instead
of relying on face-tie selection. Each thread samples one direction once.

The independent scalar oracle uses literal mip1 face/texel coordinates, not
the production cube projection/remapping helpers. Offset cube-array views
cover both visible cubes. Ordinary controls replay and replace resource0 with
a typed null; ordered controls retain held-list/allocator/CPU-heap teardown.
Output guards and dimensions remain exact. Linear corner averaging permits
two FP32 result ULPs above the existing 1e-6 numeric floor.

All 776 selected required new/existing cube controls pass in 152.38 seconds;
all 32 new gates exactly match their required registrations. The expanded
sampler translation fixture also passes. Profile212 has 8,136 unique required
gates, 8,191 registrations and 8,157 compiler-prefix names. See
[the implementation log](WARPImplementationLog.md#profile-v212-native-cube-edges-and-corners)
for full-suite and provenance evidence: actual `check-feme` at c869a3787bf0
passes 4,573 expanded cases in 615.26 seconds, and all 32 new native gates
pass again with the rebuilt compiler.

This closes the bounded native RGBA32 FLOAT point/linear edge/corner slice,
not seam/filter/address acceptance for every admitted format. No production
sampler algorithm or resource admission changes. Foreign sharing, complete
conservative residency accounting and the remaining W2 matrices still block
W2 closure; no shared-host pressure testing is performed.

### W2 retained root-signature admission (profile211)

Implementation ac76bc11de96 extends the selected memory cap to root-signature
private storage, range/static-sampler arrays and serialized copies. Temporary
serialization input arrays have short-lived reservations; the shared
static-sampler registry is charged once until its last retaining root retires.
Creation failures do not publish partial roots or leak pending charges.

The strengthened 4 MiB native control adds clean root/static-registry denial,
recovery, shared-registry reuse and last-root retirement. Callback controls
verify exact-cap creation and private/serialized-copy failure rollback.
All 16 required selected public root/static-sampler gates pass in 22.92 seconds.
Actual `check-feme` at ac76bc11de96 passes 4,573 expanded cases in 605.61 seconds.
The standalone noncompiler table contract also passes, with its pre-existing
fallback unused-parameter warning allowance isolated to that diagnostic build.

Two bounded diagnostic experiments did not establish new clean failure paths:
returning `DXGI_ERROR_UNSUPPORTED` from foreign import still produced public
device removal, and injecting recording out-of-memory through the device error
callback removed the device despite successful `Close`. Those edits were removed
and production rebuilt. Profile220 separately verifies clean query-recording OOM
using the genuine list-local callback.
Do not treat HRESULT substitution or late recording/submission budget checks
as admission fixes. See [the implementation log](WARPImplementationLog.md#profile-v211-retained-root-signature-admission)
for exact evidence. The remaining W2 gates and sole existing static-sampler
mismatch exception are unchanged.

### W2 bounded backing and metadata admission (profile210)

Implementation 2c3c0fff4210 begins the selected conservative residency
contract. The UMD initializes one stable process-wide memory cap, with
`FEME_WARP_MEMORY_BUDGET_BYTES` selecting a positive decimal override or
`auto`/unset selecting `physical RAM / 2` (originally `min(1 GiB, physical RAM / 16)`; raised to match stock WARP's advertised shared segment during HLK reconciliation). Atomic reservations
cover KMD backing/private layout storage, resource/transition metadata,
descriptor slots and retained query slots. Aliases do not duplicate backing
charges; eviction and failed deallocation do not return backing allowance.

The new bounded native gates verify six exact public out-of-memory denials,
null outputs and no removal across committed allocation, shared-buffer import,
descriptor/query storage and recorded-query retention, with successful
retirement/recovery. Invalid configuration refuses device initialization.
Callback fixtures cover separate devices, concurrent/exact-cap admission,
parsing/overflow and allocation/lock/cleanup rollback.

At clean bc6d4f6c7bf9, actual `check-feme` passes 4,573 expanded cases in
912.91 seconds; all 361 selected public memory-path regressions pass in
361.93 seconds, including all 354 selected required gates. This is not a new
complete public sweep. Profile210 has 8,104 unique required gates, 8,159
registrations and 8,125 compiler-prefix names. Evidence and remaining scope
are recorded in [the implementation log](WARPImplementationLog.md#profile-v210-bounded-backing-and-metadata-admission).

Decoded-image, compiler/execution/cache and remaining retained command/pipeline
allowances still need implementation before the full admission contract can
close. Budget checks must not simply be added inside asynchronous execution
and turn otherwise admitted work into budget-triggered device removal.
Foreign-sharing interoperability/refusal and the other admitted-operation
matrices remain independent W2 requirements. No host pressure testing or new
clean-refusal exception is claimed; W2 remains incomplete.

### W2 public indirect-signature refusal (profile209)

Implementation b1b1764acb00 strengthens 40 existing owned/reference
indirect constant and raw/structured CBV/SRV/UAV root controls. Before
valid execution, each requires undersized strides, missing root signatures
and descending root argument order to return exactly E_INVALIDARG, a null
signature and S_OK device-removal status. Existing independent scalar
outputs, guards, root resets, count/zero-work cases, replay and held
lifetimes then pass. Stock WARP also rejects descending root order;
the existing production ordering validation is intentionally unchanged.

All 48 registered public indirect controls pass in5.85 seconds, including
these120 clean refusals. A valid-stride counterfactual fails all40 refusal
controls rather than accepting successful signature creation as rejection.
At clean b1b1764acb00, actual `check-feme` passes4,573 expanded cases in
656.99 seconds. Logs and exact PASS-name audits:
`build-rel\w2-v209-{public-indirect,valid-signature-mutant,check-feme,validation-audit}.log`.

Profile209 retains8,102 unique required gates,8,157 registrations and
8,123 compiler-prefix names. No production validation, admission or runtime
changes; no new full public sweep is claimed. Other indirect, state,
query/removal and binding/resource matrices, foreign sharing/refusal and
authorized isolated-host residency remain open. W2 is incomplete.

### W2 signed vertical anisotropic footprints (profile208)

Implementation 0a0bdfcd2b97 strengthens the existing 32 owned/reference
typed/typeless RGBA32_FLOAT 2D/array static/dynamic sampler controls.
Eight lanes preserve all four horizontal checks and add positive/negative
vertical SampleGrad footprints across both selected layers. Four-texel
vertical footprints average Y=1.5 in columns0/1 of mip0; their independent
two-sample affine oracle is `2*base+31`, versus `2*base+17` horizontally.
Both visible mips, strict nulls, dimensions, guards, replay and held
lifetimes remain checked; the existing precision bound is unchanged.

All 32 controls pass. Replacing only the vertical gradient with a
horizontal gradient makes all 32 fail numerically, exclusively in the
new vertical lanes (`build-rel\w2-v208-wrong-axis.log`). At clean
0a0bdfcd2b97, actual `check-feme` passes 4,573 expanded cases in
790.51 seconds; all 2,952 public sampler/comparison/cube controls pass
in 970.33 seconds. Their actual PASS names exactly match the registered
selection and the previous profile207 slice
(`build-rel\w2-v208-{check-feme,public-samplers,validation-audit}.log`).
This is not a new complete public compiler sweep.

Profile208 retains 8,102 unique required gates, 8,157 registrations and
8,123 compiler-prefix names. No production admission, runtime, sharing
or residency policy changes. Other admitted sampling matrices and the
closure-critical prerequisites below remain open; W2 is incomplete.

### W2 native weighted anisotropic sampling (profile207)

Implementation 209c17b59800, with null-validation scope correction
339347db7603, adds 32 original-DXIL owned/reference RGBA32_FLOAT
typed/typeless 2D and 2D-array controls. Static root samplers and copied
dynamic sampler arrays use clamp addressing and MaxAnisotropy4.
SampleGrad spans four horizontal texels; two visible mips distinguish
the selected fine mip from the coarser isotropic footprint. Independent
affine scalar values, selected array layers, non-uniform indexing, live
descriptor replacement, strict null results, dimensions, byte guards,
fresh replay and held recording lifetimes remain checked.

Non-null results allow an absolute error of `2*(1+10)/256`, derived
from two affine samples with horizontal/vertical texel slopes1/10 and
the [eight-bit subtexel precision requirement](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#TextureAddressingAndLODPrecision).
The measured stock result differs from the ideal affine value by
1/256; exact kernel parity is not claimed. Other sampler tolerances
are unchanged. All 32 counterfactual MaxAnisotropy1 controls fail
numerically (`build-rel\w2-v207-isotropic-oracle.log`), demonstrating
that these are not merely sampler-creation or center-sample checks.

At clean implementation 339347db7603, the actual `check-feme` target
passes 4,573 expanded cases (1,500 physical PASS records, 15 skipped,
10 unsupported) in 691.86 seconds with verified FeMe CPU Vulkan
identity (`build-rel\w2-v207-check-feme.log`). All 2,952 existing/new
public sampler/comparison/cube controls pass in 1,067.54 seconds with
two workers (`build-rel\w2-v207-public-samplers.log`), including all
32 new controls and all 2,920 previously selected sampling controls.
This is not a new complete 8,123-case public compiler sweep.

The configured profile has 8,102 unique required gates, 8,157 total
registrations and 8,123 public compiler-prefix names: exactly 32 new
required gates. Admission, sharing/refusal and residency policy are
unchanged; the profile remains internal-headless-w2-in-progress with
no product feature level (`build-rel\w2-v207-registration-audit.log`).

Separate MIN/MAX anisotropic diagnostics do not pass acceptance. All
four stock 2D/array static/dynamic routes disagree with the proposed
two-tap minimum oracle; both owned static routes pass that oracle,
while both owned descriptor-table routes remove the device with
0x887a0005 before dispatch binding preparation. Ordinary weighted
anisotropic descriptor controls pass both routes. Temporary command
tracing narrows the failure to after initial copies and before shader
dispatch; at that point it did not establish a root cause or clean public
refusal. The capability-contract investigation below supersedes this
interpretation of descriptor-table removal.
The diagnostic patch and per-route logs are retained under
`build-rel\w2-native-aniso-minmax-diagnostic.patch` and
`build-rel\w2-native-aniso-*-*.log`. No temporary production tracing,
MIN/MAX acceptance registration, guessed runtime fix or new exception
is included. Broader anisotropy and the closure prerequisites below
remain open; W2 is incomplete.

### W2 MIN/MAX diagnostic capability contract (2026-12-07)

The debug-layer follow-up identifies the first failure, before the UMD
receives a MIN/MAX sampler. Public `CheckFeatureSupport(D3D12_OPTIONS)`
reports TiledResourcesTier0 for FeMe and Tier3 for stock WARP. For both
2D and 2D-array descriptor-table controls, initial copies, all three
barrier mappings/transitions and the completion signal succeed.
Replacing the first sampler with MINIMUM_ANISOTROPIC immediately sets
`GetDeviceRemovedReason` to DXGI_ERROR_INVALID_CALL (0x887a0001).
The debug message states:

> MINIMUM or MAXIMUM filters not supported by the device. To see if the
> device supports this call CheckFeatureSupport with
> D3D12_FEATURE_D3D12_OPTIONS and check for TiledResourcesTier support
> of Tier 2+.

Only the two initial point-sampler calls enter FeMe's sampler DDI; neither
MIN/MAX call reaches it. The next Ready fence reads UINT64_MAX after the
invalid calls, explaining the later queue-level 0x887a0005. This is not
a failing transition, sampler preparation or shader execution.

This agrees with the existing
[tier-linked MIN/MAX capability contract](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#TiledResourcesCaps).
FeMe already advertises tiled resources as NOT_SUPPORTED in
`BootstrapStub.cpp`; the
[D3D12 tier definition](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_tiled_resources_tier)
also forbids reserved resources at this tier. Do not advertise Tier2
just to unlock filtering: that would promise unimplemented tiled-resource
operations. The public MIN/MAX descriptor workload violates the existing
queried capability contract, not a newly narrowed admission policy.
It is not a valid-operation clean-refusal failure or a new exception.
Previously observed static-root execution does not override this queried
capability or establish supported public MIN/MAX sampling.

W4 slice 4 implements tiled resources and reports tier 3, so the runtime now
admits MIN/MAX samplers; the `tiled-shader` probe matches stock's
reductions ([W4 tiled resources](#w4-tiled-resources)).

Both stock Tier3 controls create all samplers without removal, but still
fail the proposed scalar footprint oracle. Preserve that independent
numerical limitation; do not copy stock results into expected values.
Evidence: `build-rel\w2-minmax-debug.log`,
`build-rel\w2-minmax-capability-{2d,2d-array}-{owned,reference}.log`,
`build-rel\w2-minmax-capability-diagnostic.patch` and
`build-rel\w2-minmax-contract-audit.log`. The audit verifies the expected
invalid/failed diagnostics; it is not acceptance.

All temporary tracing, debug-layer setup and sampler changes are removed
byte-for-byte. No production code, capability, profile, registration or
acceptance gate changes. The previous full-suite evidence remains pinned
to profile207's validated implementation, not relabeled as a new run.
This resolves the false attribution of descriptor removal to the UMD;
it does not close foreign sharing/refusal, isolated-host residency or
the remaining admitted-operation matrices. W2 remains incomplete.

### W2 closure-critical prerequisites (2026-12-05)

The clean profile201 build at 3ad68575ad21 still reproduces all eight
cross-UMD failures: four outbound payload corruptions and four inbound
resource-import removals. The exact 18-process audit retains ten passing
same-UMD/single-subresource controls and the same first-byte coordinates
listed above (`build-rel\w2-closure-foreign-20261205.log` and
`build-rel\w2-closure-foreign-20261205-audit.log`). Named-handle lookup
itself succeeds in the inbound cases; opening the resource through
`OpenSharedHandle` returns 0x887a0005. This is not clean public refusal.
All 64 registered sharing controls pass; that passing subset excludes
these eight acceptance failures.

This review also captures a Windows lit worker access violation inside
recursive `rm`'s `SHFileOperationW` call. Separate outside-FeMe commit
89a9b93b2b37 removes that Shell call and fixes long-path/non-recursive
deletion behavior. The subsequent actual `check-feme` run passes 4,474
cases; the original crash log is preserved. This infrastructure fix
does not close resource interoperability or explain every historic
worker loss.

The newer [GUID texture-layout specification](https://microsoft.github.io/DirectX-Specs/d3d/D3D12GUIDTextureLayout.html)
does not supply a legacy WARP `UNKNOWN`-layout decoder. Its explicit-layout
creation/query APIs use ID3D12Device16 and DDI0118, beyond the current
0072 implementation. `GetRowMajorTextureLayoutInfo` requires a valid
GUID layout and one mip; non-GUID resources report a null layout GUID.
The initial public row-major GUID also requires a 2D texture with one mip
and one array slice, excluding all four failing shapes. This may provide
a separately negotiated future explicit-layout path, not a fix for these
existing legacy resources. No SDK/DDI upgrade or admission change is made.
[GetCopyableFootprints](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-getcopyablefootprints)
describes adapter-agnostic transfer storage, not this missing native layout.

The 2026-12-06 source/documentation review also does not establish a new
early-refusal contract. `WarpHeap.cpp` already validates imported metadata
in `describeOpenedResource`, returns empty private sizes on validation
failure, and forwards failures from `openHeapAndResource` without
publishing ownership. Microsoft's
[private-opened-size callback documentation](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_calcprivateopenedheapandresourcesizes_0043)
returns sizes, not an HRESULT or a documented clean-refusal signal. The
[open callback documentation](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_openheapandresource_0043)
defines the HRESULT signature but does not specify unsupported-import
failure mapping to the public runtime. These documents cannot justify
claiming that moving validation earlier, returning zero sizes, or changing
the HRESULT will prevent the observed device removal. No production change
or repeated error-substitution experiment is made.

| Prerequisite | Evidence needed before W2 closure |
|---|---|
| Foreign texture sharing | Profiles229/233 repair the R32_UINT/TYPELESS/FLOAT/SINT contracts, including the formerly refused11x7 three-layer four-mip FLOAT shape. Profiles234/235 complete all39 uncompressed color formats; profile236 adds all21 BC storage formats in2D mip chains/arrays. Profile237 adds both cross-UMD directions for NV12/P010/P016 scalar/array textures through measured compact storage and exact stock-height normalization. All63 locally supported storage formats have bounded canonical contracts;1248 sharing gates include830 process controls. Preserve the explicit FeMe trailer contract and older layouts. Profile230/231's twelve failed HRESULT substitutions remain historical evidence that changing open errors does not establish clean refusal; newer profiles implement measured storage contracts instead. OOM is not an honest unsupported-layout fallback. Unknown layouts are now decided: match stock WARP import behavior (see the [unknown foreign layouts](#w2-windows-x64-regression-repair-and-acceptance-audit-2026-12-13) closure row). The stock planar source-copy controls are not stock-to-stock import parity; that independent failure remains recorded. No new exception is approved. |
| Native resource-layout construction | Satisfied by profile230: fixed inline geometry replaces pre-admission vectors, its actual resource private size is charged once, and eight calibrated native sizing probes allocate no heap storage. Other compiler/LLVM/ORC construction remains separate. |
| Compiler construction admission | Resolved by routing decision A ([default service compiler routing](#w2-default-service-compiler-routing)): compiler construction runs in the persistent job-limited worker, whose job limit bounds it, and the parent charges transport and results. Historical evidence: profile242 directly observes allocations before the first compiler admission callback: warmed simple DXIL585 requests/152444 bytes, buffer DXIL940/203380, including when that first callback denies all allowance. The calibrated observer forwards four direct compiler CRT imports unchanged and restores them; cumulative requested bytes are not retained/peak/total memory. Implement a genuinely fallible lifetime-tracked compiler allocation boundary, including parser/MLIR/LLVM/ORC bookkeeping and retained JIT metadata, or explicitly design equivalent isolation/transport. Current mapped JIT leases do not cover these allocations. An early token charge, guessed multiplier, memory/thread-scaled cap or more sampler tests does not close this gate. This is a concrete current counterexample, not a universal impossibility claim or an approved exclusion. |
| Native submission ownership | Profile231 pre-admits immutable original-chain owners and compatible-queue cells at Close/queue creation. Execute retains them without cloning or new quota requests. Focused native denial/rollback/duplicate/reset controls and independent public owned/reference atomic trace controls cover this slice. Profile232 additionally requires actual public owner-Close/cell-creation quota denial, health/null-output checks, allocator/queue recovery and changed guarded replay on both compatible queues. Remaining execution/compiler infrastructure is not inferred. |
| Residency and priority | The 2026-12-07 decision selects the [conservative W2 admission contract](FeMeWARPDesign.md#w2-conservative-residency-admission-contract): one process-wide cap, automatic `physical RAM / 2` (the advertised shared segment), an explicit byte override, and preserved stock-runtime/KMD residency semantics. Profile228 pre-admits physical CPU dispatch heaps and optional runtime range tables, using checked borrowed preparation instead of native execution-time vectors. Profile227 eliminates unused UMD fence private storage while preserving runtime/KMD synchronization and paired liveness validation. Profile226 pre-admits compiler-side dispatch arrays through bridge24 with pipeline-pinned synchronized reuse. Profile225 pre-admits shared native frontend workspaces and preserves live descriptor refresh. Profile224 pre-admits pipeline-owned groupshared workspace; profile223 removes full native decoded BC images/block caches. Root/binding/extent/sampler/clear payload and timestamp/barrier recording admission retain clean public Close OOM and allocator/new-list recovery. Full queue-stack and prior backing/resource/descriptor/query/root/fixed-command/epoch/compiler-wrapper/binding/stage/reflection/control-block/JIT-mapping accounting and allocation-free retains remain. Profile231 removes native submission snapshots as described above. Finish LLVM/ORC bookkeeping, construction scratch and other execution/cache/worker infrastructure. The required gate demands eleven actual quota phases: queue stack, mapped JIT, reflection, control block, query recording, barrier recording, root snapshots, pipeline groupshared, frontend workspace, compiler arrays and CPU heaps, plus successful runtime-owned fence operations at the metadata limit. Other shader/stage/payload boundaries are not inferred. The earlier device-callback recording failure does not invalidate the verified list-local path; historical fence creation/sizing OOM removals are not clean admission evidence. No global pressure/priority-ordering claim or shared-host pressure tests. |
| Remaining admitted operations | Finish the W2(a), W2(b) and W2(d) binding/view/counter/state/query/indirect/removal matrices below. Their passing bounded slices do not establish complete admission coverage. |

Checkpoint243 subsequently fixes the separate late shared-control-block charge:
its exact storage and allocation header are admitted before malloc, failed
allocations recover locally, and weak references keep the lease through free.
The first-admission construction counterexample in the table is unchanged;
this is not full LLVM/ORC construction or retained-metadata accounting.

Checkpoint244 validates the kernel-limited compiler-process candidate;
checkpoint245 adds actual executable/unwind transport and parent execution for
an empty compute shader after worker retirement; checkpoint246 additionally
executes a parent-bound raw-UAV/groupshared shader; checkpoint247 adds actual
parent-resolved CRT calls without child lookup fallback. Full binding/reflection,
general external/import transport, production integration and complete startup/
transport/lifetime admission remain unimplemented; the table's compiler-
construction and unknown-layout prerequisites remain open.

Further passing profile controls cannot substitute for these prerequisites.
W2 is now complete (see the finite list below); the static-sampler option2 decision remains the only
authorized clean-refusal exception. The selected residency constraint changes
the W2 pressure acceptance path, not the clean-refusal guarantee or the product's
feature-level obligations.

| Step | Current boundary and remaining work |
|---|---|
| W2(a) | Raw SRV/UAV roots, multiple CBVs, inline constants and finite CBV/raw/structured/sampler tables execute. Public tier3 unbounded CBV/raw SRV/UAV/image SRV/sampler tables independently rebind large resource/sampler heaps. Root Signature 1.0/1.1 CBV/raw-SRV descriptor/data promises and 2033 count-sized static-sampler declarations execute. Disjoint conventional graphics-stage roots/static samplers coexist while compute prepares only ALL-visible bindings. Retained compute requirements validate ranges, spaces/classes, root resource eligibility and static sampler modes before pipeline acquisition; complete root validation, other resource/sampler promises and operation/format coverage remain. |
| W2(b) | Live-owner GPUVA/handle lookup, alias bounds, buffer view creation/copies, execution-time finite/non-uniform and public tier3 unbounded array preparation, all 26 mapped typed SRV/UAV formats including the complete additional-format buffer set, optional RG integers and RG16 FLOAT, typed SRV component mappings/live dimensions, Direct3D narrow-store saturation, structured UAV counters, bounded uint append/consume and null CBV/SRV/UAV views execute. Public raw/12-byte structured and R32_SINT/R32_UINT atomics now cover signed/unsigned old values, compare-exchange/store, OOB/null, late descriptors, heap rebinding, guards, replay and held lifetime on direct/compute queues in DXBC/DXIL. Ten-lane cross-group contention and uniform group buffer/groupshared publication also pass; broader ordering/barriers, other optional typed/image views, general append/consume payload coverage, remaining volatility/unbounded view kinds and full atomic acceptance remain. |
| W2(c) | Committed and placed buffers share real WARP allocations and pass alias/copy readback. Uncompressed placed footprints and linear texture storage reuse shared layouts; mipmapped 3D/2D-array copies pass selected-subresource indexing, pitched regions, guards and held lifetime. Finite SRV/UAV descriptions resolve live selected mip/layer/W-slice metadata; owned/reference 1D/2D scalar/array and 3D UAV stores/loads preserve every subresource, padding and upload storage with nulls/replay/held teardown. Singleton array shaders retain layer bounds. Volume UAV dimensions retain full mip depth while checked FirstW addressing stays inside physical storage; 3D SRVs retain zero origin. All 26 mapped typed formats execute typed/typeless native 1D/1D-array/2D/2D-array/3D UAV loads/stores with exact stored bytes and numeric/default/null oracles, including integer saturation, FP32/FP16 and UNORM clamping/rounding. SRV mappings and sampler/static point/linear/clamp/border controls also execute. Cube/cube-array FP32 and all fourteen BC1-BC7 formats cover all six face orientations with point/linear texel-center samples and logical cube dimensions. Profile212 adds all twelve edges and eight corners for native RGBA32 FLOAT typed/typeless cube/cube-array point/linear sampling with dynamic/static samplers and independent scalar/stock controls. All fourteen BC formats additionally execute typed/typeless scalar/array2D loads, mappings and original-format OOB defaults. Other seam/edge/filter combinations, optional formats and remaining dimensional/sampling/format/plane/MSAA coverage, footprints, reserved/shared resources and broader residency remain. |
| W2(d) | Kernel-ordered copies/direct and indirect dispatch, captured execution-time 64-bit predication, whole-buffer and checked finite buffer/row-major-texture ranged cache barriers and decreasing fences pass. Partial indirect inline-constant ranges validate signature/root identity, packed layouts and spans, prepare per-command execution-time values and reset only modified recording DWORDs; owned/reference count/zero-work, inherited values, direct reset, guards, replay and held lifetime pass. Mixed constant/root CBV/SRV/UAV signatures and structured-root strides also execute with checked live addresses and modified-root resets. Later writes preserve the predicate decision and every submitted list starts unpredicated. Naturally aligned atomic UINT/UINT64 buffer copies and dependent ranged cache barriers pass owned/reference direct/compute/copy controls with independent primary/payload snapshots, guards, replay and held lifetime. Native direct/compute/copy timestamp heaps, execution-time EndQuery/partial same-queue resolves, QPC frequency/calibration and retained query storage pass. Compatible timestamp handoffs, direct-list compute statistics and zero-raster occlusion queries also pass cross-queue controls. Query commands remain unpredicated; reference direct/compute resolves disable predication to avoid a stock WARP deviation. Copy timestamp support is admitted without unsupported public copy predication. Native direct/bundle/compute/copy WriteBufferImmediate modes, copied batches, inherited bundle predication, guards, replay and held lifetime pass. Complete transitions/promotion/decay/splits, general graphics bundles, remaining query/queue compatibility matrices, broader predication execution, other indirect signatures/draws and general removal wakeups remain. |

Profiles239-242 extend the W2(c) sampler boundary above: all fourteen typed BC
and all twelve admitted typed uncompressed filtering formats now have native
sampler fixtures, including cube/cube-array seams;242 separately checks all
eight basic filter combinations with explicit fractional mip LOD/bias/clamps
for RGBA32 FLOAT2D/2D-array. These bounded matrices do not close remaining
formats/dimensions/operations or the measured compiler-admission prerequisite.

Before striking through W2, close these remaining acceptance gates with
owned stock-runtime execution, independent reference/scalar controls where
applicable, and explicit rejection tests. Existing portable-plan, compiler-only
or DDI-only tests do not close a public gate. The finite list in "W2 finite
acceptance list (from stock WARP)" below bounds each row:

| Step | Remaining acceptance gate |
|---|---|
| W2(a) | The accepted 2026-12-02 option 2 decision excludes static-sampler filter-mode mismatches from the clean-refusal guarantee; retain their diagnostics without counting device removal as clean rejection or mismatched execution support. Correct execution of supported matching configurations remains required. Compute admission now checks SRV/UAV array register/range/space/class/visibility, CBV compatibility, typed buffer/texture root eligibility, and static or descriptor-table regular/comparison sampler bindings. Extend retained-shader checks beyond this passing matrix. Representative 1D/2D/3D, 1D/2D-array, cube and cube-array SRV tables now execute; finish remaining admitted format/filter/address and sampler-mode coverage. Finite image tables cover static descriptors and static/static-while-set read-only data with volatile, GPU-written UAV data; expand remaining view-kind and sampler combinations. |
| W2(b) | Complete descriptor/view and counter/atomic matrices for admitted buffer and image formats, including null/OOB/default values, alias bounds, update-after-recording, heap rebinding, replay and retention. Keep optional formats and unsupported operations rejected rather than advertising partial coverage. |
| W2(c) | Complete dimension, format, plane, MSAA, filter/address and footprint coverage for admitted resources. Committed and placed-array NV12, P010 and P016 pass plane copies, normalized/integer SRVs, independent plane/layer state histories, fresh replay and queue-held teardown; other admitted plane/state/lifetime combinations still need coverage. Sharing covers committed default-heap buffers, buffer-only default heaps, single-mip nonarray 1D/2D textures and FeMe-created mip chains, arrays, volumes and NV12/P010/P016 planes with versioned private layout storage. Profile229 adds both cross-UMD directions for R32_UINT mip chains, 1D/2D arrays and volumes to the five prior single-subresource shapes; all four owned/stock combinations pass guarded replay after exporter retirement. Owned planar imports pass in the same and separate processes; stock source-copy oracles do not establish stock planar import parity. Finish other format/plane cross-UMD acceptance; unknown foreign layouts need a verified contract or rejection without device removal. Reserved buffers and reserved RGBA8 textures reject cleanly. 4x MSAA RGBA8 textures without the render-target flag also reject cleanly; MSAA render targets are created in W3 slice 5. Implement and validate the selected conservative residency admission contract above; passing budgeted upload-buffer and bounded reservation controls alone do not establish its accounting, public denial or KMD protocol acceptance. Extend live-registry handle validation to remaining callbacks. Check placed/committed lifetimes, subresource padding, copies and independent stock-WARP results. |
| W2(d) | Validate complete legacy state history and split/alias/UAV transition pairing across lists and queues; finish compatible query/predication/indirect signatures, fence/event progress and timeout/removal wakeups beyond explicit device removal and the descriptor-fault paths. Cover queue handoffs, zero work, failure paths and replay without assuming reference behavior where the stock runtime deviates. |

Status: bounded by the finite list below, gates W2(a)-W2(d) are met. Every
row is now Covered or Deferred, including c12 (bounded residency admission),
and W2 is closed (2026-12-15).

### W2 finite acceptance list (from stock WARP)

The open-ended "complete matrix" wording in the table above is bounded by
the following list. It was derived from the stock WARP user-mode driver
source (`src\warp\warp10\UMDriver`, `HW\misc.cpp`, `ShaderBinary\FormatDesc.cpp`;
citations are file:line in that tree) under the accepted rule that FeMe
matches stock WARP behavior. W2 closes when every **Gap** row passes owned
stock-runtime execution with reference/scalar controls and the residency
row's bounded-admission quota gate passes. **Covered** rows cite existing gates;
**Deferred** rows move to the named milestone and FeMe keeps rejecting them
without device removal until then. Anything stock WARP neither implements
nor reports is out of W2 scope.

Scoping rules applied:

- Graphics stages, render/depth targets, MSAA, resolve, occlusion,
  pipeline/stream-output statistics and draw/mesh indirect arguments are W3/W4.
- Tiled/reserved resources, 64KB swizzle layouts, `CopyTiles` and
  `UpdateTileMappings` are W4 (done in W4 slice 4,
  [W4 tiled resources](#w4-tiled-resources)).
- Acceleration-structure SRVs, `LOCAL_ROOT_SIGNATURE` and ray dispatch are W5.
- Enhanced barriers, SM 6.1+ shader options (wave ops, 64-bit atomics,
  directly indexed heaps from SM 6.6, native 16-bit) and work graphs are W6.
  Stock WARP reports these, so W7 must still reconcile them.
- Video queues, video operations and video-decode statistics are outside
  W2. The video formats WARP exposes to shaders through SRVs/UAVs are in
  W2 (row b9).
- Stock WARP does not validate legacy resource states. `ResourceBarrier`
  only maps transitions/aliasing/UAV barriers to flush scopes
  (CommandList.cpp:680-780; Context.cpp:12111-12134). State-history
  validation is a debug-layer concern; W2 requires correct ordering and
  visibility, not state validation. FeMe therefore treats history
  mismatches as non-fatal by default. Strict rejection is opt-in, via
  `FEME_WARP_VALIDATE_RESOURCE_STATES=1` or the owned-fixture test hook.
  This keeps HLK DebugLayerScenarios such as
  CommonStatePromotionDescriptorTable, which deliberately misuse states
  and expect only GBV messages, from removing the device.
- For the same reason, `ClearUnorderedAccessViewFloat` on integer or raw
  views converts the values as stock WARP does (ResourceClear.cpp:624-660)
  instead of rejecting them. A table CBV whose resource was released
  before execute faults only when the shader accesses it.

| Id | Item (stock WARP evidence) | FeMe status |
|---|---|---|
| a1 | Root signature 1.0 and 1.1 creation, all parameter types (tables, 32-bit constants, root CBV/SRV/UAV), register spaces, compute `ALL` visibility (DeviceFunctions.cpp:6394-6413; misc.cpp:1360-1488) | Covered (W2(a) boundary row) |
| a2 | Root signature 1.2: static-sampler `NON_NORMALIZED_COORDINATES` flag and `OPAQUE_BLACK_UINT`/`OPAQUE_WHITE_UINT` border colors (misc.cpp:1162-1218) | **Covered by W4 row A12 (slice 7).** Originally deferred: Root signature 1.2 is reachable since the W4 DDI migration ([W4 DDI migration](#w4-ddi-migration)): `os-routed-warp-compiler-{owned,reference}-graphics-ddi-caps` serializes and creates a 1.2 root signature with a `STATIC_SAMPLER_DESC1` on both drivers. The `NON_NORMALIZED_COORDINATES` flag and the UINT border colors are still refused with E_NOTIMPL at creation, without device removal, until W4 row A12 implements them |
| a3 | Range flags `DESCRIPTORS_VOLATILE`, `DATA_VOLATILE`, `DATA_STATIC`, `DATA_STATIC_WHILE_SET_AT_EXECUTE`, `DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS` and root-descriptor data flags, 1.0 volatile defaults (misc.cpp:1224-1249, 1401-1480) | Covered: `os-routed-warp-compiler-{owned,reference}-range-flags` run 78 cases: 1.0 defaults, NONE, DESCRIPTORS_VOLATILE, each DATA_* flag, DESCRIPTORS_VOLATILE with DATA_VOLATILE or DATA_STATIC_WHILE_SET_AT_EXECUTE, and KEEPING_BUFFER_BOUNDS_CHECKS alone or with each DATA_* flag, against CBV, buffer SRV, texture SRV, buffer UAV and texture UAV tables; NONE/DESCRIPTORS_VOLATILE/1.0 sampler tables; and 1.0/NONE/each data flag on root CBV/SRV/UAV. Volatile descriptors and non-static data are written after Close and read at execution; DATA_STATIC data is written before recording; out-of-bounds buffer and texture reads return 0 and OOB UAV writes drop for every flag set, as stock WARP never specializes on the flags. 26 illegal sets (sampler DATA_* or bounds flags, DESCRIPTORS_VOLATILE with DATA_STATIC or bounds, two data flags) are rejected without device removal |
| a4 | Unbounded ranges pass `NumDescriptors` through unchanged (misc.cpp:1401-1417) | Covered (public tier3 unbounded tables) |
| a5 | Static samplers: filter, comparison, address U/V/W, LOD bias/min/max, max anisotropy, transparent/opaque border colors (misc.cpp:1158-1207) | Covered (`sampler_scope`, `native_comparison_sampler_scope`, `native_anisotropic_sampler_scope`, mirrored scopes, profile242); the option-2 filter-mode exception remains |
| a6 | Shader-visible CBV/SRV/UAV and sampler heaps; at most two bound (misc.cpp:1907-1948; CommandList.cpp:1285-1308) | Covered |
| a7 | Heap size limits: view and sampler heaps are each 128 MiB / 64-byte descriptors = 2,097,152, and the static-sampler sampler limit equals the sampler limit (Adapter.cpp:3433-3439; PixelJit.h:1567) | **Deferred: W7.** The heap-size caps are reachable through OPTIONS_0102 since the W4 DDI migration. FeMe reports the limits its descriptor-heap creation enforces: 4000 sampler, 4000 static-sampler and 1,000,000 view descriptors, the minimums the runtime requires at 0110 (the shader-visible sampler limit rose from 2048 to 4000). Stock reports 2,097,152 for each. `-graphics-ddi-caps` creates the largest reported sampler heap and checks one more is refused. Raising the limits to stock's is W7 |
| a8 | `CopyDescriptors`, `CopyDescriptorsSimple` (Device.cpp:10131-10234) | Covered |
| a9 | Compute root-signature, table, partial 32-bit constant, and root CBV/SRV/UAV setters (CommandList.cpp:1312-1639) | Covered |
| b1 | CBV creation and null CBV (DeviceDDITables12.cpp:1566-1570) | Covered |
| b2 | SRV: typed/raw/structured buffer; 1D, 1D array, 2D, 2D array, 3D, cube, cube array; `MostDetailedMip`, `MipLevels`, `ResourceMinLODClamp`, array range, `PlaneSlice`, component mapping; range validation (ResourceViews.cpp:517-746) | Covered for admitted formats; extends with b5/b6 |
| b3 | UAV: typed/raw/structured buffer with counter resource and `CounterOffsetInBytes` (Device.cpp:5824-5842); 1D, 1D array, 2D, 2D array, 3D textures with `FirstWSlice`/`WSize`/`PlaneSlice`; out-of-range buffer views rejected (ResourceViews.cpp:1905-2081) | Covered: `os-routed-warp-compiler-{owned,reference}-structured-append-consume` append and consume 12/24/36/48/64-byte structs of float/int/uint scalars and 2-4 component vectors, 0-3 records per lane, through `Append`/`Consume` and `IncrementCounter`/`DecrementCounter`, with the counter in a separate resource at offset 8192 or inside the payload resource at offset 4096; checks counter snapshots, exact record bits, LIFO consumption and every guard byte; the root UAV output base is 4-12 bytes past a stride multiple, and the same probes run root SRV/UAV structured copies at strides 12/20/36/64 with bases 4 or 8 bytes past a stride multiple, as stock WARP accepts any root view address (HW\misc.cpp:1789-1880) |
| b4 | Null SRV/UAV descriptors (Device.cpp:2460-2484) | Covered |
| b5 | Typed UAV formats: every table row with `TypedUnorderedAccessView` other than N/A (Device.cpp:4228-4234; FormatDesc.cpp table). Beyond FeMe's 26: R8/RG8/RGBA8/R16/RG16/RGBA16 SNORM, RG8/R16/RG16/RGBA16 UNORM, R10G10B10A2 UNORM/UINT, R11G11B10 FLOAT, A8 UNORM, B10G10R10A2 UNORM, B5G5R5X1/B4G4R4X4 UNORM, and the optional R9G9B9E5_SHAREDEXP, B5G6R5, B5G5R5A1, B8G8R8A8, B4G4R4A4, A4B4G4R4 UNORM | Covered except R9G9B9E5_SHAREDEXP (`format_support_scope`; `os-routed-warp-compiler-owned-format-support`, `os-routed-warp-compiler-reference-format-support`, `feme-warp-compiler-test --ddi`). Every listed format plus the 26 earlier ones executes typed buffer/texture UAV load and store with stock clamping and saturation, and stock WARP passes the same round trips. A4B4G4R4 UNORM, which the runtime did not query at DDI 0072, became reachable with the W4 DDI migration ([W4 DDI migration](#w4-ddi-migration)) and round-trips through typed buffer and texture UAVs on both drivers. **Deferred: W7**: FeMe reports and implements R9G9B9E5 buffer/typed-UAV, but even at DDI 0110 the D3D12 runtime drops those bits, so the format is not reachable through the public API |
| b6 | `CheckFormatSupport` reports sample, gather, buffer, typed-UAV read/write and display bits from the format table (Device.cpp:4169-4250) | Covered for sample, gather, buffer and typed-UAV bits (`format_support_scope`, `gather_scope`; same probes plus DDI expectations in WarpCompilerDDITests.cpp). The owned and reference probes query every format up to A4B4G4R4 and round-trip the 53 formats FeMe reports, including per-format GatherRed/Green/Blue/Alpha. BUFFER: UNKNOWN, RGB32, B8G8R8X8_UNORM and the typed-UAV set. UAV_READS/UAV_WRITES: the b5 set. SHADER_SAMPLE and SHADER_GATHER: float/normalized typed formats, RGB32_FLOAT, RGBA8/BGRA8 SRGB, B8G8R8X8 UNORM/SRGB (alpha reads as one), BC1-BC7, R8G8_B8G8/G8R8_G8B8 UNORM and the R24_UNORM_X8_TYPELESS/R32_FLOAT_X8X24_TYPELESS depth-plane views; like stock, integer formats (including the X24_TYPELESS_G8_UINT/X32_TYPELESS_G8X24_UINT stencil views) get no gather bit. Depth-plane and packed 4:2:2 SRVs execute in `os-routed-warp-compiler-owned-video-depth-formats` and its reference twin (`video_depth_view_scope`): depth and stencil plane views of D24S8/R24G8 and D32S8/R32G8X24 resources, D32 as R32_FLOAT and D16 as R16_UNORM, populated by per-plane footprint copies, plus R8G8_B8G8/G8R8_G8B8 load, sample and gather across mips through a runtime pixel-pair decoder. The public format query of every listed format matches stock (80 formats reported; the runtime adds the same derived bits). Stock reports no sample, buffer or typed-UAV bits for palette (P8, A8P8, AI44, IA44) or private formats, so none are needed. Display (W6) bits are tracked elsewhere. Render-target, blend, MSAA, depth-stencil and vertex-buffer bits are W3; the DEPTH_STENCIL bit is covered by W3 row D1 |
| b7 | 32-bit integer atomics (add, and/or/xor, min/max signed/unsigned, exchange, compare-exchange/store) on raw, structured and typed R32 resources and groupshared (JIT ShaderInstructions.cpp:4196-4317, 13664-13766) | Covered (`native_buffer_atomic_scope`, `buffer_atomic_contention_scope`, `native_image_atomic_scope`); 64-bit forms are W6 |
| b8 | Out-of-range source-mip loads return zero; view ranges validated (ResourceViews.cpp:590-695, 1979-2008; ShaderInstructions.cpp:2531) | Covered |
| b9 | Video formats with typed SRV/UAV rows: packed AYUV, Y410, Y416, YUY2, Y210, Y216 and planar P208, V208, V408 (FormatDesc.cpp table) | Covered (`video_depth_view_scope`, `unsupported_planar_format_scope`; `os-routed-warp-compiler-owned-video-depth-formats`, `os-routed-warp-compiler-reference-video-depth-formats`, `os-routed-warp-compiler-owned-format-support`, `feme-warp-compiler-test --ddi`). Like stock, the packed formats are viewed only through their RGBA aliases: AYUV/YUY2 as RGBA8 UNORM/UINT, Y410 as R10G10B10A2 UNORM/UINT and Y416/Y210/Y216 as RGBA16 UNORM/UINT, with YUY2/Y210/Y216 views at half width (one texel per pixel pair, single-mip resources). Alias SRVs and typed UAVs of all six, plus NV12/P010/P016 per-plane SRVs and typed UAVs, pass the same 34 load, sample, gather and UAV-store cases on owned and stock WARP. Stock samples Y210/Y216 alias views with pixel-width coordinates (reading past the row), so those cases check loads only. Stock cannot create P208, V208, V408 or NV11 resources and reports NOT_SUPPORTED for them; FeMe matches, and the existing unsupported-planar probes check that creation fails without device removal |
| c1 | Committed and placed buffers and 1D/2D/3D textures with mips/arrays; buffers require UNKNOWN format, one sample/mip/element (resource.cpp:1418-1469, 1688-1693) | Covered |
| c2 | Resource heap tier 2: buffers and textures share heaps (Adapter.cpp:3703-3738) | Covered: FeMe reports tier 2 and accepts the runtime's tier-2 heap attribution (`BUFFERS`, `NON_RT_DS_TEXTURES` and `RT_DS_TEXTURES` together); render-target and depth-stencil resources are still refused at resource validation. The owned and reference `mixed-placed-texture-copies` probes place a default buffer and two small textures in one `ALLOW_ALL_BUFFERS_AND_TEXTURES` heap and stage the texture upload through that buffer |
| c3 | Heap CPU page property (not available/write-combine/write-back) maps to WARP allocation flags (TilePool.cpp:259-270) | Covered (slice 7 CPU-visible imports) |
| c4 | Row-major buffers and linear textures; cross-adapter 64KB alignment (resource.cpp:833-895) | Covered (slice 8) |
| c5 | `CopyBufferRegion`, `CopyTextureRegion`, `CopyResource` including block alignment, typeless-family reinterpretation and depth/stencil planes (ResourceCopy.cpp:1381-1584, 2040-2045, 2566-2609) | Covered for admitted formats; extends with b5 |
| c6 | `WriteBufferImmediate` with default mode when none given (CommandList.cpp:909-934) | Covered |
| c7 | `DiscardResource` is a no-op (CommandList.cpp:365-380) | Covered: FeMe installs a no-op `pfnDiscardResource` (previously an unavailable DDI). The owned and reference `mixed-placed-texture-copies` probes discard a filled texture (whole and first-subresource region) and a staging buffer, then verify the preserved contents through readback |
| c8 | `ClearUnorderedAccessViewUint`/`Float` with optional rects (CommandList.cpp:805-864) | **Covered** (`image_uav_clear_scope`, `raw_uav_clear_scope`, `structured_uav_clear_scope`: rects and predication); extends with b5 |
| c9 | Sampler: point/linear min/mag/mip, anisotropic, comparison, min/max reduction, all address modes, border colors, LOD bias/clamp, Gather (point mip, mip 0) (SamplerJIT.cpp:488-871) | Covered (`gather_scope`, `sampler_scope`). Point/linear, anisotropic, comparison, all address modes, borders and LOD pass. Gather, GatherRed/Green/Blue/Alpha, GatherCmp and GatherCmpRed run on Texture2D, Texture2DArray, TextureCube and TextureCubeArray with float, uint and R32 sources. They cover wrap/clamp/mirror/border addressing, border colors, comparison, and immediate plus programmable offsets (low six bits, like stock), all from mip 0. Probes: `os-routed-warp-compiler-owned-gather` and `os-routed-warp-compiler-reference-gather` (31 cases), plus the format-support gather checks. Lit: warp-compiler-gather.hlsl, dxil-raise-gather.ll, dxil-resource-lowering-gather.ll. Min/max reduction is deferred to W4: the runtime admits MIN/MAX samplers only with tiled-resources tier 2 (`native_anisotropic_sampler_scope`) |
| c10 | Planar NV12/P010/P016 (ResourceClear.cpp:1122-1205; ResourceShape.cpp:1279) | Covered |
| c11 | Shared resources: stock-created exports open per the slice 7/8 contract | Covered |
| c12 | `MakeResident` returns the paging-fence value (Device.cpp:9258-9290); evict/priority | Covered: per the 2026-12-07 decision ([conservative W2 admission contract](FeMeWARPDesign.md#w2-conservative-residency-admission-contract)), W2 proves bounded admission plus correct stock-runtime/KMD residency protocol, not priority ordering under global pressure; no isolated-host or shared-host pressure tests. Checkpoint300 passed the eleven quota phases plus runtime-owned fence and residency operations at the metadata limit, and routing decision A moves compiler construction into the job-limited worker. The [CPU dispatch heap quota boundary](#w2-cpu-dispatch-heap-quota-boundary) repair makes `os-routed-warp-compiler-owned-memory-admission` (service and in-process packages) and `os-routed-warp-compiler-owned-service-dispatch-admission` reach a genuine clean CPU dispatch heap denial with recovery |
| c13 | MSAA resources, `ResolveSubresource(Region)` | Covered in W3 slice 5 ([W3 multisampling](#w3-multisampling)) |
| c14 | 64KB swizzle, reserved resources, `CopyTiles`, tile mappings | Covered (W4 slice 4, [W4 tiled resources](#w4-tiled-resources)) |
| d1 | Transition, aliasing and UAV barriers, plus split begin/end pairs, order and flush work; ranged barriers order everything (CommandList.cpp:680-780) | Covered (ordered copies/dispatch, ranged cache barriers) |
| d2 | Enhanced barriers (CommandList.cpp:2980-3033) | Deferred: W6 |
| d3 | DIRECT, COMPUTE, COPY and compute-only BUNDLE lists; Reset/Close (Device.cpp:7560-7606; CommandList.cpp:12-48) | Covered |
| d4 | Timestamp query heaps and resolves on direct/compute/copy (Query.cpp:928-1254) | Covered |
| d5 | Predication `EQUAL_ZERO`/`NOT_EQUAL_ZERO` on a 64-bit value (Context.cpp:8995-9022), applied to Dispatch, DispatchIndirect, ExecuteIndirect, copies, UAV clears, GPU descriptor copies and `ResolveQueryData` (Context.cpp:3011-3122, 5089-5826, 6530-6565, 6911-6943, 8930-8979, 9990) | Covered: dispatch, indirect, buffer copies and UAV clears (`predication_scope`, `image_uav_clear_scope`); `CopyResource`/`CopyTextureRegion` suppression and execution (`os-routed-warp-compiler-{owned,reference}-predicated-texture-copies`). Documented deviation: stock WARP predicates `ResolveQueryData`, but the public contract says query resolves are not predicated, so FeMe keeps them unpredicated (existing stock-deviation controls) |
| d6 | `ExecuteIndirect` with DISPATCH, CONSTANT and root CBV/SRV/UAV arguments plus count buffer (Device.cpp:10390-10428; CommandList.cpp:1916-1937) | Covered |
| d7 | Fence create/signal/wait on queues and CPU; shared and native fences (Device.cpp:7704-7925; CommandQueue.cpp:1587-1605) | Covered. CPU/queue waits, ANY/ALL and same-process sharing (`public_fence_event_scope`); cross-process `SHARED` and `SHARED_CROSS_ADAPTER` fences on owned, stock and mixed routes with exact monotonic values, queue and CPU signal/wait both ways, ANY/ALL, 100 ms wait timeouts, a guarded copy held behind an unreached value, and child removal driving the shared fence to UINT64_MAX while the parent stays live (`public_shared_fence_scope`, `*-shared-fence-process-*`); removal wakes CPU-only fence events, then fences stay UINT64_MAX, Signal/Wait return S_OK, new registrations complete at once and `CreateFence` returns `DXGI_ERROR_DEVICE_REMOVED`, matching stock (`public_explicit_removal_scope`) |
| d8 | Graphics queries/statistics and draw indirect arguments | Covered for queries and statistics by W3 rows E1, E2 and B9 ([W3 graphics queries and predication](#w3-graphics-queries-and-predication)); indirect draw arguments remain W3 row B7 |

**Remaining work:** none for W2. Every row, including c12, is Covered or
Deferred, and W2 is closed (2026-12-15). The DDI-gated items (a2, a7, and the
R9G9B9E5/A4B4G4R4 part of b5) move to the W6/W7 DDI migration.
The W4 DDI migration made them reachable: A4B4G4R4 is Covered, a2 moves to
W4 row A12, and a7 and R9G9B9E5 stay deferred to W7.

### W3 first triangle

Slice 1 builds conventional D3D12 graphics on the production service package
(routing A) over the shared `feme::graphics` core that the Vulkan frontend
already drives; it adds no new rasterizer.

- **Compiler.** The worker accepts DXIL pixel shaders as well as vertex
  shaders; DXBC VS/PS already decoded. Reflection carries the input and output
  signatures. The runtime binds input-layout elements to VS input registers
  and matches PS inputs to VS outputs by semantic. The shared executor links
  by register, so matched semantics must share a register row; other pairings
  are rejected with E_NOTIMPL.
- **Runtime ABI (bridge 25).** `FeMeWarpCreateGraphicsPipeline` takes the
  compiled VS and PS, a normalized raster description, the single
  render-target format, the strip-cut value and the resolved input elements.
  It builds a pipeline object charged to the compiler memory lease.
  `FeMeWarpRetainGraphicsPipeline` and `FeMeWarpDestroyGraphicsPipeline`
  reference-count it, so recorded draws keep it alive.
  `FeMeWarpDrawGraphics` builds a `feme::graphics::GraphicsPipeline` for the
  bound target and calls `executeDraws`.
- **D3D semantics in the runtime.**
  - The D3D viewport becomes a negative-height executor viewport.
  - The scissor is always enabled; an unset scissor is empty.
  - Like stock WARP, SV_VertexID excludes the start vertex and base vertex,
    and SV_InstanceID excludes the start instance. The runtime therefore
    offsets the bound vertex-buffer data instead of the fetch indices.
- **UMD.**
  - **Pipelines and layouts.** The UMD admits input layouts (element-layout
    objects) and graphics PSOs with one RTV, no DSV and sample count 1. The
    PSO must use default write-all, non-blending, non-logic-op output and
    solid fill.
  - **Render targets.** It creates 2D render-target resources and the
    RENDER_TARGET state, and 2D RTVs in RTV heaps.
  - **Recording.** Direct 3D lists record the IA, viewport, scissor and
    output-merger setters. `ClearRenderTargetView` and the two draw calls
    become owned commands; each draw retains its pipeline.
  - **Execution.** Recording and execution reuse the compute path's command
    allocation, which charges W2's bounded admission ledger. Execution
    resolves vertex, index and target storage under the queue's resource
    access checks and honors predication. Unsupported state fails cleanly
    with E_NOTIMPL rather than removing the device.
- **Bounds.** The executor's per-draw scratch (vertex outputs, tiles) is not
  yet precharged to the admission ledger. Graphics PSOs whose shaders bind
  resources, bundles with graphics state, and all other rows' features
  remain rejected.

### W3 graphics bindings and linkage

Slice 1b widens the first-triangle path to every non-patch topology and to
the VS/PS linkage the D3D12 runtime accepts. Tests:
`os-routed-warp-compiler-owned-graphics-topologies`,
`os-routed-warp-compiler-owned-graphics-linkage` and
`os-routed-warp-compiler-owned-graphics-bindings`, each with a `-reference-`
control that runs the same analytic oracles against stock WARP
(`--[reference-]graphics-pipeline MODE PREFIX`).

- **Topologies.** Draws accept point, line and triangle lists and strips and
  the four adjacency topologies. Without a GS, adjacency vertices are
  ignored, like stock. PATCH topologies and MSAA lines (stock draws these as
  1.4-pixel quads) are rejected with E_NOTIMPL.
- **Aliased lines.** The shared core gains
  `LineRasterizationMode::D3DAliased`, which the WARP runtime selects. Like
  stock, each endpoint belongs to the pixel whose center is at
  `ceil(v) - 0.5`. An endpoint inside that pixel's diamond is moved just
  behind (start) or just short of (end) the center along the major axis. A
  pixel is lit when the moved segment crosses its horizontal or vertical
  center span inside the diamond. This lights some end pixels that Vulkan's
  diamond-exit rule leaves out. Flat (nointerpolation) attributes on lines
  now keep the provoking vertex's value instead of being interpolated.
- **Strip cuts (A9).** The PSO's `IBStripCutValue` becomes the executor's
  cut index. As on stock, a 0xFFFF cut also cuts 32-bit 0xFFFF indices, a
  0xFFFFFFFF cut never matches a 16-bit index, and point lists drop the cut
  index. Line and triangle strips restart at a cut. Lists drop the partial
  primitive before a cut.
- **Vertex numbering (B6).** Negative `BaseVertexLocation` is supported.
  Indexed draws apply the base vertex as an executor vertex offset that
  SV_VertexID excludes, so SV_VertexID is the fetched index. Non-indexed
  draws still offset the vertex-buffer data, so SV_VertexID excludes the
  start vertex. SV_InstanceID excludes the start instance.
- **Linkage.** The D3D12 runtime rejects a PS whose inputs do not sit at the
  same registers and columns as the VS outputs of the same semantic.
  Accepted pairings that are covered: trailing VS outputs the PS omits, PS
  inputs that read only some components, packed elements read from upper
  columns, and PS inputs that are only system values (SV_Position,
  SV_IsFrontFace and SV_PrimitiveID). A PS input with no VS output is
  rejected by the runtime. DXIL `loadInput`/`storeOutput` columns are
  relative to the element, so the shared canonicalizer now adds the
  element's start column. Before this, any element starting past column 0
  failed stage validation.
- **Resource bindings (A1).** VS and PS read graphics root signatures:
  `SetGraphicsRootSignature`, root 32-bit constants, root CBV/SRV/UAV
  addresses and descriptor tables, plus static samplers. Each stage prepares
  only the parameters whose visibility is ALL or its own stage (VERTEX or
  PIXEL), and the same register may be bound separately per stage. Graphics
  PSO creation validates each shader's requirements against the root
  signature, so a missing or wrongly-visible binding, or a root signature
  that denies the stage's root access, fails with E_INVALIDARG, as on stock.
  Covered: a CBV-driven VS transform, pixel root constants, a VS root SRV,
  PS texture `Load`, `SampleLevel` through static and heap samplers,
  `Sample` with implicit quad derivatives (mip selection), and PS writes to a
  root UAV. Test: `os-routed-warp-compiler-owned-graphics-bindings` with a
  `-reference-` control. Cleanup part A
  ([W3 cleanup part A](#w3-cleanup-part-a)) adds unbounded descriptor
  ranges to graphics stages. Native heap-indexed layouts need SM 6.6
  dynamic resources and stay deferred to W6.
  Invalid descriptors in a graphics table bind null data instead of
  removing the device.

### W3 depth and stencil

Slice 2 adds depth-stencil targets to conventional draws. Tests:
`os-routed-warp-compiler-owned-graphics-depth`, `-graphics-stencil`,
`-graphics-depth-bias` and `-graphics-depth-output`, each with a
`-reference-` control that runs the same analytic oracles against stock WARP
(`--[reference-]graphics-pipeline MODE PREFIX`, shaders in
`GraphicsDepth.hlsl`). Every scene draws pixel-aligned rectangles, so each
color, depth and stencil value is predicted exactly; the owned and stock
results agree bit for bit.

- **Resources and views (D3).** The UMD now owns depth-stencil textures
  instead of rejecting them as import-only, accepts DEPTH_WRITE and
  DEPTH_READ only on resources with the depth-stencil flag (E_INVALIDARG
  otherwise), and adds a DSV heap, `CreateDepthStencilView` for 2D and 2D
  array views of any mip, and `ClearDepthStencilView`. A DSV whose every
  plane is read-only only reads the target, so the same resource can be
  sampled in DEPTH_READ and PIXEL_SHADER_RESOURCE. D24S8 and D32S8X24 keep
  depth and stencil interleaved, and clears or writes of one plane preserve
  the other.
- **Storage.** Like stock, UNORM depth stores
  `nearbyint(clamp(z, 0, 1) * (2^n - 1))` in single precision (ties to even),
  for rasterized and cleared depth alike. The shared executor now rounds D16
  half to even and gains a `DepthState::SinglePrecisionUnorm` switch, set
  by the WARP runtime, for the single-precision D24 product; Vulkan keeps
  the exact D24 product, which a minimal `depthBiasConstantFactor` needs to
  survive. D32 stores the float32 value.
- **State (A7, B4).** Depth and stencil state, `OMSetStencilRef` and
  separate front and back faces map onto the shared executor. A disabled
  depth test also disables depth writes. The stencil reference is masked to
  eight bits.
- **Bias, clip and clamp (A5, C1).** Stock scales `DepthBias` by `2^-16` for
  D16 and `2^-24` for D24 rather than the functional spec's `1/(2^n - 1)`,
  and by `2^(exponent(max z) - 23)` for D32; slope bias and
  `DepthBiasClamp` follow the spec. The executor gains a `DepthClipEnable`
  switch; with clipping off, primitives outside clip-space z draw at the
  clamped viewport limits. Final depth, including biased and shader depth,
  is clamped to the viewport `MinDepth`/`MaxDepth`.
- **Pixel depth output (C4).** SV_Depth, SV_DepthGreaterEqual and
  SV_DepthLessEqual replace the tested and written depth. DXIL gives such
  unpacked system values a start column of -1; signature import now places
  them at column 0, which stage validation used to reject. A pixel shader
  may also be omitted for depth-only draws with zero RTVs.
- **Early versus late depth.** Stock runs a pixel shader that writes a UAV
  for depth-failing pixels too, unless it declares `[earlydepthstencil]`.
  FeMe matches this: raised DXIL resource stores (`llvm.dx.resource.store.*`
  and counter updates) now mark the artifact as having memory side effects,
  which forces late depth testing, and DXIL shader flag bit 3
  (ForceEarlyDepthStencil) is raised to the early-fragment-tests attribute.
  The side-effect flag also appears in compute artifacts that store to UAVs
  (`warp-compiler-wide.hlsl` now expects `flags=16`).
- **Format support (D1).** The public DEPTH_STENCIL bit is derived by the
  runtime from the format, so the driver needs no new bit; the format-support
  probe now requires exact agreement for the four depth formats.

A deliberately broken stencil mapping (the pass operation read from the
depth-fail slot) fails the owned stencil test with wrong stencil values
while the reference test passes. The shim targets of
`build-rel\warp-w2-service` still fail to build on a pre-existing unused
`Texel` parameter warning (C4100) in WarpHeap.cpp outside compiler builds.

### W3 blending and render targets

Slice 3 adds the output merger: blending, logic ops, up to eight render
targets and every stock render-target format. Tests:
`os-routed-warp-compiler-owned-graphics-blend`, `-graphics-logic-op`,
`-graphics-mrt` and `-graphics-rt-formats`, each with a `-reference-`
control running the same exact oracles against stock WARP
(`--[reference-]graphics-pipeline MODE PREFIX`, shaders in
`GraphicsBlend.hlsl`), plus the extended `-graphics-format-support` pair.
Each case draws one pixel-aligned column, so every texel is predicted from
the bit pattern of the cleared destination and the shader output.

- **Blend state (A3, B4).** The PSO's eight render-target blend entries
  (resolved through `IndependentBlendEnable`) cross bridge v29 per target:
  enable, colour and alpha factors and operations, logic op and write mask.
  The blend matrix covers every D3D12_BLEND factor as source and
  destination, for colour and alpha separately, including SRC_ALPHA_SAT,
  BLEND_FACTOR/INV_BLEND_FACTOR set by `OMSetBlendFactor` between draws and
  the dual-source SRC1 factors fed by SV_Target1, and all five operations;
  77 cases on stock and, at the original DDI 0072, 69 on FeMe, which then
  lacked ALPHA_FACTOR (the probe reads `AlphaBlendFactorSupported`; since
  the W4 DDI migration FeMe runs all 77). Further
  cases cover partial write masks, independent blending across targets,
  sample masks 0, 1 and ~1 and alpha-to-coverage at alpha 0 and 1 on a
  single-sample target. The shared executor gains a
  `setDualSourceAtLocationOne` switch, since Direct3D's second source is
  SV_Target1 rather than Vulkan's location 0 index 1.
- **Range and conversion.** Per-format blending on 14 formats (UNORM,
  SNORM, sRGB, FP16, FP32, R10G10B10A2, R11G11B10, B5G6R5, B5G5R5A1,
  B4G4R4A4 and A8) checks addition, saturation, source and result clamps
  and linear-space sRGB blending. The executor now also clamps blend
  inputs and results for SNORM and R9G9B9E5 targets. Like stock, R11G11B10_FLOAT
  colour output truncates toward zero; the WARP runtime sets the
  executor's new `setTruncateSmallFloats` switch, and Vulkan keeps
  round-to-nearest-even.
- **Logic ops (A4, F1).** All 16 operations, with and without a write mask,
  on all 11 unsigned integer render-target formats, eight targets per draw.
  R10G10B10A2_UINT and R32G32B32_UINT now take logic ops in the executor.
  The adapter reports `OutputMergerLogicOp`, which the probe checks.
- **Rejections.** Like stock, PSO creation refuses blending on integer
  targets, logic ops on float or signed targets, blending combined with a
  logic op, and dual-source blending with two targets.
- **Render targets (B3).** `OMSetRenderTargets` binds up to eight RTVs of
  mixed formats, with null descriptors in any slot. RTVs select mips and
  array ranges of 2D arrays, W ranges of 3D textures, 1D and 1D-array
  subresources, and element ranges of render-target buffers; clears loop
  over every selected slice. Targets whose row pitch exceeds the packed row,
  such as narrow 16-bit textures, are staged through a tightly pitched copy
  around each draw.
- **Formats (D1, D4).** The driver reports RENDERTARGET for 53 non-video
  stock render-target formats, BLENDABLE for the float and normalized ones,
  and OUTPUT_MERGER_LOGIC_OP for the unsigned integer ones.
  `WarpCompilerDDITests` pins these bits and the format-support probe
  checks the public bits for every DXGI format up to A4B4G4R4.
  `-graphics-rt-formats` clears and draws every claimed format and reads it
  back: 53 rendered on stock, and 51 on FeMe because the runtime withheld
  public render-target support for R9G9B9E5 and A4B4G4R4 from the owned
  driver at DDI 0072. Since the W4 DDI migration FeMe renders 52; only
  R9G9B9E5 stays withheld. Render-target clears encode sRGB and truncate integer channels.

A deliberately broken blend-factor mapping (SRC_COLOR read as DEST_COLOR)
fails the owned blend test across the factor matrix and the per-format
cases, while the reference test passes.

### W3 rasterizer and interpolation

Slice 4 adds the rest of the rasterizer state, viewport arrays, the
interpolation modes and the pixel-shader system values. Tests:
`os-routed-warp-compiler-owned-graphics-raster-rules`, `-graphics-cull-fill`,
`-graphics-lines`, `-graphics-viewports`, `-graphics-interpolation`,
`-graphics-derivatives` and `-graphics-clip-distance`, each with a
`-reference-` control running the same analytic oracles against stock WARP
(shaders in `GraphicsRaster.hlsl`). Oracles snap vertices to the 1/256
subpixel grid and leave pixels within 1/64 pixel of an edge undecided.
Where WARP's conventions differ from Vulkan's, the WARP runtime sets the
executor's new `setDirect3DRasterization` switch.

- **Low-bit UNORM conversion.** Like stock, float-to-UNORM conversion on
  clears, shader output and UAV clears scales in single precision and rounds
  half to even, so a B5G5R5A1 alpha of 0.5 stores 0 (`setSinglePrecisionUnorm`;
  `-graphics-rt-formats` checks it again).
- **Fill and cull (A5).** Solid and wireframe fill with cull none, front and
  back under both `FrontCounterClockwise` settings. Like stock, culling
  happens before wireframe expansion, the edges keep the triangle's
  SV_IsFrontFace, and the edges are drawn as lines of the pipeline's line
  mode.
- **Lines (A6, A9).** At one sample: aliased lines (the diamond rule);
  alpha-antialiased lines (`AntialiasedLineEnable`), and the quadrilateral
  lines `MultisampleEnable` selects. Both snap the endpoints, offset them by
  a snapped perpendicular of half-width 2 or 0.7 pixels without end caps and
  rasterize the quad as two triangles. Antialiased lines scale only
  SV_Target0's alpha by `clamp((1.5 - d) * 0.45, 0, 1)`, with `d` the
  distance from the snapped centerline. Quadrilateral lines have binary
  coverage. UAV-only pipelines (no render target or depth target) with
  `ForcedSampleCount` 0 or 1 run the pixel shader for its UAV writes; a
  forced count above 1 stays E_NOTIMPL for the MSAA slice.
- **Viewports and scissors (B2, C9, F1).** Bridge v30 carries all 16
  viewports and scissors, and the vertex shader's SV_ViewportArrayIndex and
  SV_RenderTargetArrayIndex select among them and among RTV array slices.
  The adapter reports
  `VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation`.
  The rules follow stock:
  - Scissoring is always on. A pixel is drawn only if its center lies
    inside the viewport and inside the viewport rectangle floored to whole
    pixels; the runtime narrows each scissor to that rectangle.
  - An index past the set viewports but below 16 draws nothing. An index of
    16 or more transforms through viewport 15 and scissors through
    scissor 0.
  - A render-target array index past the view's array size draws to
    slice 0.
  - The pixel shader reads back both indices as written.
  - Fractional and negative origins, viewports larger than the target and
    `MinDepth > MaxDepth` are covered.
  - The probe issues one draw per viewport index because the stock release
    tested transforms a batch of vertices through its first vertex's
    viewport.
- **Rasterization rules (C1).** Top-left rule with fractional vertices, a
  watertight fan mesh, degenerate triangles and triangles with NaN or
  infinite positions (dropped), points (always one pixel, centered at .5),
  clipping of triangles with clip-space w < 0, and triangles far larger
  than the target.
- **Interpolation (C2).** Linear, centroid and sample (all evaluated at the
  pixel center at one sample), noperspective and nointerpolation inputs.
  SV_Position is x and y at the pixel center, z, and clip-space w (Vulkan's
  1/w otherwise). Provoking vertex, SV_IsFrontFace and SV_PrimitiveID are
  checked for point, line and triangle lists and strips, adjacency
  topologies and indexed strips with cuts. Odd triangles of a strip with
  adjacency provoke from vertex 2i.
- **Derivatives (C3).** Coarse and fine ddx/ddy of position and attributes,
  in the interior and along triangle edges. Discarding part of a quad keeps
  the derivatives of the remaining lanes, and helper lanes do not write
  UAVs. The WaveIsHelperLane case needs shader model 6.6; FeMe reports 6.0,
  so the owned probe skips it, and it passes on stock.
- **Clip and cull distances (C4).** Up to eight SV_ClipDistance and
  SV_CullDistance values combined, across two declared vectors, and
  interpolated clip distances read in the pixel shader. The executor now
  collects planes from every row and component of the declared elements.

A deliberately wrong antialiased-line coverage factor (0.5 instead of 0.45)
fails the owned lines test, an unfloored viewport bound fails the
fractional and negative origin cases, and withdrawing the
`VPAndRTArrayIndexFromAnyShaderFeedingRasterizer` report fails the option
case; each reference test passes.

Slice 5 ([W3 multisampling](#w3-multisampling)) adds `ForcedSampleCount`
above 1, quadrilateral lines over multiple samples, and centroid and sample
interpolation at more than one sample. Unsupported PSO shapes still fail
`pfnCalcPrivatePipelineStateSize`, which reports through the error
callback.

### W3 multisampling

Slice 5 adds multisampled resources and rendering at 2x, 4x, 8x and 16x.
Bridge ABI v31 carries the sample count, sample mask, alpha-to-coverage
flag, sample pattern and forced sample count. Tests:
`os-routed-warp-compiler-owned-graphics-msaa-coverage`, `-msaa-shading`,
`-msaa-resolve`, `-msaa-depth`, `-msaa-forced`, `-sample-positions`,
`-msaa-format-support`, `-msaa-share` and `-msaa-views`. Each has a
`-reference-` twin that runs the same probe and oracles on stock WARP.
`-owned-graphics-sample-positions-programmable` is owned-only (see below).

- **Resources and views (C5, D2).** MS render targets and depth buffers in
  every format stock multisamples, placed at the 4 MiB MSAA alignment, and
  the center pattern (`D3D12_CENTER_MULTISAMPLE_PATTERN`). Texture2DMS and
  Texture2DMSArray SRVs support `Load` with a sample index, `GetDimensions`,
  and `GetSamplePosition` (DXIL op 75) for the standard patterns.
  `MULTISAMPLE_QUALITY_LEVELS` reports one level at 2x-16x for formats that
  render; a typeless format inherits from its cast set. The
  MULTISAMPLE_RENDERTARGET, LOAD and RESOLVE bits match stock for the
  checked formats. `GetCopyableFootprints` on a 4x target returns a real
  footprint, as stock does. A 4x texture without the render-target flag is
  still rejected with E_INVALIDARG.
- **Coverage (C5).** Per-sample coverage at the D3D standard positions with
  the top-left rule on random triangles. Also covered: the sample mask,
  SV_Coverage input and output, and alpha-to-coverage, whose dither pattern
  matches stock's across 16 tiles. MSAA clears write every sample.
- **Shading (C5).** SV_SampleIndex or `sample` interpolation runs the pixel
  shader once per sample. Also covered: centroid interpolation, and
  EvaluateAttributeAtSample, EvaluateAttributeCentroid and
  EvaluateAttributeSnapped at every count.
- **Depth and stencil (C5).** Per-sample depth comes from the plane through
  the snapped vertices, and per-sample stencil is checked with replace and
  equal tests.
- **Resolves and copies (C5).** `ResolveSubresource` and
  `ResolveSubresourceRegion` cover AVERAGE, MIN, MAX and DECOMPRESS for float,
  UNORM and sRGB formats. AVERAGE on UNORM rounds the summed integer codes
  half-up, as stock does, and sRGB averages in linear space. `CopyResource`
  between MS resources is also covered; `CopyTextureRegion` of MS
  subresources is not checked yet. Sampler-feedback ENCODE and DECODE are
  W4 ([W4 sampler feedback](#w4-sampler-feedback)).
- **Forced sample count and lines (A6).** UAV-only rendering with
  `ForcedSampleCount` 2, 4 and 8, and 16 at feature level 11_1. Coverage
  follows the forced pattern and the shader runs once per covered pixel.
  Multisample-enabled lines are 1.4-pixel quadrilaterals that cover
  individual samples; aliased lines still cover whole pixels.
- **Programmable sample positions (B10, F1).** `SetSamplePositions` with
  one-pixel and 2x2-pixel patterns at every count, for coverage and for
  sample-frequency attributes. FeMe reports
  `ProgrammableSamplePositionsTier` 2 like stock. Stock's
  programmable-pattern rasterizer is only exact for a one-pixel 4x pattern
  on small axis-aligned primitives in the top rows. Beyond that it
  miscovers samples, and many such draws remove the device. So the shared
  mode checks only what stock renders exactly, and the owned-only
  `-programmable` mode checks every pattern on random triangles against
  the spec.
- **Shared MS resources (C5, W2 foreign layouts).** Like stock, a
  same-device NT-handle shared MS render target keeps every sample when it
  is opened. FeMe opens MS resources that FeMe exported. It refuses stock MS
  exports, whose layout is unmeasured, without device removal.

Known gaps (most closed or deferred by
[W3 cleanup part B](#w3-cleanup-part-b)):
- R9G9B9E5_SHAREDEXP multisample rendering and resolve: deferred to W7,
  because the runtime withholds the bits from FeMe.
- `ForcedSampleCount` 16 needs feature level 11_1, and FeMe reports 11_0
  (W7).
- DXIL ops 76 and 77: now supported. Op 92 (InnerCoverage) is deferred to
  W4 with C10.
- `GetSamplePosition` on an SRV: now returns (0,0) for the center pattern.
  It still returns the standard positions after `SetSamplePositions`, as
  stock does.
- Integer and SNORM resolves, and `CopyTextureRegion` of MS subresources:
  now checked.
- Stock importing FeMe MS exports, and cross-UMD MSAA sharing: deferred to
  W4.

Before their fixes, three owned tests failed while their reference twins
passed:
- A float-average UNORM resolve failed `-msaa-resolve` and `-msaa-depth`.
- A raster mask that ignored the forced sample count failed `-msaa-forced`.
- An unlowered op 75 failed `-msaa-views`.

### W3 geometry shaders and stream output

Slice 6 adds geometry shaders and stream output to graphics PSOs, compiled
from DXIL or DXBC through the worker. Bridge ABI v32 carries the GS stage,
the stream-output declarations, strides and rasterized stream, the
`SOSetTargets` views and the SO statistics query heap. The shared graphics
core (the GS and transform-feedback paths the Vulkan frontend uses) runs the
stage. Tests: `os-routed-warp-compiler-owned-graphics-geometry-shader`,
`-gs-instancing`, `-gs-layers`, `-stream-output` and `-so-statistics`,
plus `-geometry-shader-dxbc` and `-stream-output-dxbc`, which build the
same fixtures as DXBC. Each has a `-reference-` twin that runs the same
probe and oracles on stock WARP.

- **Geometry shaders (C6).** Point, line, triangle, line-adjacency and
  triangle-adjacency inputs from list and strip topologies, including strip
  cuts and the odd triangles of strips, whose vertex order the oracles take
  from stock. Point, line-strip and triangle-strip outputs, `maxvertexcount`,
  `RestartStrip`, SV_PrimitiveID into the GS and from the GS to the pixel
  shader, and GS bindings with GEOMETRY visibility. GS instancing at 3 and
  32 instances with SV_GSInstanceID, also combined with draw instancing.
- **Array indices from the GS (C9).** SV_RenderTargetArrayIndex selects RTV
  array slices and SV_ViewportArrayIndex selects viewports
  (`-gs-layers`).
- **Stream output (C7).** PSO declarations with semantic, component ranges
  and output slots, gaps from null semantics, and strides. Up to four
  buffers and four streams, `RasterizedStream` 0 and 1 and
  `D3D12_SO_NO_RASTERIZED_STREAM`, and VS-only stream output (the runtime
  passes a null-code GS with the VS output signature). `SOSetTargets` with
  `BufferFilledSizeLocation`: writes start at the filled size, append across
  draws and update it, and a primitive that does not fit is dropped whole,
  as on stock. Six invalid PSO descriptions are rejected on both drivers.
  Stock links the pixel shader against stream 0 whatever stream is
  rasterized, so the fixtures put the rasterized semantics in stream 0's
  signature too.
- **SO statistics (E3).** `SO_STATISTICS_STREAM0`..`3` queries report
  NumPrimitivesWritten and PrimitivesStorageNeeded across draws, including
  overflow and an unbound slot, and `ResolveQueryData` copies them.
- **SO_BUFFER format support (D1).** The runtime derives SO_BUFFER from the
  driver's buffer bits. Both drivers report it for the 32-bit float and
  integer formats checked and not for R16G16B16A16_FLOAT, R8G8B8A8_UNORM or
  D32_FLOAT.

DXBC stream output needed raising for DXIL ops 51-53 (`ibfe`, `ubfe` and
`bfi`), which become Direct3D's shift-and-mask definitions.

Known gaps:
- D3D12 has no SO overflow predicate, so there is nothing to cover.
- GS invocation and primitive counts are pipeline statistics (E2), covered
  by slice 8 ([W3 graphics queries and predication](#w3-graphics-queries-and-predication)).
- Stock dereferences a null `BufferFilledSizeLocation`. FeMe writes from
  offset 0 and skips the write-back instead; no test relies on it.

Before their fixes, four owned tests failed while their reference twins
passed:
- Odd strip-adjacency triangles in the wrong vertex order failed
  `-geometry-shader`.
- Rejecting the null-code VS-only SO shader failed `-stream-output`.
- Linking the rasterizer against every stream's outputs drew nothing for
  rasterized stream 1 in `-stream-output`.
- An unraised `bfi` failed `-stream-output-dxbc`.
A deliberate break that dropped the filled-size counter failed the owned
`-stream-output` and `-so-statistics` tests.

### W3 tessellation

Slice 7 adds hull and domain shaders to graphics PSOs, compiled from DXIL or
DXBC through the worker. A hull shader compiles twice: phase 0 is the
control-point phase and phase 1 the patch-constant function (DXIL) or the
fork and join phases (DXBC). Both phases report the same domain,
partitioning, output topology, control-point counts and maximum factor.
Bridge ABI v33 (worker protocol 16) carries the phase selector, the hull,
patch-constant and domain stages of a pipeline, and their bindings, with
HULL and DOMAIN root-signature visibility. The shared graphics core (the
patch pipeline the Vulkan frontend uses) runs the stages. Its
`D3DReference` mode uses `feme::graphics::tessellateD3D`, written from the
Direct3D 11 functional specification, which produces the domain points and
primitive order stock WARP does. Tests:
`os-routed-warp-compiler-owned-graphics-tessellation-domains`,
`-tessellation-pipeline` and `-patch-topologies`, plus `-dxbc` variants that
build the same fixtures as shader model 5. Each has a `-reference-` twin
that runs the same probe and oracles on stock WARP. The `D3DTessellator`
unit tests cover the tessellator directly.

- **Domains, partitioning and output topologies (C8).** Tri, quad and
  isoline domains with integer, pow2, fractional_odd and fractional_even
  partitioning. The domain shader writes SV_DomainLocation, the patch
  constants and IDs to stream output, so every domain point and the order
  of every primitive is compared bit for bit with the analytic tessellator
  and with digests stock recorded. The cases include uniform, mixed and
  large factors, triangle_cw, triangle_ccw, point and line outputs, and
  factor clamping above the maximum and below the minimum. Zero, negative
  and NaN edge factors cull the patch. As on stock, pow2 tessellates like
  integer, and a DXIL hull shader ignores `maxtessfactor` while fxc clamps
  to it in a shader model 5 one.
- **System values and patch constants.** SV_TessFactor and
  SV_InsideTessFactor, SV_OutputControlPointID, SV_PrimitiveID in the hull,
  domain, geometry and pixel shaders (restarting with each instance), and
  patch constants and output control points read in the domain shader.
- **HS/DS/GS/PS pipelines.** Tessellated quads render through a pixel shader
  directly and through a geometry shader, and a geometry shader after
  tessellation writes one stream-output record per tessellated triangle.
- **Patch lists (B1).** `D3D_PRIMITIVE_TOPOLOGY_1..32_CONTROL_POINT_PATCHLIST`
  with the PATCH topology type. A trailing incomplete patch is dropped, and
  an indexed draw assembles patches from its indices. Each case checks the
  patch's control points through a weighted tag. A patch topology without a
  hull shader, or a hull shader without a PATCH topology type, is rejected.

The shader-model-5 fixtures reach the driver as DXIL converted by the
runtime. Such a converted hull shader can declare its edge factors as one
arrayed SV_TessFactor while its domain shader declares one element per
factor. Factor extraction and stage linking therefore use the semantic
index, and a consumer row links to the producer row with the same index.

Before their fixes, the owned tests failed while their reference twins
passed:
- Hull and domain bindings were missing from compiled-stage reflection.
- A frameless leaf entry had no unwind entry, which failed
  `-patch-topologies`. Exported entries now keep a frame.
- Ignoring the semantic index put every DXBC edge factor in edge 0 and
  linked every split factor to the first one, which failed
  `-tessellation-domains-dxbc` and `-patch-topologies-dxbc`.
A deliberate break that rotated each clockwise triangle's vertices (same
winding, different order) failed both owned `-tessellation-domains` tests.

### W3 graphics queries and predication

Slice 8 connects OCCLUSION, BINARY_OCCLUSION and PIPELINE_STATISTICS heaps
to graphics draws. Bridge ABI v34 adds an optional `Statistics` accumulator
to each draw. The queue passes it only while an occlusion or statistics
interval is open, so other draws pay nothing. Each statistics slot keeps
every counter at Begin and resolves the full
`D3D12_QUERY_DATA_PIPELINE_STATISTICS` interval. CSInvocations keeps the W2
compute counter. Tests: `os-routed-warp-compiler-owned-graphics-occlusion-queries`,
`-pipeline-statistics` and `-predicated-draws`. Each has a `-reference-`
twin that runs the same probe and analytic oracles on stock WARP, and both
pass. The stock behaviour below was observed with those twins.

- **Occlusion (E1).** Queries count samples that pass every per-sample test,
  and that count is exact. Discard, SV_Coverage, a 0x6 sample mask,
  sample-rate shading and failing depth or stencil remove samples. Depth-only
  passes with a null pixel shader count, and a pixel shader's SV_Depth is
  the depth tested. Clipped geometry counts only its visible samples; culled
  geometry counts nothing. Intervals span several overlapping draws and
  instances. Separate command lists resolve slots that earlier lists ended,
  and slots are reused after a resolve. A binary result is 0 or 1.
- **Input assembly and vertex shading (E2).** IAVertices is the vertex or
  index count of every instance. IAPrimitives counts the primitives each
  topology assembles (one per patch for patch lists), and drops primitives
  that contain a strip cut. Lists resume after the cut; strips drop every
  window that contains it. Unused trailing vertices are not counted.
  VSInvocations follows stock's vertex cache: each assembled primitive
  queues its vertices into a 512-entry batch, which is flushed before a
  primitive that does not fit and at the end of each instance. The shader
  runs once per distinct index value (positions for non-indexed draws) in a
  batch, and an index past the bound view reads as 0. The runtime reproduces
  that model, including the eight-entry triangle-strip-adjacency queue,
  because the executor shades a different vertex set.
- **Clipper and pixel shader (E2).** CInvocations counts every primitive
  entering the clipper. CPrimitives omits a primitive wholly outside one
  viewport x or y plane (despite the guard band) or rejected by the far
  plane. A triangle clipped by the near plane contributes its fan, and
  back-face-culled triangles still count. PSInvocations counts 4 per
  covered 2x2 quad per primitive, so quads shared by two triangles count
  twice. A pixel shader without `[earlydepthstencil]` counts before depth,
  stencil, discard and coverage, so depth-failing draws still count. An
  `[earlydepthstencil]` shader counts after the early test. At MSAA, the
  count is per pixel even with sample-rate shading. A null pixel shader
  counts 0.
- **GS and tessellation (E2).** GSInvocations is input primitives times GS
  instances and GSPrimitives the emitted primitives; a GS that emits nothing
  reports 0. HSInvocations counts patches. DSInvocations is the
  tessellator's de-indexed output, three per triangle with no reuse (18 for
  an integer factor-2 triangle patch).
- **Predicated graphics (B9).** DrawInstanced, DrawIndexedInstanced,
  ClearRenderTargetView, ClearDepthStencilView and ResolveSubresource honour
  EQUAL_ZERO and NOT_EQUAL_ZERO predicates on zero, one and two. That
  includes occlusion culling: a predicate resolved from an occlusion or
  binary-occlusion query skips the draw it guards. Query commands, including
  ResolveQueryData, stay unpredicated as in W2. Slice 9 extends this to
  indirect and bundle draws.

Not covered:
- PIPELINE_STATISTICS1 (AS and MS invocations) is in DDI 0072 but needs mesh
  shaders; it belongs to W4.
- Query results for bundle draws are covered by slice 9 (bundles).
- A draw that rasterizes nothing (no viewport, or a pipeline whose
  targets are not bound) still counts like stock. Cleanup part A fixed
  this; see [W3 cleanup part A](#w3-cleanup-part-a).

With every counter wired but the vertex batch raised from 512 to 4096
entries, the owned `-pipeline-statistics` test failed its `batches` case
while the reference twin passed. Before the counters were connected, every
owned case reported zero.
### W3 indirect draws and bundles

Slice 9 extends the W2 command-signature and bundle machinery to graphics.
A command signature may now end in DRAW or DRAW_INDEXED, preceded by
VERTEX_BUFFER_VIEW and INDEX_BUFFER_VIEW arguments and by root CONSTANT,
CBV, SRV and UAV arguments on a graphics root signature.
`ExecuteIndirect` records one draw snapshot. At execution, each command
patches that snapshot's views, root values and draw parameters from the
argument buffer, clamped by the optional count buffer. Bundles log each
admitted DDI call. `ExecuteBundle` replays the log through the direct-list
DDIs at record time, as stock replays bundles inline. Tests:
`os-routed-warp-compiler-owned-graphics-execute-indirect` and
`-graphics-bundles`. Each has a `-reference-` twin that runs the same probe
and analytic oracles on stock WARP, and both pass. The stock behaviour below
was observed with those twins.

- **Indirect draws (B7).** A count buffer clamps MaxCommandCount from below
  and above, and a zero count draws nothing. Argument-buffer offsets and
  padded strides are honoured. Commands with zero vertices or zero instances
  are skipped. StartVertex, StartInstance, StartIndex and a negative
  BaseVertex apply per command. Each command can bind its own 16- or 32-bit
  index view and vertex views. Root CBV, SRV and UAV arguments work at pixel
  visibility; raw SRV and UAV addresses need only 4-byte alignment.
- **State after ExecuteIndirect (B7).** Root constants the signature set read
  as 0 afterwards, and a vertex slot the signature set is null, so a later
  draw from it draws nothing. Root addresses and the index view the
  signature set are also reset. State set directly before the call is
  inherited by every command and survives the call.
- **Predication and queries (B9, E1, E2).** Predication skips
  `ExecuteIndirect` draws and `ExecuteBundle` draws. Occlusion and
  pipeline-statistics queries count indirect and bundle draws exactly as
  direct draws.
- **Bundles (B8).** Bundles record draws, topology, vertex and index
  buffers, pipeline state, root signatures and arguments, descriptor heaps,
  blend factor and stencil reference. The caller supplies render targets and
  viewports. A bundle that sets the caller's root signature inherits its root
  constants, descriptor tables (without setting heaps), vertex buffers and
  index buffer. It does not inherit the pipeline or topology; the runtime
  resets both, and the descriptor heaps, when the bundle is created or reset.
  The pipeline, topology, vertex buffers, root constants, blend factor and
  stencil reference a bundle sets leak back to the caller. One bundle can be
  replayed several times in a list and in several lists.
- **Indirect calls in bundles (B7, B8).** A bundle may call
  `ExecuteIndirect` with a draw-only signature, clamped by MaxCommandCount.
  A count buffer or a signature that changes root arguments makes the
  runtime fail the bundle's Close with E_INVALIDARG, which both drivers
  reproduce.

With the draw path ignoring the count buffer, the owned `-execute-indirect`
test failed its `draw` case while the reference twin passed. With the
runtime's empty `SetDescriptorHeaps` replayed from bundles, every owned
inheriting bundle case failed while the reference twin passed.
### W3 pipeline libraries and cached PSOs

Slice 10 implements the six pipeline-library DDIs and accepts library
references when the runtime recreates shaders, immutable states and PSOs.
Stock WARP stores nothing itself. Its library size is the size of an empty
object, creation ignores the initial data, `AddPipelineStateToLibrary`
succeeds, and the serialized size is 0. The D3D12 runtime does the rest:
`GetCachedBlob`, `CachedPSO`, and library store, load and serialize. It
writes a versioned header with the adapter's hardware IDs, the driver
version and a hash, then the stored descriptors and shader bytecode, and
appends the driver's (empty) data. On load it validates the header and
recreates the pipeline from the descriptor. The driver sees a normal create
call that carries `LibraryReference`.

FeMe matches this. It does not keep a persistent cache of compiled code, so
every cached or loaded PSO is recompiled through the production worker.
That is the validated cache the design calls for: the runtime versions,
hashes and bounds the blob, and FeMe adds no unvalidated code path. The
driver library is a registered, owner-checked object charged under the
memory contract and counted with the immutable states, so leak audits at
device destruction cover it. A library reference must name a live library
owned by the device. `AddPipelineStateToLibrary` checks the library and
that the PSO is live and owned by the device. Like stock, FeMe ignores
non-empty driver initial data (cleanup part A; before that it returned
E_INVALIDARG). Only a forged blob can carry any, because neither driver
serializes data.

Tests: `os-routed-warp-compiler-owned-graphics-cached-pso` and
`-graphics-pipeline-library`. Each has a `-reference-` twin that runs the
same probe and analytic oracles on stock WARP, and both pass. The native
DDI tests (`Tools/warp-compiler-compute.dxasm`, `-vertex.dxasm` and
`-dxil.hlsl`) cover library ownership, duplicate handles, forged initial
data, foreign and stale libraries, invalid PSOs, the empty serialization,
and PSO creation with live, foreign, stale and null library references.
The stock behaviour below was observed with the twins.

- **Caps.** `D3D12_FEATURE_SHADER_CACHE` reports 0x63 on both drivers:
  SINGLE_PSO, LIBRARY, and the runtime's CONTROL_CLEAR and SESSION_DELETE.
  The AUTOMATIC_INPROC_CACHE, AUTOMATIC_DISK_CACHE and DRIVER_MANAGED_CACHE
  flags need driver support, which neither driver reports.
- **Cached PSOs.** Graphics and compute `GetCachedBlob` return blobs of the
  same size on both drivers. A PSO created from its blob draws and
  dispatches like the original, and its own blob recreates it again. A
  child process recreates both PSOs from blobs written to disk. A blob
  whose descriptor differs (another cull mode) or whose pipeline type
  differs fails with E_INVALIDARG. So do a blob with a corrupted header or
  payload byte and a blob truncated to 4 bytes or by one byte. A blob whose
  hardware device ID is changed fails with D3D12_ERROR_ADAPTER_NOT_FOUND.
- **Pipeline libraries.** An empty library stores graphics and compute
  PSOs and a PSO created from a pipeline-state stream. A duplicate name
  fails with E_INVALIDARG, and a load from the same library returns the
  stored object. `Serialize` into a buffer one byte short fails with
  E_INVALIDARG. A library created from the serialized blob, in the same
  process or in a child, loads each pipeline, and `LoadPipeline` loads the
  stream-created one. A repeated load returns the same object. Loads fail
  with E_INVALIDARG for an unknown name, a mismatched descriptor, or a
  graphics name loaded as compute. Loaded PSOs keep working after the
  library is released. An empty library round-trips, and loads from it fail.
  A serialized library rejects the same forgeries as a cached blob.
  `LoadPipeline` with a stream does not find a PSO stored from a classic
  compute descriptor on either driver, because the runtime hashes the two
  forms differently, so the probe stores a stream-created PSO for that load.

With `AddPipelineStateToLibrary` returning E_NOTIMPL, the owned
`-pipeline-library` test failed at its first store (the runtime then
removed the device) while the reference twin passed. The native DDI test
failed too.

### W3 cleanup part A

Cleanup part A closes the remaining input-assembly and graphics-binding
gaps from the finite list (rows A1 and A2, the vertex-buffer bits of D1),
corrects stale row text (A8, B5) and fixes two stock mismatches left by
slices 8 and 10. Tests: `os-routed-warp-compiler-owned-graphics-vertex-formats`,
`-graphics-instancing` and `-graphics-unbounded-tables` (probe
`WarpGraphicsInputProbe.cpp`, shaders `GraphicsInput.hlsl`), plus new cases
in `-graphics-pipeline-statistics`. Each has a `-reference-` twin that runs
the same probe on stock WARP.

- **Vertex formats.** The driver reports VERTEX_BUFFER for exactly stock's
  48 vertex formats, and the executor fetches all of them. These are the
  32-bit FLOAT/UINT/SINT formats with one to four components, the 16- and
  8-bit UNORM/SNORM/UINT/SINT (and 16-bit FLOAT) formats with one, two or
  four components, R10G10B10A2 UNORM/UINT, R11G11B10_FLOAT,
  B8G8R8A8/B8G8R8X8 UNORM, B5G6R5, B5G5R5A1, B4G4R4A4 and A4B4G4R4. The
  probe streams out every component of each format, plus the missing
  components, and compares the bits exactly. Stock behaviors FeMe matches:
  - UNORM decodes as x/(2^n-1).
  - SNORM multiplies by the reciprocal of the maximum rather than dividing
    (the last bit can differ), then clamps at -1.
  - Missing components read (0,0,0,1), and B8G8R8X8 reads alpha as one.
  - Stock reports the four 16-bit packed formats (B5G6R5, B5G5R5A1,
    B4G4R4A4, A4B4G4R4) but fetches (0,0,0,1) from them.

  At DDI 0072 the runtime withheld A4B4G4R4's vertex-buffer bit from FeMe,
  as it withheld its render-target bit (the DDI-version gate noted in W2
  b5). The W4 DDI migration exposes both, and the probe now fetches
  A4B4G4R4 on both drivers.
- **Instancing.** The probe covers step rates 1, 2, 3 and 0, start-instance
  offsets, indexed draws, and several per-instance slots next to
  per-vertex ones. Per-instance data is fetched at
  StartInstance + instance / step rate, and step rate 0 always fetches
  StartInstance. SV_VertexID starts at 0 for non-indexed draws and is the
  raw index (without BaseVertexLocation) for indexed ones. Like stock, the
  runtime rejects three layouts with E_INVALIDARG, and the probe checks
  all three on both drivers:
  - a slot that mixes per-vertex and per-instance elements;
  - per-instance elements of one slot with different step rates;
  - a per-vertex element with a nonzero step rate.

  FeMe's own E_NOTIMPL for mixed slots is gone.
- **Vertex-only pipelines.** A VS with an input layout and no pixel shader,
  targets or stream output now creates and draws. Stock counts its input
  assembly and vertex invocations but never clips (C invocations and
  primitives are 0). The `vertex-only` statistics case checks this, and
  the vertex-format and instancing probes draw VS-plus-layout pipelines
  with stream output and no pixel shader.
- **Unbounded ranges in graphics stages.** `FemeShaderResources` now carries
  the bound-range table (`BoundRanges`/`BoundRangeCount`, taking the two
  reserved words, so the size is unchanged). The vertex, hull,
  patch-constant, domain, geometry and fragment wrappers pass it to
  SIMDize's runtime-bound index resolution, as compute already did. Heap
  materialization attaches each graphics batch's ranges, and artifacts
  admit the runtime-binding execution flag for graphics stages. The
  `-graphics-unbounded-tables` probe indexes unbounded SRV tables
  dynamically from a vertex and a pixel shader.
- **Pipeline statistics for draws that rasterize nothing.** Stock still
  assembles, shades and clips a draw with no viewport, and a draw whose
  pipeline targets are unbound. It also runs the pixel shader for the
  latter, as a target-less draw. FeMe used to skip both kinds of draw.
  New cases: `no-viewport`, `no-viewport-indexed`, `no-viewport-strip-cut`,
  `unbound-target` and `unbound-depth`.
- **Pipeline-library driver data.** Like stock, `CreatePipelineLibrary`
  ignores non-empty driver data. The native DDI test pins this with a
  forged blob (`Tools/warp-compiler-{compute,vertex}.dxasm` and
  `-dxil.hlsl`). A public test cannot reach the case, because the runtime
  builds the library blob and neither driver serializes data.
  The owned and reference `-cached-pso` and `-pipeline-library` twins
  share a fixture prefix, so they now write their blobs to separate files;
  under parallel lit the owned test could read stock's library blob and
  fail with D3D12_ERROR_DRIVER_VERSION_MISMATCH.
- **Native root-constant and heap-indexed layouts.** D3D root constants
  arrive as constant buffers, so no D3D input produces the runtime ABI's
  native root-constant block (`RootConstantSize`). Native heap indexing
  (`ResourceDescriptorHeap`/`SamplerDescriptorHeap`) is SM 6.6, and FeMe
  reports SM 6.0, so it is deferred to W6.

Each change was checked by breaking it and confirming that only the owned
test failed:
- Making R11G11B10's blue channel decode with a 4-bit mantissa failed
  `-vertex-formats` at R11G11B10_FLOAT.
- Forcing every per-instance divisor to 1 failed `-instancing` (`plain`,
  `offsets`, `indexed`).
- Not attaching the graphics bound ranges failed both
  `-unbounded-tables` cases.
- Restoring the no-viewport skip failed the three `no-viewport` cases.
- Always adding clipper statistics failed `vertex-only`.
- Rejecting driver library data failed the native DDI ownership test.
- Before the unbound-target fix, `unbound-target` failed on FeMe and passed
  on stock.

### W3 cleanup part B

Cleanup part B closes the multisampling and render-target-format gaps
left in rows C5, D1 and D4. Each item was first checked against stock WARP.
It was then either matched exactly by an owned test with a
`-reference-` twin, or refused and deferred. The new tests are
`os-routed-warp-compiler-{owned,reference}-graphics-msaa-target-positions`,
`-msaa-resolve-modes`, `-msaa-copies` and `-video-render-targets`.

- **Render-target sample position and count (DXIL ops 76 and 77).**
  `CanonicalizeStage` raises the ops to the `TargetSamplePosition` and
  `TargetSampleCount` stage ops. `FragmentWrapper` lowers them to the
  draw's sample-rule table: the executor fills a sample-count entry
  (`FemeFragmentSampleCountEntry`), and positions come from the same
  per-draw table that rasterization uses. As on stock:
  - the standard patterns return the D3D positions in 1/16ths;
  - an index at or past the count returns (0,0);
  - the center pattern (`D3D12_CENTER_MULTISAMPLE_QUALITY_PATTERN`)
    returns (0,0) for every sample and the real count;
  - programmable positions return the programmed values.

  Stock quirk: stock keeps the last programmed positions for op 76 in later
  command lists that do not set them. The programmable check therefore runs
  last in `-msaa-target-positions`, and FeMe is not tested on the quirk.
  A sample-rate pixel shader on a center-pattern target fails PSO creation
  on stock, so the probe does not test that combination.
- **`Texture2DMS::GetSamplePosition` (op 75).** Op 75 now also queries the
  bound view's sample pattern through a new image call
  (`feme.cpu.image.querysamplepattern.i32`), which reads the
  `FEME_IMAGE_CENTER_SAMPLES` descriptor flag. The flag is set for SRVs of
  center-pattern resources, which return (0,0) as on stock. After
  `SetSamplePositions`, stock still returns the standard positions through
  a view, and so does FeMe (`-msaa-target-positions`).
- **Resolve modes.** `ResolveSubresourceRegion` MIN and MAX now run on
  R32G32B32A32 and R8G8B8A8 UINT and SINT, comparing per component as
  integers. MIN, MAX and AVERAGE now run on R8G8B8A8 and R16G16B16A16
  SNORM. Stock's SNORM average decodes each sample (with -128 or -32768
  clamped to -1), sums in float, scales by the reciprocal of the count and
  rounds the clamped result to nearest even. FeMe now does the same;
  `-msaa-resolve-modes` checks three random trials per format.
- **Multisampled copies.** `CopyTextureRegion` with a null box and with a
  whole-resource box, and `CopyResource`, between 2x, 4x, 8x and 16x
  textures keep every sample. `-msaa-copies` draws random additive
  triangles into the source and compares each sample of the copy with the
  coverage oracle.
- **Video render targets (D1 and D4).** Stock reports RENDER_TARGET for
  AYUV, NV12, P010 and P016, and draws to them through plane RTVs. Plane 0
  is R8 or R16, and plane 1 is R8G8 or R16G16 at half resolution. FeMe now
  matches. The W2 video plane machinery supplies the plane footprints. RTV
  creation accepts planar formats and stores the plane, clears and draws
  add the plane term to the subresource index, and the draw-time refusal
  of video targets is removed. `-video-render-targets` clears each plane,
  draws a triangle into its corner at the plane's resolution, and compares
  every byte with an exact oracle on both drivers.
- **Deferred.**
  - R9G9B9E5_SHAREDEXP rendering, multisampling and resolve go to W7. Stock
    reports them (Support1 0x02ecd3f1), but at DDI 0072 the runtime
    withholds every bit beyond sampling from FeMe. FeMe sees 0x008013f0,
    so the format cannot be created as a render target. A4B4G4R4 was
    gated the same way at 0072; the W4 DDI migration exposes it, while
    R9G9B9E5 stays withheld at 0110.
  - Cross-driver MS sharing goes to W4. W2 row c11 measured only
    single-sample stock export layouts, so FeMe keeps refusing stock MS
    exports without device removal. Stock importing FeMe MS exports is
    unmeasured. (W4 slice 7 implements it in both directions; see
    [W4 binding and misc caps](#w4-binding-and-misc-caps).)
  - InnerCoverage (op 92) belongs to conservative rasterization and goes
    to W4 with C10.
  - `ForcedSampleCount` 16 needs feature level 11_1 and goes to W7.

Each change was checked by breaking it and confirming that only the owned
test failed:
- Before the SNORM fix, the owned `-msaa-resolve-modes` failed on SNORM
  averages.
- Before the op 75 pattern query, the owned `-msaa-target-positions` read
  standard positions from center-pattern SRVs.
- Before the plane fixes, the owned `-video-render-targets` refused the
  plane RTVs.
- Never setting `FEME_IMAGE_CENTER_SAMPLES` failed the owned
  `-msaa-target-positions` at `center view sample positions 2x`: sample 0
  read (0.25,0.25) instead of (0,0). The reference twin passed.

### W3 graphics caps and off-screen corpus

Slice 11 closes rows F1 and G1 with one probe,
`WarpGraphicsCorpusProbe.cpp`, and two pairs of tests. Both drivers
load as `d3d10warp.dll`, so they cannot run in one process. Each mode
therefore compares against golden tables captured from stock WARP with the
`-reference-` command and embedded in the probe.

- **Caps (F1).** `os-routed-warp-compiler-{owned,reference}-graphics-caps`
  queries 42 graphics fields of `D3D12_OPTIONS` through `OPTIONS21`. It
  also queries `CheckFeatureSupport(FORMAT_SUPPORT)` and the quality levels
  at 1, 2, 4, 8 and 16 samples for all 118 DXGI formats up to
  A4B4G4R4. The answers are compared with stock's tables
  (`GraphicsCapsOptions.inc` and `GraphicsCapsFormats.inc`). The reference
  twin matches the tables exactly. On the owned driver, 11 options match
  exactly, and so do 30 formats in every bit and every quality level. Each
  other answer must equal a listed owned value with a recorded reason
  (`OwnedOptions` and `GraphicsCapsOwnedFormats.inc`). An answer that
  matches neither fails the test.
  - Fix: AI44 and IA44 now report no support, like stock (FeMe claimed
    TEXTURE2D).
  - Fix: the driver now sets `ShaderSpecifiedStencilRef`, which the
    executor implements. The runtime reports `PSSpecifiedStencilRefSupported`
    only at feature level 11_1, so the public answer stays 0 until W7 (F2).
  - Deferred to W7: fields the runtime takes from DDI revisions after
    0072, or does not query at 0072. These are the `OPTIONS7` mesh and
    sampler-feedback tiers, `OPTIONS9`, `OPTIONS12` (the query fails),
    `OPTIONS13` to `OPTIONS16`, `OPTIONS19` and `OPTIONS21`
    `ExecuteIndirectTier` (1.0 rather than 1.1). The R9G9B9E5 and
    A4B4G4R4 bits are also withheld at 0072. The W4 DDI migration makes
    these fields reachable; W4 row A6 and `-graphics-ddi-caps` record
    FeMe's answers.
  - Deferred to W4: conservative rasterization, depth bounds, ROVs, VRS,
    view instancing, standard 64KB swizzle, 64KB-aligned MSAA textures, the
    TILED bit on 86 formats and the sampler-feedback formats.
  - Deferred to W6: `MinPrecisionSupport` and barycentrics. W4-D2 moved them to W4; slice 2 matches stock ([W4 shader model 6.5](#w4-shader-model-65)).
- **Corpus (G1).** `os-routed-warp-compiler-{owned,reference}-graphics-corpus`
  renders eight 64x64 scenes. Each combines several features:
  - `textured-mesh`: a perspective-projected, indexed, depth-tested mesh
    through a root CBV, with a point-sampled texture and an alpha-blended
    quad.
  - `msaa-resolve`: 4x MSAA with depth, resolved to one sample.
  - `gs-stream-output`: GS point sprites, both streamed out and rasterized,
    with the filled size.
  - `tessellation`: fractional-odd quad patches, solid and wireframe.
  - `instancing`: per-vertex, per-instance and step-rate-2 slots with mixed
    vertex formats, into an FP16 target.
  - `deferred`: a three-target G-buffer pass, then a lighting pass that
    loads it, into an sRGB target.
  - `stencil-mask`: a stencil mask, two-sided INCR_SAT and DECR_SAT
    counting, and stencil-tested passes.
  - `indirect-draw`: `ExecuteIndirect` with root constants, DRAW_INDEXED,
    a count buffer and DRAW records.

  The probe hashes each of the 14 outputs and compares the hash with
  stock's. Comparisons are exact, with no tolerance, and all 14 outputs
  match on both drivers. Setting `FEME_GRAPHICS_CORPUS_DUMP` writes the raw
  outputs, for diffing.
  - Fix: FeMe rounded FP16 render-target output and clears to nearest even.
    Stock truncates, as D3D11.3 section 3.2.2 requires ("Round-to-zero must
    be used during conversion to another float format"). The WARP
    truncation switch, previously limited to R11G11B10, now covers R16,
    R16G16 and R16G16B16A16 FLOAT colour output and RTV clears, through a
    shared `truncateSmallFloats` helper. Vulkan keeps round to nearest even.
  - Design note: stock and FeMe can round an interpolated attribute
    differently by one unit, in either direction. A point sample on a texel
    edge can also flip texels. Rather than allow a tolerance, the scenes
    use flat (nointerpolation) colours and sample at coordinates derived
    from SV_Position, away from texel edges. Rasterization coverage, depth,
    tessellation, stream output, blending and the format conversions stay
    exact. `-graphics-interpolation` (C2) already checks interpolation
    precision, with a tolerance.
  - Deferred: comparing the corpus with the Vulkan frontend over the shared
    graphics core. It needs a Vulkan host for the same scenes and moves to
    W7 with the other product evidence.

Deliberate break: with the FP16 truncation removed from RTV clears, the
owned `-graphics-corpus` failed at `instancing color`, and the reference
twin passed.

### W3 finite acceptance list (from stock WARP)

**W3 complete (2026-12-16).** Every row below is Covered or Deferred. Slices 1 to 11 and cleanup parts A and B cover the conventional graphics pipeline with owned and stock-reference controls on the production service package: PSOs with every stage, input assembly, rasterization and interpolation, depth and stencil, blending and logic ops, MSAA, geometry shaders and stream output, tessellation, queries and predication, indirect draws and bundles, pipeline libraries, graphics caps and an off-screen corpus. Deferrals and their milestones:

- W4: conservative rasterization and InnerCoverage (C10), depth bounds (B11), VRS, ROVs, view instancing, mesh and amplification shaders with PIPELINE_STATISTICS1, sampler feedback, tiled resources, the 64KB swizzle and MSAA alignment caps, and cross-driver MS sharing.
- W6: SM 6.6 heap indexing and WaveIsHelperLane, barycentrics and minimum precision.
- W7: feature level 11_1 and above (F2), with `ForcedSampleCount` 16 and `PSSpecifiedStencilRefSupported`; R9G9B9E5 rendering (ALPHA_FACTOR blending and A4B4G4R4 closed with the [W4 DDI migration](#w4-ddi-migration)); the options the runtime takes from DDI revisions after 0072; and the Vulkan-frontend corpus comparison.

Revised at W4 opening ([W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp)): barycentrics and minimum precision move from W6 to W4 (W4-D2). The DDI migration from 0072 to 0110 is W4 (W4-D1); matching stock on options outside W4 that the runtime takes from later DDI revisions stays W7.

Like the W2 list, this bounds W3 by what the stock WARP user-mode driver
(`src\warp\warp10\UMDriver`; citations are file:line in that tree)
implements for the conventional graphics pipeline, under the rule that
FeMe matches stock WARP behavior. W3 closes when every **Gap** row passes
owned public execution on the production service package with an
independent stock-reference control (`os-routed-warp-compiler-owned-*` and
`-reference-*`). **Deferred** rows move to the named milestone and FeMe
keeps rejecting them cleanly. The W2 rows c13 (MSAA and resolves) and d8
(graphics queries and draw indirect arguments) and the depth-format
support bits deferred from b6 land here as C5, B7, E1-E3 and D1-D3.

| ID | Stock WARP behavior (citation) | Status |
|---|---|---|
| A1 | Graphics PSOs with VS and PS (DeviceFunctions.cpp:4258-4350) | Covered. Slice 1 ([W3 first triangle](#w3-first-triangle)): DXIL and SM5 DXBC VS plus PS PSOs compile through the production worker and draw (`os-routed-warp-compiler-owned-graphics-first-triangle` and `-dxbc`, with `-reference-` controls; native `Tools/warp-compiler-graphics.hlsl`). Slice 1b ([W3 graphics bindings and linkage](#w3-graphics-bindings-and-linkage), `-graphics-bindings`): VS/PS resource bindings through graphics root signatures with per-stage visibility. GS, HS and DS: slices 6 and 7 (`-graphics-geometry-shader`, `-graphics-gs-instancing`, `-graphics-gs-layers`, `-graphics-stream-output`, `-graphics-tessellation-pipeline`, `-graphics-tessellation-domains` and `-graphics-patch-topologies`). Graphics PSOs on bundles: slice 9 (`-graphics-bundles`). Cleanup part A ([W3 cleanup part A](#w3-cleanup-part-a)): unbounded descriptor ranges in every graphics stage (`-graphics-unbounded-tables`), and VS-plus-input-layout pipelines without a PS (`-graphics-vertex-formats`, `-graphics-instancing` and the `vertex-only` case of `-graphics-pipeline-statistics`). No D3D input produces the native root-constant layout (D3D root constants arrive as constant buffers). Native heap-indexed layouts (SM 6.6 `ResourceDescriptorHeap`/`SamplerDescriptorHeap`) are deferred to W6, since FeMe reports SM 6.0 |
| A2 | Input layouts: element formats, slots, offsets, APPEND_ALIGNED, per-instance data and step rates (Context.cpp:1208-1234; DeviceFunctions.cpp:4290-4305) | Covered. Slice 1 covered four FLOAT/UNORM formats at step rate 1. Cleanup part A ([W3 cleanup part A](#w3-cleanup-part-a)) adds stock's 48 vertex formats with exact decoded values (`os-routed-warp-compiler-{owned,reference}-graphics-vertex-formats`). Missing components read (0,0,0,1), and stock's reciprocal SNORM scaling is matched. `-graphics-instancing` covers step rates 0 to 3, start instances, indexed draws, multiple per-instance slots beside per-vertex slots, and the runtime's E_INVALIDARG for slots that mix classifications or step rates. Stock deviations FeMe matches: the 16-bit packed formats fetch (0,0,0,1). A4B4G4R4's vertex-buffer bit, withheld at DDI 0072, is exposed by the [W4 DDI migration](#w4-ddi-migration), and FeMe fetches that format like stock |
| A3 | Blend state: independent blend, all factors and ops, dual-source, write masks, sample mask, alpha-to-coverage (DeviceFunctions.cpp:4280-4290; Device.cpp:3153-3161) | Covered (slice 3, [W3 blending and render targets](#w3-blending-and-render-targets)): every factor and operation for colour and alpha, SRC_ALPHA_SAT, blend-factor and dual-source SRC1 factors, write masks, independent blending, sample masks and alpha-to-coverage on single-sample targets, with stock's PSO rejections (`os-routed-warp-compiler-{owned,reference}-graphics-blend`). Multisample alpha-to-coverage is covered by C5 (`-graphics-msaa-coverage`). ALPHA_FACTOR and INV_ALPHA_FACTOR, deferred to W7 at DDI 0072, are Covered since the [W4 DDI migration](#w4-ddi-migration): the runtime reports `AlphaBlendFactorSupported` and the owned blend matrix runs stock's 77 cases |
| A4 | Output-merger logic ops (`OutputMergerLogicOp`, Adapter.cpp:3730-3740) | Covered (slice 3, [W3 blending and render targets](#w3-blending-and-render-targets)): all 16 operations, masked and unmasked, on all 11 unsigned integer render-target formats, with stock's rejections on float and signed targets (`os-routed-warp-compiler-{owned,reference}-graphics-logic-op`) |
| A5 | Rasterizer state: fill and cull modes, front-CCW, depth bias/clamp/slope, depth clip (DeviceFunctions.cpp:4270-4280; Device.cpp:3309-3330) | Covered (slices 2 and 4, [W3 depth and stencil](#w3-depth-and-stencil), [W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation)): depth bias, slope and clamp, and depth clip on and off (`-graphics-depth-bias`); solid and wireframe fill with cull none, front and back under both `FrontCounterClockwise` settings (`os-routed-warp-compiler-{owned,reference}-graphics-cull-fill`) |
| A6 | Line rasterization modes and forced sample count (Device.cpp:3323-3330) | Covered (slices 4 and 5, [W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation), [W3 multisampling](#w3-multisampling)): aliased, alpha-antialiased and multisample-enabled quadrilateral lines and wireframe, and UAV-only rendering with `ForcedSampleCount` 0 and 1 (`-graphics-lines`). Slice 5 adds `ForcedSampleCount` 2/4/8, and 16 at FL 11_1, plus multisampled quadrilateral lines (`-graphics-msaa-forced`). FeMe reports FL 11_0, so it does not reach forced count 16 |
| A7 | Depth-stencil state: depth functions and write mask, front/back stencil ops, masks and functions (DeviceFunctions.cpp:4265-4280) | Covered (slice 2, [W3 depth and stencil](#w3-depth-and-stencil)): `DepthEnable`, all eight comparison functions, `DepthWriteMask` ZERO and ALL, `StencilEnable`, all eight stencil operations in the pass, stencil-fail and depth-fail slots on D24S8 and D32S8X24, all eight stencil functions, read and write masks, and separate front and back faces with cull none for both windings (`os-routed-warp-compiler-{owned,reference}-graphics-depth` and `-stencil`) |
| A8 | Up to eight RTV formats, DSV format and sample description in the PSO (DeviceFunctions.cpp:4265-4275) | Covered. Slice 1 (same tests) covered one RTV format. Slice 2 ([W3 depth and stencil](#w3-depth-and-stencil)) adds all four DSV formats (`-graphics-depth`, `-graphics-stencil`, `-graphics-depth-bias` and `-graphics-depth-output`). Slice 3 ([W3 blending and render targets](#w3-blending-and-render-targets)) adds eight-target MRT with null slots (`-graphics-mrt`) and every non-video render-target format (`-graphics-rt-formats`, row D4). Slice 5 ([W3 multisampling](#w3-multisampling)) adds sample descriptions (row C5: `-graphics-msaa-coverage`, `-msaa-shading`, `-msaa-depth`, `-msaa-resolve` and the other `-graphics-msaa-*` tests) |
| A9 | Primitive topology types and index-buffer strip-cut values (Device.cpp:235-244; CommandList.cpp:1677-1690) | Covered (slices 1b and 4, [W3 graphics bindings and linkage](#w3-graphics-bindings-and-linkage)): POINT, LINE and TRIANGLE topology types, and index-buffer strip cuts of 0xFFFF and 0xFFFFFFFF in both index widths, matching stock: a 0xFFFF cut also cuts 32-bit indices of 0xFFFF, a 0xFFFFFFFF cut never matches a 16-bit index, and point lists drop the cut index, with point, line-strip and triangle-strip restarts (`os-routed-warp-compiler-owned-graphics-topologies`, with a `-reference-` control). Slice 4 verifies the provoking vertex and primitive IDs for every list, strip and adjacency topology and indexed strips with cuts (`-graphics-interpolation`), and adds multisample-enabled lines at one sample (`-graphics-lines`). Slice 7 covers the PATCH type ([W3 tessellation](#w3-tessellation)) |
| A10 | Pipeline libraries and cached PSO blobs (CalcPrivateSize.cpp:796-802; Device.cpp:7381-7479; DeviceDDITables12.cpp:1991-1993) | Covered (slice 10, [W3 pipeline libraries and cached PSOs](#w3-pipeline-libraries-and-cached-psos)): like stock, FeMe serializes no driver data and recompiles every PSO created from a cached blob or loaded from a library, while the runtime owns blob headers, hashes and stored descriptors. Covers `GetCachedBlob`, creation from a blob in the same and a child process, stock's rejections of mismatched, corrupted, truncated and foreign-adapter blobs, library store, load, `LoadPipeline`, serialize and reload across processes, and the SHADER_CACHE caps (`os-routed-warp-compiler-{owned,reference}-graphics-cached-pso` and `-pipeline-library`; native `Tools/warp-compiler-{compute,vertex}.dxasm` and `-dxil.hlsl`). Like stock, FeMe ignores non-empty driver library data (cleanup part A; the native DDI test pins this with a forged blob) |
| B1 | `IASetVertexBuffers`, `IASetIndexBuffer`, `IASetPrimitiveTopology`, including adjacency and patch-list topologies (CommandList.cpp:1630-1690) | Covered (slices 1, 1b and 7, [W3 graphics bindings and linkage](#w3-graphics-bindings-and-linkage) and [W3 tessellation](#w3-tessellation)): vertex buffers in slots 0-2, 16- and 32-bit index buffers, and point-list, line-list, line-strip, triangle-list and triangle-strip topologies plus their adjacency variants, whose adjacency vertices are ignored without a GS like stock (`os-routed-warp-compiler-owned-graphics-topologies`). Slice 7 adds the 1-32 control-point patch lists, including a dropped incomplete trailing patch and indexed patches (`-graphics-patch-topologies` and `-patch-topologies-dxbc`) |
| B2 | Viewport and scissor arrays (DeviceDDITables12.cpp:15-38; CommandList.cpp:427-450) | Covered (slice 4, [W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation)): 16 viewports and scissors selected by SV_ViewportArrayIndex, always-on scissors, indices past the set count or the array, fractional and negative origins, viewports larger than the target, `MinDepth > MaxDepth` and empty scissors, matching stock (`os-routed-warp-compiler-{owned,reference}-graphics-viewports`). Slice 6 adds the same indices from a geometry shader (`-graphics-gs-layers`) |
| B3 | `OMSetRenderTargets` with MRT, null RTVs and a DSV (CommandList.cpp:1765-1774) | Covered (slice 1, same tests): one RTV on a 2D texture with a null or explicit view description. Slice 2 ([W3 depth and stencil](#w3-depth-and-stencil)) adds a DSV, alone or with the RTV, including DSV-only rendering with zero RTVs and a null pixel shader. Slice 3 ([W3 blending and render targets](#w3-blending-and-render-targets)) adds eight RTVs of mixed formats, null RTV slots and RTVs of 2D-array mips and slices, 3D W ranges, 1D and 1D-array subresources and buffer element ranges (`os-routed-warp-compiler-{owned,reference}-graphics-mrt`). Multisample views belong to C5 |
| B4 | `OMSetBlendFactor` and `OMSetStencilRef` (DeviceDDITables12.cpp:96-100, 332-336) | Covered (slice 2, [W3 depth and stencil](#w3-depth-and-stencil)): `OMSetStencilRef` between draws, masked to the stencil width. Slice 3 ([W3 blending and render targets](#w3-blending-and-render-targets)): `OMSetBlendFactor` between draws feeds BLEND_FACTOR and INV_BLEND_FACTOR (`-graphics-blend`). `OMSetBlendFactor(nullptr)` is untested because stock WARP dereferences it |
| B5 | `ClearRenderTargetView` and `ClearDepthStencilView` with flags and rectangles (CommandList.cpp:132-181) | Covered. Slice 1 (same tests): `ClearRenderTargetView` of the whole view and with rectangles. Slice 2 ([W3 depth and stencil](#w3-depth-and-stencil), `-graphics-depth` and `-graphics-stencil`): `ClearDepthStencilView` with DEPTH, STENCIL and both flags, and with rectangles (including one partly outside the view), on every array slice of an array DSV and on all four depth formats. Slice 3 (`-graphics-rt-formats`) clears every claimed render-target format |
| B6 | `DrawInstanced` and `DrawIndexedInstanced` with start vertex/index, base vertex and start instance (CommandList.cpp:75-128) | Covered (slice 1 and slice 1b, [W3 graphics bindings and linkage](#w3-graphics-bindings-and-linkage)): `DrawInstanced` and `DrawIndexedInstanced` with start vertex/index, negative and non-negative base vertex and start instance, matching stock SV_VertexID/SV_InstanceID numbering for both draw kinds (`os-routed-warp-compiler-owned-graphics-topologies` and `-first-triangle`, with `-reference-` controls) |
| B7 | `ExecuteIndirect` DRAW, DRAW_INDEXED, VERTEX_BUFFER_VIEW and INDEX_BUFFER_VIEW arguments with count buffers (CommandList.cpp:1916-1929; Draw.cpp:3406-3421) | Covered (slice 9, [W3 indirect draws and bundles](#w3-indirect-draws-and-bundles)): DRAW and DRAW_INDEXED terminals with vertex and index view arguments and graphics root constant, CBV, SRV and UAV arguments, count-buffer clamps, offsets and strides, zero count, post-call state reset and queries over indirect draws (`os-routed-warp-compiler-owned-graphics-execute-indirect`, with a `-reference-` twin) |
| B8 | Bundles that record and inherit graphics state (CommandQueue.cpp:309-510) | Covered (slice 9, [W3 indirect draws and bundles](#w3-indirect-draws-and-bundles)): bundles record draws, input assembly, pipeline, root signature and arguments, blend factor and stencil reference; inherit root arguments and views from the caller; leak their state back; are reused across lists; and replay draw-only indirect calls, queries and predication (`os-routed-warp-compiler-owned-graphics-bundles`, with a `-reference-` twin) |
| B9 | Draws and indirect draws honor predication (Draw.cpp:2487, 3174, 3420-3421) | Covered (slice 8, [W3 graphics queries and predication](#w3-graphics-queries-and-predication)): DrawInstanced and DrawIndexedInstanced, plus render-target and depth clears and ResolveSubresource, under EQUAL_ZERO and NOT_EQUAL_ZERO, including occlusion culling from resolved occlusion and binary-occlusion queries (`os-routed-warp-compiler-owned-graphics-predicated-draws`, with a `-reference-` twin). Slice 9 ([W3 indirect draws and bundles](#w3-indirect-draws-and-bundles)) adds predicated `ExecuteIndirect` and `ExecuteBundle` draws (`os-routed-warp-compiler-owned-graphics-execute-indirect` and `-graphics-bundles`) |
| B10 | `SetSamplePositions`, programmable sample positions tier 2 (CommandList.cpp:547-563; Adapter.cpp:3730-3740) | Covered (slice 5, [W3 multisampling](#w3-multisampling)): one-pixel and 2x2 patterns (`-graphics-sample-positions`, plus the owned-only `-graphics-sample-positions-programmable`, because stock miscovers most patterns) |
| B11 | `OMSetDepthBounds` (CommandList.cpp:526-546) | Deferred: W4 (depth bounds) |
| C1 | Rasterization: viewport transform, clipping, top-left fill rules, culling and depth clip/clamp (DeviceFunctions.cpp:552-555, 755-765) | Covered (slices 1, 2 and 4, [W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation)): viewport transform, clipping, scissor, depth clip and clamp, cull and front-face settings and wireframe; top-left rule with fractional vertices at 8-bit subpixel precision, a watertight mesh, degenerate and NaN or infinite triangles (dropped), one-pixel points, clip-space w < 0 and very large triangles (`os-routed-warp-compiler-{owned,reference}-graphics-raster-rules`, `-cull-fill`) |
| C2 | Pixel inputs: linear, centroid, sample, noperspective and nointerpolation interpolation; SV_Position, SV_IsFrontFace, SV_PrimitiveID (DeviceFunctions.cpp:967-997) | Covered at one sample (slice 4, [W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation)): linear, centroid, sample, noperspective and nointerpolation inputs; SV_Position with clip-space w; provoking vertex, SV_IsFrontFace and SV_PrimitiveID for every list, strip and adjacency topology, indexed strips with cuts, wireframe, lines and points (`os-routed-warp-compiler-{owned,reference}-graphics-interpolation`, `-cull-fill`). Multisampled centroid and sample positions belong to slice 5 |
| C3 | Pixel derivatives, helper lanes and discard | Covered (slice 4, [W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation)): coarse and fine derivatives of position and attributes, inside triangles and at edges; discard in part of a quad; helper lanes do not write UAVs (`os-routed-warp-compiler-{owned,reference}-graphics-derivatives`). WaveIsHelperLane needs shader model 6.6 and runs on the reference driver only until FeMe reports 6.6 |
| C4 | SV_Depth and conservative depth outputs; SV_VertexID and SV_InstanceID; SV_ClipDistance and SV_CullDistance | Covered (slices 1, 1b, 2 and 4): SV_VertexID and SV_InstanceID, SV_Depth and the conservative depth outputs (`-graphics-depth-output`), and up to eight combined SV_ClipDistance and SV_CullDistance values with clip distances read in the pixel shader ([W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation), `os-routed-warp-compiler-{owned,reference}-graphics-clip-distance`) |
| C5 | MSAA: 2x/4x/8x/16x render targets, sample-rate shading, SV_SampleIndex, SV_Coverage, `ResolveSubresource` and `ResolveSubresourceRegion` (DeviceFunctions.cpp:967-997, 4265-4269; CommandList.cpp:867-884, 930-955) | Covered (slice 5, [W3 multisampling](#w3-multisampling)): `-graphics-msaa-coverage`, `-msaa-shading`, `-msaa-resolve`, `-msaa-depth`, `-msaa-views` and `-msaa-share`. Cleanup part B ([W3 cleanup part B](#w3-cleanup-part-b)): DXIL ops 76/77 for standard, center and programmable patterns, op 75 on center-pattern SRVs and after `SetSamplePositions` (standard positions, as on stock) (`-msaa-target-positions`); integer MIN/MAX and SNORM MIN/MAX/AVERAGE resolves (`-msaa-resolve-modes`); MS `CopyTextureRegion` and `CopyResource` (`-msaa-copies`). Deferred: R9G9B9E5 MSAA to W7 (the runtime withholds its bits from FeMe at DDI 0072); InnerCoverage (op 92) to W4 with C10; cross-driver MS sharing to W4 (W2 c11 covers only single-sample stock layouts; FeMe refuses stock MS exports without device removal); `ForcedSampleCount` 16 to W7 (FL 11_1) |
| C6 | Geometry shaders: instancing, adjacency inputs, SV_RenderTargetArrayIndex and SV_ViewportArrayIndex (DeviceFunctions.cpp:4330-4350) | Covered (slice 6, [W3 geometry shaders and stream output](#w3-geometry-shaders-and-stream-output)): `-graphics-geometry-shader`, `-gs-instancing`, `-gs-layers` and `-geometry-shader-dxbc`. All input and output primitive kinds, strip cuts, SV_PrimitiveID, instancing up to 32 and GEOMETRY-visible bindings, for DXIL and DXBC |
| C7 | Stream output: PSO declarations, `SOSetTargets`, up to four streams, filled-size counters and the rasterized stream (DeviceUMShader.cpp:366-381; Device.cpp:3309-3329; CommandList.cpp:1730-1736) | Covered (slice 6): `-graphics-stream-output` and `-stream-output-dxbc`. Declarations with gaps and component ranges, four buffers and streams, rasterized stream 0, 1 or none, VS-only SO, filled-size append and write-back, whole-primitive overflow and six rejected descriptions |
| C8 | Tessellation: HS and DS, tri/quad/isoline domains, all partitioning modes, 1-32 control-point patch lists (DeviceFunctions.cpp:4330-4350) | Covered (slice 7, [W3 tessellation](#w3-tessellation)): `-graphics-tessellation-domains`, `-tessellation-pipeline` and `-patch-topologies`, each also as `-dxbc`. Every domain and partitioning mode and every output topology, with domain points and primitive order matching stock and the analytic D3D11 tessellator bit for bit. Also factor clamping, culling on zero, negative or NaN factors, the tessellation system values, patch constants in the DS, HS/DS/GS/SO and HS/DS/PS pipelines, and HULL/DOMAIN root visibility |
| C9 | Render-target and viewport array index from any shader feeding the rasterizer (`VPAndRTArrayIndexFromAnyShaderFeedingRasterizer`, Adapter.cpp:3730-3740) | Covered (slice 4, [W3 rasterizer and interpolation](#w3-rasterizer-and-interpolation)): the option is reported, and the vertex shader's SV_ViewportArrayIndex and SV_RenderTargetArrayIndex select viewports and RTV array slices (`os-routed-warp-compiler-{owned,reference}-graphics-viewports`). Slice 6 adds the same indices from a geometry shader (`-graphics-gs-layers`) |
| C10 | Conservative rasterization, VRS, ROVs, mesh/amplification shaders, sampler feedback (Adapter.cpp:3711-3765) | Deferred: W4 |
| D1 | `CheckFormatSupport` RENDER_TARGET, BLENDABLE, DEPTH_STENCIL, IA vertex/index buffer and SO buffer bits from the format table (Device.cpp:4053-4120) | Covered (slice 1): the driver reports RENDERTARGET for R8G8B8A8_UNORM, B8G8R8A8_UNORM, R16G16B16A16_FLOAT and R32G32B32A32_FLOAT and VERTEX_BUFFER for R32G32, R32G32B32 and R32G32B32A32 FLOAT and R8G8B8A8_UNORM, matching stock's table bits for those formats. `WarpCompilerDDITests` pins the driver bits. `os-routed-warp-compiler-owned-graphics-format-support` (with a reference control) checks the public RENDER_TARGET, IA_VERTEX_BUFFER and IA_INDEX_BUFFER bits; the runtime derives the index-buffer bits and adds feature-level-required bits. Slice 2 ([W3 depth and stencil](#w3-depth-and-stencil)) adds the public DEPTH_STENCIL bit, which the runtime derives: D16_UNORM, D24_UNORM_S8_UINT, D32_FLOAT and D32_FLOAT_S8X24_UINT report it and every other queried format does not, on both drivers (12 claimed formats). This closes the depth-format bits deferred from W2 row b6. Slice 3 ([W3 blending and render targets](#w3-blending-and-render-targets)) reports RENDERTARGET for all 53 non-video stock render-target formats, BLENDABLE for the float and normalized ones and OUTPUT_MERGER_LOGIC_OP for the unsigned integer ones; the probe checks all three public bits for every DXGI format up to A4B4G4R4 on both drivers (53 render targets). Slice 6 ([W3 geometry shaders and stream output](#w3-geometry-shaders-and-stream-output)) checks the public SO_BUFFER bit, which the runtime derives, for nine formats on both drivers. Cleanup part A ([W3 cleanup part A](#w3-cleanup-part-a)) reports VERTEX_BUFFER for exactly stock's 48 vertex formats. `WarpCompilerDDITests` pins the driver bits, and `-graphics-vertex-formats` checks the public bit for each format on both drivers. The runtime withholds A4B4G4R4's bit from FeMe (DDI-version gate). Cleanup part B ([W3 cleanup part B](#w3-cleanup-part-b)): RENDER_TARGET for AYUV, NV12, P010 and P016, as stock reports, checked on both drivers by `-video-render-targets`. Deferred to W7: the R9G9B9E5 and A4B4G4R4 render-target bits, which the runtime withholds from FeMe at DDI 0072 |
| D2 | MSAA quality levels (one level for supported formats at 2x/4x/8x/16x, typeless formats inherit from cast formats) and MULTISAMPLE_RENDERTARGET/LOAD/RESOLVE bits (Device.cpp:4321-4380) | Covered (slice 5, `-graphics-msaa-format-support`). Slice 11 ([W3 graphics caps and off-screen corpus](#w3-graphics-caps-and-off-screen-corpus)) compares the quality levels at every sample count and both support words for all 118 formats with stock's (`-graphics-caps`) |
| D3 | D16, D24S8, D32 and D32S8X24 DSVs, including read-only depth/stencil DSV flags and typeless SRV aliases (Device.cpp:2871-2878, 4053-4165) | Covered (slice 2, [W3 depth and stencil](#w3-depth-and-stencil)): owned depth-stencil resources and DSVs of all four formats, typed and created as R16/R24G8/R32/R32G8X24_TYPELESS, with mips and 2D arrays; R16_UNORM, R24_UNORM_X8_TYPELESS, X24_TYPELESS_G8_UINT, R32_FLOAT, R32_FLOAT_X8X24_TYPELESS and X32_TYPELESS_G8X24_UINT SRVs sampling the stored planes; per-plane `CopyTextureRegion` readback; stock UNORM quantization and float32 D32 storage; READ_ONLY_DEPTH and READ_ONLY_STENCIL DSVs while a pixel shader samples the same resource. 1D and multisample DSVs return E_NOTIMPL |
| D4 | Rendering to every stock render-target format, with correct conversion, sRGB and blending | Covered (slice 3, [W3 blending and render targets](#w3-blending-and-render-targets)): clear and draw conversion with readback for every claimed format (`os-routed-warp-compiler-{owned,reference}-graphics-rt-formats`), plus per-format blending including linear-space sRGB (`-graphics-blend`). Cleanup part B ([W3 cleanup part B](#w3-cleanup-part-b)): clears and draws to AYUV and to the NV12, P010 and P016 planes, byte-exact on both drivers (`-video-render-targets`). Deferred to W7: R9G9B9E5 and A4B4G4R4, whose public render-target support the runtime withholds from FeMe at DDI 0072 |
| E1 | Occlusion and binary-occlusion queries (Query.cpp:1054-1090, 1190-1202) | Covered (slice 8, [W3 graphics queries and predication](#w3-graphics-queries-and-predication)): exact per-sample counts with discard, SV_Coverage, sample masks, sample-rate shading, depth and stencil tests, depth-only passes, clipping and culling, across draws, instances and command lists (`os-routed-warp-compiler-owned-graphics-occlusion-queries`, with a `-reference-` twin). Bundle draws belong to slice 9 |
| E2 | Pipeline-statistics queries: IA vertices/primitives, VS/HS/DS/GS/PS invocations, clipper invocations/primitives (Query.cpp:1108-1133, 1204-1235) | Covered (slice 8, [W3 graphics queries and predication](#w3-graphics-queries-and-predication)): every graphics counter matches stock, including the vertex cache batching, strip cuts, adjacency, clipping, culling, early depth, MSAA, GS and tessellation (`os-routed-warp-compiler-owned-graphics-pipeline-statistics`, with a `-reference-` twin). PIPELINE_STATISTICS1 needs mesh shaders (W4) |
| E3 | Stream-output statistics and overflow queries for streams 0-3 (Query.cpp:1142-1153, 1236-1245) | Covered (slice 6): `-graphics-so-statistics` checks NumPrimitivesWritten and PrimitivesStorageNeeded for streams 0-3 across draws, with overflow, an unbound slot, empty queries and `ResolveQueryData`. D3D12 has no SO overflow predicate |
| F1 | Graphics options: `OutputMergerLogicOp`, `VPAndRTArrayIndexFromAnyShaderFeedingRasterizer`, `ProgrammableSamplePositionsTier` 2 (Adapter.cpp:3730-3740) | Covered (slices 3 to 5): `OutputMergerLogicOp` (`-graphics-logic-op`), `VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation` (`-graphics-viewports`) and `ProgrammableSamplePositionsTier` 2 (`-graphics-sample-positions`) are reported and checked. Slice 11 ([W3 graphics caps and off-screen corpus](#w3-graphics-caps-and-off-screen-corpus)) compares 42 graphics option fields, and the format support and quality levels of all 118 formats, with stock's tables on both drivers (`os-routed-warp-compiler-{owned,reference}-graphics-caps`). It fixes AI44 and IA44 and sets the driver's shader stencil-reference cap. Deferred to W4: conservative rasterization, depth bounds, ROVs, VRS, view instancing, 64KB swizzle and MSAA alignment, tiled resources and sampler feedback. Deferred to W6: minimum precision and barycentrics. Deferred to W7: `PSSpecifiedStencilRefSupported` (feature level 11_1), R9G9B9E5 and A4B4G4R4, and the options the runtime takes from DDI revisions after 0072 |
| F2 | Feature-level reporting (Adapter.cpp:4205-4219) | Deferred: W7 (product capability reconciliation) |
| G1 | Off-screen rendering corpus compared against stock WARP | Covered (slice 11, [W3 graphics caps and off-screen corpus](#w3-graphics-caps-and-off-screen-corpus)): eight combined-feature scenes with 14 outputs, hashed and compared exactly with stock's (`os-routed-warp-compiler-{owned,reference}-graphics-corpus`). It fixes FP16 render-target rounding to truncate, as stock and D3D11.3 do. Deferred to W7: the Vulkan-frontend comparison |

**Remaining work:** none for W3. Every row is Covered or Deferred to a named milestone.

### W4 DDI migration

W4 slice 1 closes group A of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp): FeMe's
WARP UMD moves from DDI 0072 to 0110, the version stock WARP negotiates with
the inbox runtime (W4-D1). The shader model stays 6.0 and the feature level
11_0; raising the shader model is slice 2.

- **Negotiation.** The WARP package shims pin `D3D12DDI_SUPPORTED_0110`. The
  runtime creates the device at interface `0x000c0050`, build 110.
- **Tables.** The device core table is `D3D12DDI_DEVICE_FUNCS_CORE_0109`, the
  direct and bundle list tables are `_FUNCS_3D_0108`, and the extended-features
  table is the type-27 `_FUNCS_0096`. The queue table stays `_CORE_0001`.
  - The 0109 resource entries translate `CREATERESOURCE_0109` to the legacy
    descriptor the resource code keeps. Castable formats, sampler feedback and
    creation at a chosen virtual address return E_NOTIMPL; no cap advertises
    them. An initial barrier layout maps to its legacy state. Layouts that
    name no single state (buffers' undefined layout, the read layouts) start
    the resource in an internal state that accepts any use and any first
    barrier. The 0003 entries reject that internal value from callers.
  - New core entries (mesh, amplification, sampler-feedback UAV, program
    identifiers, work-graph memory) refuse cleanly through the existing
    unsupported-entry path. `ImplicitShaderCacheControl` is null, like stock.
  - New list entries: `DispatchMesh`, `Barrier`, `SetProgram` and
    `DispatchGraph` record E_NOTIMPL, so Close fails and the list is invalid,
    without device removal. `OmSetFrontAndBackStencilRef` accepts equal
    references; `RSSetDepthBias` and `IASetIndexBufferStripCutValue` are
    no-ops because the dynamic pipeline flags they serve are refused.
    `OmSetAlphaBlendFactor` is null, like stock's entry.
- **Caps.** OPTIONS_0090 to _0110, OPTIONS1_0103 and SM6_8_OPTIONS_0110 are
  answered with FeMe's real values, zero for features it does not implement.
  Mis-sized queries, OPTIONS_0098 and OPTIONS_0101 return E_UNEXPECTED like
  stock. The OPTIONS_0102 heap sizes are the limits descriptor-heap creation
  enforces; the runtime requires at least 4000 samplers and 1,000,000 views
  at 0110, so the shader-visible sampler limit rises from 2048 to 4000.
- **Runtime-forced options.** At 0110 the runtime reports nine OPTIONS14 to
  19 fields as supported for any driver: independent front/back stencil,
  triangle fans, dynamic strip cut and depth bias, narrow quadrilateral
  lines, non-normalized samplers, and three behavioural guarantees. FeMe
  refuses the work they enable cleanly. New rows A8 to A13 implement or
  verify them.
- **Features that became reachable.** ALPHA_FACTOR blending (W3 A3): the owned
  blend matrix runs stock's 77 cases. A4B4G4R4 (W2 b5): it renders, fetches as
  a vertex format and round-trips through typed UAVs on both drivers;
  `-graphics-rt-formats` renders 52 formats on FeMe and 53 on stock.
  Root signature 1.2 creates (W2 a2 moves to A12). The heap sizes are
  reachable but stay at the runtime's minimums (W2 a7, W7). R9G9B9E5 is still
  withheld by the runtime at 0110 and feature level 11_0; slice 3's feature
  level 11_1 makes its render targets public.

New tests: `os-routed-warp-compiler-{owned,reference}-graphics-ddi-caps`. The
probe compares 32 public answers that derive from the 0110 caps with each
driver's expected value. For the owned driver it also reads the bootstrap
audit, requires the negotiated version `D3D12DDI_SUPPORTED_0110`, and requires
that the runtime queried each 0110 option and FeMe answered it. On both
drivers it creates a shader-visible sampler heap of the reported maximum
size, checks that one more descriptor is refused, and creates a root
signature 1.2 with a `STATIC_SAMPLER_DESC1`. The format-support twins now
report 80 formats and round-trip 53. `WarpCompilerDDITests` checks the
0108 list refusals (`testRefusedListWork`) and the new caps, and the
bootstrap table and heap tests cover the 0109 layouts.

Deliberate breaks:

- Removing the recording error from the refused list entries fails
  `warp-compiler-compute.dxasm` in the native suite.
- Lowering the enforced sampler-heap limit to 3999 fails
  `os-routed-warp-compiler-owned-graphics-ddi-caps` ("Create largest sampler
  heap failed: 0x887a0005").

Results: `check-feme` 4641 passed, 0 failed; the native warp-compiler lit suite
24/24; the package filter `admission|quota|dispatch|graphics` 126/126; the
W0 filter 11/11; `feme-warp-table-tests` and `feme-warp-heap-tests` pass; the
full package lit shows only the three known shim-link failures
(private-ordinal, public-exports and reference forwarding).

Remaining in group A at the time: the new rows A8 to A13, since closed by
slice 7 ([W4 binding and misc caps](#w4-binding-and-misc-caps)). A4 is
covered by slice 4 ([W4 tiled resources](#w4-tiled-resources)).

### W4 shader model 6.5

W4 slice 2 closes group B of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp)
except the deferred rows: FeMe lists shader models 6.1 to 6.5 and reports
`HighestShaderModel` 6.5 (W4-D2). Stock reports 6.8; 6.6 and later stay
W5/W6.

- **Caps.** These now match stock: `MinPrecisionSupport` 3 (10 and 16 bit),
  `DoublePrecisionFloatShaderOps`, `Int64ShaderOps`, `WaveOps` with 4-lane
  waves and four lanes per logical processor in total, `BarycentricsSupported`
  and `Native16BitShaderOpsSupported`. `-graphics-caps` compares them with
  stock. `ViewInstancingTier` stays 0 until slice 3 (C4).
- **ViewID (SM 6.1).** Metadata raising appends an unpacked SV_ViewID input
  for the op. With view instancing disabled, every stage reads view 0.
- **Barycentrics (SM 6.1).** The executor seeds a synthetic SV_Barycentrics
  varying with unit vectors at the triangle's vertices in assembly order.
  Clipping and interpolation treat it like any other float varying, so
  perspective-correct (the default) and `noperspective` both work.
  `GetAttributeAtVertex` canonicalizes to a stage-input load with a vertex
  operand. It reads the unclipped primitive's raw vertex varyings, which
  the executor keeps per quad. Stock confirmed the ordering:
  - list triangles keep API order;
  - odd strip triangles assemble as {T, T+2, T+1}, so the first vertex
    still provokes.
- **Native 16-bit and minimum precision (SM 6.2).** Half and int16
  arithmetic, conversions, `f32tof16` and `f16tof32` use native 16-bit LLVM
  types. Raw and structured buffers load and store 16-bit elements as one
  vector of up to four, and 64-bit elements as one vector of up to two
  (split beyond that). Minimum-precision types are computed at 32 bits,
  which the 10- and 16-bit minimums allow; the oracle accepts either
  precision where they differ.
- **Denormal modes (SM 6.2).** `-denorm preserve` keeps float32 denormals
  exactly. `ftz` and `any` may flush, and both drivers pass.
- **Int64 and doubles.** These cover:
  - 64-bit add, multiply, shifts, divide and remainder;
  - `countbits` and `firstbithigh` on 64-bit operands (the DXIL ops return
    i32);
  - double arithmetic, `fma`, conversions, `asuint`, `asdouble` and
    `splitdouble`.
- **Dot products (SM 6.4).** `dot4add_i8packed`, `dot4add_u8packed` and
  `dot2add` expand to scalar code: the bytes are sign- or zero-extended,
  and the half operands are widened to the float accumulator.
- **WaveMatch and WaveMultiPrefix (SM 6.5).** `WaveMatch`,
  `WaveMultiPrefixOp` (sum, product and the bitwise ops) and
  `WaveMultiPrefixBitCount` become wave-uniform loops over the lanes, built
  from the existing lane read, lane index and ballot intrinsics.
- **Refusals.** Mesh, amplification, inline `RayQuery` and lib_6_3 DXR
  libraries are refused by the runtime itself: FeMe reports MeshShaderTier
  and RaytracingTier 0. The runtime does not gate `WriteSamplerFeedback*`
  on SamplerFeedbackTier, so the compiler scans for sampler-feedback,
  RayQuery and DXR ops and returns `DXGI_ERROR_UNSUPPORTED`. The runtime
  turns any error from shader or pipeline creation into device removal
  (DRIVER_INTERNAL_ERROR), including E_INVALIDARG from `pfnCreateShader`,
  `pfnCalcPrivatePipelineStateSize` or `pfnCreatePipelineState`. The only
  error it passes back cleanly is E_OUTOFMEMORY, so `pfnCreateShader`
  reports E_OUTOFMEMORY for a refused feature and the device stays healthy.
  Stock accepts all five; they are owned deviations until slices 5 and 6
  and W5. Slices 5 and 6 removed the mesh, amplification and
  sampler-feedback refusals; RayQuery and DXR stay refused until W5.
- **Inactive-lane division.** Descriptor validation scalarizes resource
  loads per lane, and lanes outside the entry mask read 0. A vector
  integer divide or remainder on such a value faulted with
  STATUS_INTEGER_DIVIDE_BY_ZERO (`udiv <4 x i64>` in the int64 probe).
  SIMDize now selects divisor 1 in lanes outside the entry mask, unless
  the divisor is a constant non-zero splat.

New tests are owned and reference twins
`os-routed-warp-compiler-{owned,reference}-graphics-pipeline-<mode>`. Each
twin has an analytic oracle computed on the CPU, and every one passes on
stock:

| Mode | Fixture entries (`GraphicsShaderModel.hlsl`) | Oracle |
| --- | --- | --- |
| `sm61-view-id` | ViewVS, ViewPS | SV_ViewID is 0 in both stages |
| `sm61-barycentrics` | BaryVS, BaryPS, BaryLinearPS | Per-pixel barycentrics within 1e-3 for list and strip, perspective and `noperspective`; a nointerpolation input reads the provoking vertex and `GetAttributeAtVertex` reads each vertex in assembly order |
| `sm62-native16` | HalfCS (`-enable-16bit-types`) | Half overflow to infinity, int16 wrap, uint16 shifts, per-lane half stores, `f32tof16`, `f16tof32` |
| `sm62-min-precision` | MinCS | min16float, min16int and min16uint arithmetic; 16- or 32-bit overflow both accepted |
| `sm62-denorm` | PreserveCS, FtzCS, AnyCS | Preserve keeps denormals; ftz and any may flush |
| `sm60-int64-double` | WideCS | 19 int64 and double results |
| `sm64-dot` | HalfDotCS | Both packed dot4add ops and dot2add over four threads |
| `sm65-wave-match` | WaveCS | Match masks, every MultiPrefix op and the bit count over divergent partitions |
| `sm65-refusals` | RayQueryCS, RayLIB | Stock creates each PSO; FeMe refuses with a failure HRESULT and a healthy device. The mesh and sampler-feedback cases were removed when slices 5 and 6 implemented them |

The SM 6.5 corpus aliases `graphics-pipeline-{corpus,bindings,topologies,cached-pso}-sm65`
recompile the existing graphics corpora at `*_6_5`. The native suite also
compiles `warp-compiler-dxil.hlsl` at cs_6_5 and
`warp-compiler-graphics.hlsl` at vs_6_5 and ps_6_5. The newer metadata and
validator version compile unchanged in the worker.

Deliberate break: changing the WaveMatch lane compare in `OpRaising.cpp`
from `icmp eq` to `icmp ne` failed owned `sm65-wave-match`, for example
"WaveMatch at 256: got 0x0000000a want 0x00000005" and "divergent
WaveMatch at 304: got 0x6 want 0x1". The reference twin still passed.
Both twins passed again after the revert.

Results: check-feme 4641 passed, 0 failed (4667 discovered, 15 skipped,
11 unsupported); native `--filter warp-compiler` lit 24/24; package
filter `admission|quota|dispatch|graphics` 152/152 (126 before this
slice); full package lit 11208 passed. The only full-package failures
are the known ones: `private-ordinal-interception`,
`public-exports-interception`, `reference-forwarding` and the two
stride-2048 timeouts.

Remaining at the time, since closed by slices 3, 5 and 6: full view
instancing (C4, slice 3); mesh and amplification (slice 5); and sampler
feedback (slice 6). RayQuery and DXR are W5, and SM 6.6 and later,
including the 64-bit atomics (B9, B10), is W6.

### W4 raster features

W4 slice 3 closes group C of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp).
FeMe now reports the same raster caps as stock: `DepthBoundsTestSupported`
1, `ConservativeRasterizationTier` 3, `ROVsSupported` 1,
`ViewInstancingTier` 1, `VariableShadingRateTier` 1 and
`AdditionalShadingRatesSupported` 1. The owned-deviation entries for these
caps are gone from `WarpGraphicsCorpusProbe.cpp`, so `-graphics-caps`
requires them to match stock. Every rule below was measured on stock WARP
with the reference twins; the stock source only guided where to look.
Each feature is gated on Direct3D rasterization in the shared executor,
so Vulkan behaviour is unchanged.

- **Depth bounds (C1).** `DEPTH_STENCIL1`'s `DepthBoundsTestEnable` and
  `OMSetDepthBounds` (direct lists and bundles) reach the executor through
  the bridge (version 35). The executor's `Direct3DBounds` depth mode
  follows stock:
  - a NaN bound reads as 0;
  - fixed-point formats compare the stored integer with each bound
    converted like a depth value, and D32 compares floats; both ends are
    inclusive, so min > max fails every sample and bounds outside [0, 1]
    pass every sample;
  - the bounds alone gate the color and depth writes; the depth
    comparison only selects the stencil op, and without a depth test an
    out-of-bounds sample keeps its stencil;
  - the bounds are ignored without a DSV, or when neither the depth nor
    the stencil test is enabled; a new list starts with [0, 1].
- **ROVs (C3).** The executor already shades each tile's primitives in
  submission order, so rasterizer-ordered textures
  and buffers lower like other UAVs. The runtime admits ROVs only at
  feature level 11_1, so FeMe now reports 11_1 (W4-D3). This also makes
  `SupportedSampleCountsWithNoOutputs` 0x1f, PS-specified stencil
  references and R9G9B9E5 render targets public; each matches stock
  (`-stencil-ref`, the format and MSAA probes).
- **View instancing (C4).** FeMe reports tier 1. The runtime replays each
  draw once per view; the bridge (version 36) carries the view count,
  locations, the masking flag and the draw's mask. Each replay offsets the
  shader-written viewport and render-target array indices by the view's
  location, while the pixel shader reads them un-offset. SV_ViewID reaches
  the VS, HS (including the patch-constant phase), DS, GS and PS. As on
  stock, `SetViewInstanceMask` is queue state: it starts at 0, a list
  that does not set it inherits the previous list's mask, and a mask with
  bits past the four views is ignored. Masking pipelines skip views whose bit is
  clear. Shared-core fix: the patch-constant phase read SV_ViewID from
  generic input storage, which also affected Vulkan multiview
  tessellation control shaders that read `gl_ViewIndex` there.
- **VRS tier 1 (C5).** Stock really shades coarsely. A triangle draw at a
  rate other than 1x1 shades once per coarse pixel per triangle, on a grid
  aligned to the coarse size, with SV_Position and the attributes taken at
  the coarse center, and replicates the result to each covered fine
  sample. The rate is clamped by the sample count: up to 4x4 at 1 sample,
  2x4 at 2, 2x2 at 4 and 1x1 beyond. Stock's quirks, all matched:
  - the combiners are ignored at tier 1, and a new list resets to 1x1;
  - two triangles sharing an edge both shade the coarse pixels on it;
  - SV_Coverage holds only sample 0 of the first fine pixel and sample 1
    of the second;
  - the depth test always passes and stores 0, even when the rate is
    clamped to 1x1 at 8 samples, except that an SV_Depth shader under
    ALWAYS stores its own depth;
  - points shade at full rate.
  SV_ShadingRate and the shading-rate image are tier 2, which stock does
  not report either.
- **Conservative rasterization tier 3 (C2).** The PSO's conservative mode
  reaches the executor through the bridge (version 38); any mode other
  than OFF or ON is rejected with E_INVALIDARG. For each triangle, the
  executor snaps the vertices to 16.8 and builds per-row pixel spans the
  way stock's conservative rasterizer does:
  - each edge moves 129/256 of a pixel outward along its nearest diagonal,
    the moved corners round to 16.8, and that triangle scan converts at
    pixel centers inside the bounding box grown by about a pixel;
  - a degenerate triangle (zero 16.8 determinant) becomes a parallelogram
    around its segment; it is not culled, faces backward (so back-face
    culling removes it) and shades with its first vertex's attributes;
  - under MSAA, a pixel is covered on every sample when any sample's
    shifted triangle covers it, and the bounding box grows one more row
    downward;
  - stock bins each primitive into the screen tiles its unexpanded
    bounding box touches and rasterizes only inside them, which trims the
    grown coverage. The grid depends on the target size and the
    processor count, and FeMe follows it with
    `std::thread::hardware_concurrency`;
  - the pixel shader sees the extrapolated depth unclamped; the depth
    test clamps it.
  SV_InnerCoverage (DXIL op 92; DXBC `vInnerCoverage` lowers to the same
  op) is a new system value. It follows stock's inner test: each edge, in
  the stage's vertex order, moves half a pixel, and a pixel is inner when
  its center is strictly inside. When an edge lies within half a pixel of
  the opposite vertex, stock leaves the test unset and no pixel is inner.
  Inner coverage is tested at the pixel center even under MSAA. A
  pipeline whose pixel shader reads SV_InnerCoverage without conservative
  rasterization fails creation with E_INVALIDARG on both drivers.

New tests are the owned and reference twins
`os-routed-warp-compiler-{owned,reference}-graphics-pipeline-<mode>`, with
fixtures from `GraphicsRasterFeatures.hlsl`. Each oracle is computed on
the CPU and passes on stock:

| Mode | Fixture entries | Oracle |
| --- | --- | --- |
| `depth-bounds` | DepthVS, ColorPS | Bounds per D16, D24S8, D32 and D32S8, including NaN, min > max and out-of-range bounds; stencil interaction; defaults; no DSV; bundles |
| `rov` | DepthVS, RovPS (DXIL and DXBC) | Overlapping rectangles fold their ids into a texture, a raw buffer and a typed buffer in primitive order |
| `stencil-ref` | DepthVS, StencilRefPS | Shader stencil references replace and conditionally increment |
| `view-instancing` | ViewVS, ViewPS, ViewIndexVS, ViewIndexPS, ViewGS, ViewHS, ViewDS | Eight cases on one queue: the initial mask, four views, an inherited mask, masked views, one view, GS, tessellation and shader-written indices |
| `vrs` | DepthVS, VrsPS, VrsDepthPS | 46 cases: every rate and sample count, the combiners, the list reset, points and the coarse depth and coverage rules |
| `conservative` | DepthVS, ConservativePS, InnerCoveragePS | 70 cases: the exact coverage mask, invocation count, attributes, facing and depth of 38 triangles, the inner coverage of 31, and the refused pipeline without conservative rasterization |

The conservative oracle is an independent model of stock's rasterizer in
the probe; it was fitted case by case against stock until every case
passed, then checked against FeMe.

Deliberate breaks, each reverted:
- depth bounds: turning `Direct3DBounds` off failed owned `depth-bounds`;
- ROVs: shading each tile's bin in reverse order failed owned `rov`;
- view instancing: ignoring the view's viewport offset failed the owned
  shader-indices case;
- VRS: shading at the fine pixel center failed owned `vrs`;
- conservative: an edge radius of 128 and no MSAA row growth failed 28
  owned cases, for example "conservative pixel aligned: 33 mismatches";
  requiring an inner margin of 0.1 failed 14 inner cases.
The reference twins, which do not load FeMe, still passed.

Results: check-feme 4641 passed, 0 failed (4667 discovered, 15 skipped,
11 unsupported); native `--filter warp-compiler` lit 24/24; package
filter `admission|quota|dispatch|graphics|caps` 164/164; full package lit
11220 passed. The only full-package failures are the known ones:
`private-ordinal-interception`, `public-exports-interception`,
`reference-forwarding` and the two stride-2048 timeouts.

Deviations and gaps:
- (Corrected by slice 8,
  [W4 caps, gap report and close](#w4-caps-gap-report-and-close).)
  The installed stock clips triangles at the viewport, with no guard
  band, and at coarse rates shades duplicates along the split. FeMe clips
  the same way and matches (`vrs` "viewport clipped" cases). Stock
  computes conservative inner coverage from the unclipped triangle, and
  FeMe now does too.
- (Tested by slice 8.) Conservative rasterization with VRS, per-sample
  depth under conservative MSAA, lines under VRS and stencil under coarse
  shading are corpus scenes that match stock.
- (Fixed by slice 8.) Stock's coarse depth-stencil path ignores the
  stencil test and stores stencil 0, and FeMe now matches.
- `RSSetShadingRate` on a device that reports tier 0 makes Close fail.
- The tile band depends on the host's processor count, as on stock, so
  the owned and reference twins must run on the same machine.
- `MSAA64KBAlignedTextureSupported` and `StandardSwizzle64KBSupported`
  are group D rows (D6, D7), not raster features. Slice 4 removes their
  owned deviations ([W4 tiled resources](#w4-tiled-resources)).

### W4 tiled resources

W4 slice 4 closes group D and row A4 of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp).
FeMe now reports `TiledResourcesTier` 3, `StandardSwizzle64KBSupported` 1,
`MSAA64KBAlignedTextureSupported` 1 and `SRVOnlyTiledResourceTier3` 1, the
values stock reports at DDI 0110. The owned-deviation entries for these
caps are gone from `WarpGraphicsCorpusProbe.cpp`, and the caps table now
compares `TiledResourcesTier` and `SRVOnlyTiledResourceTier3`, so
`-graphics-caps` requires all four to match stock. Every rule below was
measured on stock WARP with the reference twins of
`os-routed-warp-compiler-{owned,reference}-graphics-tiled-*`; the stock
source only guided where to look.

**Design.**

- **Storage.** A tiled resource (reserved, or committed or placed with a
  64KB layout) keeps a linear shadow in FeMe's usual geometry and a table
  of 64KB tile references. Each tile names a heap and an offset, or is
  null. Before a batch reads the resource, FeMe gathers the mapped tiles
  into the shadow, and null tiles read as zero. After the batch, FeMe
  scatters the changed runs back to their tiles, and writes to null tiles
  are dropped. Batches are serialised while any tiled resource exists, so
  heap retirement cannot race a gather or scatter.
- **Tile order and layouts.** Tiles follow stock's order: subresource
  index, then x, y and z within each subresource, with whole tiles for
  every mip and no packed mips, as stock reports. Inside a tile, the 64KB
  undefined swizzle is row-major, which is stock's deterministic undefined
  swizzle. The standard swizzle interleaves address bits per element size
  for 1D, 2D and 3D, as measured on stock. Reserved multisample textures
  store stock's sample-interleaved layout. Allocation info reports
  stock's layout names, including the device-dependent swizzle chosen by
  element size, and stock's alignments: 64KB for 64KB layouts and
  reserved MSAA. `CheckSubresourceInfo` reports tile offsets and strides
  for tiled textures.
- **Queue DDIs (A4, D3).** `UpdateTileMappings` and `CopyTileMappings`
  are filled in `_CORE_0001` on direct, compute and copy queues. They run
  in queue order with each queue's work and accept NULL, SKIP and
  REUSE_SINGLE_TILE ranges and box regions. Under the W2 admission
  contract, heaps backing tiles are already admitted, the tile tables are
  charged when the resource is created, and an allocation failure in a
  mapping operation is reported through the device error callback
  without removing the device.
- **`CopyTiles` (D4)** copies whole tiles verbatim in region order, in
  both directions, as stock does. Null source tiles read zero, and
  writes to null destination tiles are discarded.
- **Formats (D6).** The runtime derives the public TILED bit itself.
  FeMe's creation checks admit exactly stock's 86 tiled formats (the list
  said 84; the measured count is 86, including A4B4G4R4). Stock's driver
  never sets the DDI TILED bit, and FeMe no longer does either.
- **Shaders (D5, D9).** `CheckAccessFullyMapped` and the status
  out-parameter of texture and buffer reads lowered to a constant
  fully-mapped status here; slice 7b reports real residency (see
  [W4 tile residency status](#w4-tile-residency-status)). `SampleClamp` and the view's
  `ResourceMinLODClamp` clamp the LOD. As on stock, the view clamp is
  relative to the resource's mip 0, not the view's most detailed mip.
  At tier 3 the runtime admits MINIMUM and MAXIMUM reduction samplers,
  and FeMe's reductions match stock's.
- **64KB shares.** This settles the decision W2 deferred: FeMe implements
  the imports. Stock records a texture's storage layout in bits 12-15 of
  the private allocation flags, with 3 for its 64KB tiles and 6 for the
  standard swizzle. FeMe exports single-sample 64KB textures the same
  way. It opens such allocations, from either driver, as committed tiled
  textures over the opened heap. Multisample 64KB shares were refused
  here; slice 7 implements them with stock's multisample layout (see
  [W4 binding and misc caps](#w4-binding-and-misc-caps)). `rgba8-64kb-undefined` and
  `rgba8-64kb-standard` run in all four process routes. A process that
  imports the undefined swizzle sees the runtime make four extra layout
  cap queries, and the probe expects them. Reserved resources may map
  tiles from any heap the runtime has opened.

**Deviations, all documented in the probe:**

- `CheckAccessFullyMapped` and the status out-parameters always report
  fully mapped. The probe records status only for accesses whose tiles
  are all mapped. (Fixed in slice 7b; `tiled-residency` checks statuses
  that touch null tiles.)
- A shader that writes to a null tile and then reads it in the same
  dispatch sees its own write (stock reads zero).
- When aliased tiles are written in the same batch, the last changed run
  wins.
- A heap destroyed while still mapped turns its tiles into null tiles.
  D3D12 leaves this undefined, and stock reads stale memory.
- Box regions reject coordinates outside the tile grid, where stock
  skips them.
- Placed multisample textures with an UNKNOWN layout keep FeMe's own
  byte layout, which differs from stock's. Only reserved MSAA layouts
  are visible through aliasing and compared. (Fixed in slice 7.)
- Zero-element null buffer views were rejected (pre-existing). (Fixed in
  slice 8; `null-buffer-views` matches stock.)

**Deliberate breaks** (each failed as expected and was reverted):

- a wrong bit in the 2D standard-swizzle table failed `tiled-swizzle`
  and `tiled-layout`;
- filling null tiles with 0xCD failed `tiled-copy-tiles` and
  `tiled-mappings`;
- admitting R32G32B32 as tiled, or removing the BC formats, failed
  `tiled-resources`;
- reporting tier 2 failed `-graphics-caps` ("got 2, expected 3");
- a zero fully-mapped status failed `tiled-shader`;
- ignoring the view's MinLOD clamp in the CPU runtime failed the clamp
  rows of `tiled-shader`.

Results: `check-feme` 4641 passed, 0 failed (the two SampleClamp import
tests now expect the raised clamp); the native warp-compiler lit suite
24/24 (the DDI tests now expect stock's format bits and accept a valid
`ResourceMinLODClamp`); the package filter
`admission|quota|dispatch|graphics|caps|reserved|64kb` 190/190, including
the 16 `graphics-tiled` twins and the 8 64KB share routes;
`feme-warp-table-tests` and `feme-warp-heap-tests` pass. The full package
lit passes 11246 tests, and the only failures are the three known
shim-link failures (private-ordinal, public-exports and reference
forwarding).

Remaining work: zero-element null buffer views (done in slice 8). Slice
7 implemented stock's byte layout for placed multisample textures and
multisample 64KB shares, and slice 7b per-texel residency feedback for
`CheckAccessFullyMapped`.

### W4 mesh and amplification shaders

W4 slice 5 closes group E of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp).
FeMe now reports `MeshShaderTier` 1,
`MeshShaderSupportsFullRangeRenderTargetArrayIndex` TRUE,
`MSPrimitivesPipelineStatisticIncludesCulledPrimitives` FALSE and
`ExecuteIndirectTier` 1.1, the values stock reports at DDI 0110. The
runtime reports `MeshShaderPipelineStatsSupported` 1 for both drivers;
neither driver answers it. The mesh owned-deviation entries in
`WarpGraphicsCorpusProbe.cpp` are gone, so `-graphics-caps` and
`-graphics-ddi-caps` require stock's values.
`DerivativesInMeshAndAmplificationShaders` stays 0 and owned, as the list
decided (W6, row B10), and per-primitive shading rate stays 0 on both
drivers (E7). Every rule below was measured on stock WARP with the
reference twins of `os-routed-warp-compiler-{owned,reference}-graphics-mesh-*`;
the stock source only guided where to look.

**Design.**

- **Shaders and PSOs (E1).** `CreateMeshShader`, `CreateAmplificationShader`
  and their size entry in the 0109 device table compile DXIL program
  kinds 13 and 14 in the worker. A PSO stream with an MS, and optionally
  an AS, creates a mesh pipeline. It has no input assembler or vertex
  stage, takes its topology from the mesh shader, and is refused with a
  VS, GS, HS, DS or stream output. Mesh pipelines round-trip through
  pipeline libraries and cached blobs. Slice 2's refusals of mesh and
  amplification entries and of `DispatchMesh` are gone.
- **DXIL raising (E2).** Metadata raising reads the MS (tag 9) and AS
  (tag 10) entry properties: thread counts, the output limits, line or
  triangle topology and the payload size. Signature import reads the
  per-primitive signature list, including `SV_CullPrimitive`, and adds
  an index element for `EmitIndices`. Stage canonicalization turns
  `SetMeshOutputCounts`, `EmitIndices`, `StoreVertexOutput` and
  `StorePrimitiveOutput` into FeMe's stage ops, and payload loads, stores
  and atomics (the AS groupshared payload and `GetMeshPayload`) into task
  payload ops before `DispatchMesh` drops its payload operand. MS
  `SV_ViewID` reads the draw's view index. The compiler encodes the
  thread count, output limits, topology and payload size in the stage's
  group-size words and refuses more than 128 threads or a payload over
  16 KiB.
- **Linking.** DXIL numbers per-vertex and per-primitive output rows
  independently, from 0, and D3D links mesh outputs to pixel inputs by
  semantic. The executor relocates the mesh outputs to the pixel
  shader's locations by semantic, and pipeline creation refuses a pixel
  input with no matching mesh output. Per-primitive `SV_PrimitiveID`,
  `SV_RenderTargetArrayIndex` (full range), `SV_ViewportArrayIndex` and
  user `nointerpolation` attributes reach the pixel shader. Primitives
  with `SV_CullPrimitive` are dropped before the clipper, so they never
  count there.
- **Dispatch (E3, E4).** `DispatchMesh` (the 0108 list entry, in direct
  lists and bundles) and `ExecuteIndirect` with DISPATCH_MESH arguments,
  count buffers and INCREMENTING_CONSTANT arguments (the command's index
  within its call) run the mesh pipeline. Like stock, a dispatch with any
  zero dimension draws nothing and the driver applies no group-count
  limits of its own; the runtime validates them. Predication applies as
  for other draws. Conventional draws on a mesh pipeline, and mesh
  dispatches on a conventional one, are refused.
- **Statistics (E5).** PIPELINE_STATISTICS1 heaps and queries add
  `ASInvocations`, `MSInvocations` and `MSPrimitives`. As on stock, each
  workgroup adds its declared thread count to the invocation counters,
  and `MSPrimitives` counts the primitives `SV_CullPrimitive` did not
  cull. Clipper and pixel-shader counters follow the existing W3 rules.
  Stock's single-sample rasterizer also counts a pixel-shader quad for a
  span row that is exactly empty at an odd left pixel; FeMe models that.
- **Memory admission.** Pipeline creation reserves, after the code
  charges, the storage one mesh workgroup runs in: the payload, both
  stages' groupshared memory, a 16-byte row per output element for every
  vertex and primitive, and the indices. A denial logs
  "FeMe WARP graphics pipeline: mesh storage admission failed" and
  fails creation with E_OUTOFMEMORY, leaving the device usable. In the
  service package the worker's 64 KiB reflection reservations are larger
  than the mesh storage, so `mesh-admission` checks the logged denial
  site only in the in-process package.

**Tests.** `os-routed-warp-compiler-{owned,reference}-graphics-mesh-*`
run seven modes: `basic` (rectangles, output order, maximum output,
line topology, zero dimensions), `amplification` (payloads up to 16 KiB
and zero dimensions), `attributes` (per-primitive attributes and
`SV_ViewID` with view masks), `indirect` (plain, count buffer,
incrementing constant, bundle and predication), `statistics`
(PIPELINE_STATISTICS1 and the legacy query for the same draws, with
culling and empty output), `limits` (culling, empty output, out-of-range
indices and the 65535 and 2^22 group-count limits) and `library`
(pipeline libraries and cached blobs). The owned-only `mesh-admission`
fills the 4 MiB budget and denies the reservation. The native lit test
`warp-compiler-mesh.hlsl` covers the compiler and runtime directly.

**Deviations, all documented in the probe:**

- An index past the output vertex count or array reads undefined data.
  Stock reads whatever an earlier mesh draw left in that slot, even from
  another pipeline; FeMe drops the primitive. The probe checks only the
  in-range triangle.
- `DerivativesInMeshAndAmplificationShaders` stays 0 (W6, row B10).

**Deliberate breaks** (each failed as expected and was reverted):

- skipping the mesh storage reservation failed the in-process
  `mesh-admission` (its denial site never logged);
- counting `SV_CullPrimitive` primitives in `MSPrimitives` failed
  `mesh-statistics` and the native `warp-compiler-mesh.hlsl`;
- writing 0 for every INCREMENTING_CONSTANT failed `mesh-indirect`;
- reading the payload 4 bytes late failed `mesh-amplification`,
  `mesh-library` and `mesh-admission`;
- linking mesh outputs to pixel inputs by register instead of semantic
  failed `mesh-attributes`;
- reporting `MeshShaderTier` 0 failed `-graphics-ddi-caps`
  ("got 0x0, expected 0xa"), `-graphics-caps` and `mesh-basic`.

Results: `check-feme` 4642 passed, 0 failed (the run found the two DDI tests
that still expected DISPATCH_MESH command signatures to be refused; they
now expect them to be admitted and pass on rerun); the native
warp-compiler lit suite 25/25, including `warp-compiler-mesh.hlsl`; the
package filter `admission|quota|dispatch|graphics|caps|reserved|64kb|mesh`
205/205, including the 15 `graphics-mesh` tests, which also pass in the
in-process package. The full package lit passes 11261 tests, and the
only failures are the three known shim-link failures (private-ordinal,
public-exports and reference forwarding).

Deferred: derivatives in mesh and amplification shaders (W6, row B10).

### W4 sampler feedback

W4 slice 6 closes group F of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp).
FeMe now reports `SamplerFeedbackTier` 1.0 (100), the value stock
reports, and the support bits stock reports for
SAMPLER_FEEDBACK_MIN_MIP_OPAQUE (189) and MIP_REGION_USED_OPAQUE (190):
Support1 0x1020, Support2 0x8000, one plane, and one quality level at one
sample and none at 2 or 4. The owned deviations for the tier and both
formats in `WarpGraphicsCorpusProbe.cpp` and
`GraphicsCapsOwnedFormats.inc` are gone. `WarpGraphicsFeedbackProbe.cpp`
embeds the reports measured from stock; its six modes run as
`os-routed-warp-compiler-{owned,reference}-graphics-feedback-*` twins,
and each owned report must equal stock's byte for byte. The stock source
only guided where to look.

**Design.**

- **Maps (F2).** `CreateCommittedResource2` and `CreatePlacedResource1`
  accept the 0109 descriptor's `SamplerFeedbackMipRegion` on the two
  feedback formats. The 0109 translation keeps the region in the legacy
  descriptor's sample quality, and refuses a region on any other format
  or a feedback format without one. The runtime validates the region:
  stock accepts power-of-two widths and heights from 4 up to half the
  texture, with depth 0 or 1. Allocation info and creation refuse what
  stock refuses (no UAV flag, render target, row-major, 64KB swizzle,
  MSAA, 1D, 3D and reserved maps). A map stores one 32-bit word per mip
  region of the top level, tightly packed by row and then slice, and every
  mip subresource names that one grid. The allocation size is that
  storage rounded to 64 KiB, as on stock. The footprints the runtime
  reports come from the texture description, as on stock, and do not
  describe the storage. The KMD sees a map as an unshareable buffer.
- **UAVs.** `CreateSamplerFeedbackUnorderedAccessView` (0109 device table)
  writes an R32_UINT image descriptor over the region grid, records the
  paired texture, and marks the slot as feedback. The descriptor kinds
  are 17 (FeedbackTexture2D) and 18 (FeedbackTexture2DArray) with
  component type 0; the shim's binding validation requires a feedback
  slot for those kinds, and kind 17 requires one slice. Descriptor copies
  are ordinary heap copies.
- **Write ops (F3).** DXIL raising reads the feedback type from the
  resource's extended properties, builds `dx.FeedbackTexture` handles for
  legacy `createHandle`, and raises ops 174-177 to
  `feme.dx.resource.writefeedback` with flags for arrays, explicit levels
  and implicit derivatives. Bound-resource normalization puts feedback
  handles in the UAV namespace. Resource lowering synthesizes pixel-shader
  derivatives for the implicit forms and calls the CPU runtime's
  `femeCpuImageWriteFeedback`, which ORs the mip bits into the map's words
  atomically. Slice 2's compiler refusal is gone. The rules, all measured
  on stock:
  - the LOD is the explicit level, or log2 of the longest texel-space
    derivative (the anisotropic minor length when the sampler is
    anisotropic), plus the sampler and shader biases, clamped to the
    sampler's LOD range and then the view's `ResourceMinLODClamp`. The
    shader's clamp operand is ignored;
  - a linear mip filter marks both levels around the LOD, even at an
    integer LOD; a point mip filter marks the nearest level. The view's
    `MostDetailedMip` adds no offset;
  - taps are placed in the map's region grid, not the texture's texel
    grid. A linear filter marks the 2x2 regions around the 16.8
    fixed-point coordinate less half a region, and anisotropic taps step
    along the major axis in units of regions. Address modes wrap, mirror
    and clamp in the grid, and border taps mark nothing;
  - writes are the same in compute, vertex and pixel shaders.
- **Resolves (F4).** `ResolveSubresourceRegion` with
  DECODE_SAMPLER_FEEDBACK and ENCODE_SAMPLER_FEEDBACK requires R8_UINT
  and runs one transcode per subresource of the decoded resource. MinMip
  decodes to a single-mip R8_UINT texture per slice, or to a buffer for a
  single-slice map. Each byte is the lowest set bit of the region's word,
  or 0xff for an empty word, and encoding writes `1 << (b & 31)`, or 0 for
  0xff. MipRegionUsed decodes to a mip chain. A decoded texel is 0xff
  when any region it covers has that mip's bit, scaled between the region
  grid and the decoded mip, and encoding sets or clears that bit.
  Rectangles and destination offsets apply as on stock. Stock walks past a
  row without bounds; FeMe matches inside the storage and clips at its
  end. Tiled decoded storage returns E_NOTIMPL at record time, because it
  is not implemented.
- **Clears and copies.** `ClearUnorderedAccessViewUint` on a feedback UAV
  empties the whole map, whatever the value or rectangles, as stock does;
  the float clear shares that path. `CopyResource` and `CopyTextureRegion` between maps copy
  only the first 16 bytes of each map row, as stock does.
- **Tiled resources.** A map paired with a reserved texture records
  writes whatever the texture's tile mappings are, including unmapped
  tiles and packed mips, as on stock. Reserved maps are refused like
  stock. Placed maps store stock's byte layout, which the probe reads
  back through an aliasing buffer.
- **Memory admission.** No new storage escapes W2's contract: map storage
  goes through the admitted resource path, resolve, clear and copy
  commands through the charged command-node allocator ("FeMe WARP command
  node admission failed"), and feedback writes and transcodes allocate
  nothing at execution time. Shaders with feedback writes use the
  existing pipeline admission.

**Tests.** The six modes are:
- `caps`: the tier, format support, format info and quality levels;
- `resources`: creation, allocation info, footprints and refusals for
  regions, sizes, arrays, mip counts, placed maps and invalid
  descriptions;
- `write`: 52 cases of the four ops for both map types in CS, VS and PS,
  covering explicit and implicit LODs, biases, gradients, clamps,
  anisotropy, address modes, sampler and view LOD clamps, arrays and a
  40x24 map whose regions do not divide the texture;
- `resolve`: encode and decode round trips of valid and out-of-range
  MinMip bytes, and decode and encode of both types by subresource,
  slice, rectangle and destination offset;
- `clear`: clears, `CopyResource` and `CopyTextureRegion`;
- `tiled`: reserved paired textures and placed-map layouts.

The probe places its MipRegionUsed results at 512-byte-aligned offsets
and binds each map pair before clearing it, so both twins record the same
commands. The native lit test
`feme/test/Transforms/DXIL/dxil-raise-write-sampler-feedback.ll` covers
raising of all four ops.

**Deliberate breaks** (each failed as expected and was reverted):

- reporting `SamplerFeedbackTier` 0.9 failed `feedback-caps` (90 against
  stock's 100);
- decoding MinMip to the lowest set bit plus one failed `feedback-resolve`;
- dropping the half-level rounding of a point mip filter's LOD in the
  runtime failed `feedback-write`.

Results: `check-feme` 4643 passed, 0 failed (the new raise test is
the one added); the native warp-compiler lit suite 25/25; the package
filter `admission|quota|dispatch|graphics|caps|reserved|64kb|mesh|feedback`
217/217, including the 12 `graphics-feedback` twins. The full package lit
passes 11271 tests; the only failures are the three known shim-link
failures (private-ordinal, public-exports and reference forwarding) and
the two known stride-2048 record-counter timeouts.

Deferred to W7: tiled decoded storage for resolves (E_NOTIMPL, untested
against stock). The probe does not check MinMip decodes to buffers, float
clears, wrap in a grid that is not a power of two, or array views with a
nonzero `FirstArraySlice`.

### W4 binding and misc caps

W4 slice 7 closes rows A8 to A13 and the remaining group-G rows (G7 and
G9) of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp),
and the leftovers of [W4 tiled resources](#w4-tiled-resources). Each item
has an owned and a reference probe twin with an analytic oracle, and the
reference twin passes against the installed stock WARP.

**Runtime-reported features (A8 to A13).** The runtime reports these
options for every DDI 0110 driver, so FeMe must implement them:

- **A8.** The WARP compiler bridge ABI moves to v40. Pipelines carry
  separate back-face stencil read and write masks, and draws carry the
  back-face reference from `OMSetFrontAndBackStencilRef`
  (`-graphics-stencil-faces`).
- **A9.** The UMD accepts `TRIANGLEFAN`, and the executor's fan
  topology restarts at cut indices with v[i+1] as the provoking vertex.
  Input-assembler statistics count each fan triangle of a cut-free run.
  Stock draws stray geometry for an indexed fan restarted by a cut index,
  so that case is left out (`-graphics-triangle-fan`).
- **A10.** `RSSetDepthBias` and `IASetIndexBufferStripCutValue` work in
  direct lists and bundles. Measured on stock: the PSO and the dynamic
  setter are last-writer-wins, even for a PSO without the dynamic flags,
  and D24 bias scales by 2^-24 even for a bias of +-1
  (`-graphics-dynamic-state`).
- **A11.** `QUADRILATERAL_NARROW` lines are 1-pixel-wide quads that do
  not extend past their endpoints, and DepthBias is a float
  (`-graphics-narrow-lines`).
- **A12.** Static samplers and sampler descriptors accept
  `NON_NORMALIZED_COORDINATES` and `UINT_BORDER_COLOR`, and the
  `OPAQUE_BLACK_UINT` and `OPAQUE_WHITE_UINT` static borders (white is
  1,1,1,1 on stock). The CPU runtime gains
  `FEME_SAMPLER_INTEGER_BORDER_COLOR`. The runtime refuses sampler flags
  below shader model 6.7 even though it reports the option, so at FeMe's
  6.5 the owned twin checks that clean refusal and the native executor
  tests cover the sampling (`-graphics-sampler-flags`).
- **A13.** With mismatched output dimensions FeMe draws only within the
  extent every bound render and depth target shares. Point sampling
  selects floor(float(u * W)), and anisotropic min/mag with a point mip
  filter (0x54) is accepted and rounds to the nearest mip
  (`-graphics-guarantees`).

**Group G.** G1 to G6, G8 and G10 were already settled (GPU VA bits,
binding tier, typed UAV loads, casting of fully typed formats and so
on). The two gaps close:

- **G7.** FeMe reports `RelaxedFormatCastingSupported` 1, as stock does,
  and keeps the 0109 castable-format list. Views, render targets and
  depth targets may use any castable format, and block-compressed
  resources accept uncompressed UAV and RTV views with block-scaled
  extents. The runtime only reports relaxed casting together with
  enhanced barriers (W6), so the owned twin of
  `-graphics-castable-formats` checks the clean refusal. The reference
  twin covers stock's BC1 block writes and castable render targets for
  when W6 lands. Since W6 slice 1 both twins run them
  ([W6 enhanced barriers](#w6-enhanced-barriers)).
- **G9 and multisample 64KB shares.** Stock stores multisample textures
  in 2x2 quads: element (x, y, layer, s) is at
  `layer*Slice + (((y>>1)*QW + (x>>1))*4S + 4s + 2(y&1) + (x&1))*E`,
  where QW and QH are the quad counts and Slice is
  align16(QW*QH*4*S*E). Its shared multisample exports record storage
  layout 2 in bits 12-15 of the private flags, with the quad row pitch
  and SR|UAV|RT/DS bind flags. This holds for both the UNKNOWN and the
  64KB_UNDEFINED layouts.
  - Committed and placed multisample textures now keep this layout in
    their backing store. FeMe's linear shadow is gathered and scattered
    through the tiled-state machinery.
  - The DDI does not tell the driver that a committed resource will be
    shared, so every committed multisample texture pays that shadow
    synchronization.
  - FeMe exports stock's private info and opens layout-2 shares from
    either driver, including 64KB_UNDEFINED and arrays.
  - Heap backing buffers now accept the 4MB multisample placement
    alignment, which previously removed the device.
  - `-graphics-msaa-share-to-owned` and `-to-reference` cover all four
    process routes: rgba32f at 2x to 16x, rgba8, r32f, r8, 64KB and a
    two-slice array, each against a sample-count oracle.
  - As on stock, an import failure other than out-of-memory removes the
    device.

**Tiled leftovers.**

- Stock decodes the MinMip and MipRegionUsed feedback maps into reserved
  R8_UINT textures. FeMe now writes the decode into the reserved
  texture's shadow (`-graphics-feedback-tiled`).
- Placed multisample textures use stock's quad layout, and
  `-graphics-tiled-msaa` reads it through an aliased buffer for every
  format, sample count and layout.
- **Decision: per-texel residency stays remaining work.** (Done in
  slice 7b; see [W4 tile residency status](#w4-tile-residency-status).)
  `CheckAccessFullyMapped` and the status out-parameters still report
  fully mapped. Matching stock needs:
  - the image and buffer descriptors to carry a live tile-residency map
    that follows `UpdateTileMappings` and `CopyTileMappings` on every
    queue;
  - every inlined sample, gather and load helper in the CPU runtime to
    accumulate a status over its exact footprint (bilinear and
    anisotropic taps and both mips), with stock's footprint rules;
  - DXIL raising to replace the constant status with value-plus-status
    intrinsics.

  That spans the runtime ABI, the compiler and the UMD, and is larger
  than this slice. The tiled-shader probe still records status only for
  fully mapped accesses.

**Deliberate breaks** (each failed as expected and was reverted):

- using the front reference for back faces, ignoring the dynamic bias,
  and drawing narrow lines 1.4 pixels wide each failed their owned
  twins;
- ignoring the UINT-border flag in `prepareSampler` failed the native
  sampler test;
- the first target's extent failed `-graphics-guarantees`, and the old
  filter mask failed `--dxil-samplers`;
- treating reserved buffers as quad-only (an accidental break found
  during development, not a planned one) failed `tiled-shader`,
  `tiled-mappings` and `tiled-copy-tiles`;
- leaving committed multisample textures without the quad shadow failed
  `-graphics-msaa-share-to-reference` on the owned driver.

Results: `check-feme` 4643 passed, 0 failed; the native warp-compiler
lit suite 25/25; the package filter
`admission|quota|dispatch|graphics|caps|reserved|64kb|mesh|feedback`
235/235 (217 plus the 18 new twins), and the wider filter that adds
`msaa|multisample|resolve|tiled|share|sample|video` passes with no
failures; `feme-warp-table-tests` and all six `feme-warp-heap-tests`
modes pass. The full package lit passes 11289 of 11294 tests. The only
failures are the three known shim-link failures (private-ordinal,
public-exports and reference forwarding) and the two known stride-2048
record-counter timeouts.

Follow-up work:

- zero-element null buffer views (done in slice 8);
- executing A12 sampler flags once FeMe reports shader model 6.7 (W6);
- G7 relaxed casting (done in W6 slice 1).

### W4 tile residency status

W4 slice 7b removes the last D5 deviation of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp):
`CheckAccessFullyMapped` and the status out-parameters of `Sample*`,
`Gather*`, `Load` and typed buffer loads now report the real tile
residency of what the access touches, matching stock WARP for DXIL and
DXBC. Every rule below was measured on stock with the reference twins.

**Design.**

- **UMD (bridge 41, artifact ABI 21).** Image and buffer bindings carry a
  `FeMeWarpTileResidency` that points at the resource's live tile table
  and per-subresource tile grid, so `UpdateTileMappings` and
  `CopyTileMappings` are seen by later dispatches without re-recording.
  Views of non-reserved resources carry a null table and are always fully
  mapped.
- **Compiler.** `OpRaising` leaves a `feme.residency.status` marker only
  when a status is used. `ResourceLowering` resolves each marker to the
  access's `.status` runtime entry, or to a typed-buffer residency call,
  with the same operands.
- **Runtime.** The `.status` entries run the same inlined sample, gather
  and load code with a residency context and AND together the residency
  of every texel in the footprint. Plain entries pass a null context, so
  every residency check folds away. Comparing the optimized runtime
  bitcode before and after this slice, 233 of the 234 plain image and
  resource entries have the same instructions (allowing for the 8 bytes
  added to the descriptor size). `sample.3d.v4f32` has the same loads,
  calls and floating-point operations, with a slightly different branch
  structure.

**Stock footprint rules** (the runtime matches each one):

- A bilinear tap is in the footprint only if its weight, truncated to
  8 bits, is nonzero. Gather and comparison taps follow the same rule.
- The two trilinear levels use the weight rounded to 8 bits, ties to
  even. The lower level counts unless the weight rounds to 1, and the
  upper level counts unless it rounds to 0.
- An out-of-range level, layer or texel coordinate checks index 0
  instead, so `Load` past the edge of mip 0 reports tile (0, 0).
- Typed buffer loads check the tile holding the element's first byte,
  and out-of-range elements check the view's first tile. Raw and
  structured buffer loads always report fully mapped.

**Tests.** `os-routed-warp-compiler-{owned,reference}-graphics-tiled-residency`
(DXIL, SM 6.5) and `-tiled-residency-dxbc` (cs_5_0) map a 256x256 R32F
texture with 9 mips, leaving tile (1, 0) of mip 0 and all of mip 2
null, and a 4-tile buffer with tiles 1 and 3 null. They check 201
cases against stock: point, linear and bilinear sampling at edges,
corners, clamps and LODs; subtexel and mip-level weights from 1/4096 to
4095/4096; offsets; anisotropic gradients; gather; comparison sample and
gather; `Load` with offsets and out-of-range coordinates; raw, raw4,
typed and structured buffer loads; a buffer view starting at a null
tile; and committed resources. The probe caches each compute pipeline
so the owned twins finish in about 7 seconds. New lit tests
`dxil-raise-residency-status.ll` and
`dxil-resource-lowering-residency-status.ll` cover the compiler passes.

**Deliberate break** (failed as expected, then reverted): leaving the
X1 bilinear tap out of the footprint failed both owned twins on the
`corner` cases.

Results: `check-feme` 4645 of 4645 (4643 plus the two new compiler
tests; the artifact ABI unit test, which still expected 20, was fixed
and rerun); the native
warp-compiler lit suite 25/25; the package filter
`admission|quota|dispatch|graphics|caps|reserved|64kb|mesh|feedback|residency`
245/245, including the four new residency twins. The full package lit
passes 11293 of 11298 tests. The only failures are the three known
shim-link failures (private-ordinal, public-exports and reference
forwarding) and the two known stride-2048 record-counter timeouts.

Remaining work: none for D5. Slice 8 closes zero-element null buffer
views; A12 sampler flags at shader model 6.7 and G7 relaxed casting move
to W6.

### W4 caps, gap report and close

W4 slice 8 closes rows H3 and H4 of the
[W4 finite acceptance list](#w4-finite-acceptance-list-from-stock-warp),
closes or defers the stock deviations recorded by the earlier slices,
and audits every W4 row.

**Gap report (H3).** `feme/docs/WARPW4GapReport.json` compares FeMe's
reported profile with the feature level 12_2 requirement table
(DirectX-Specs `D3D12_FeatureLevel12_2.md`, plus the inherited 12_0 and
12_1 requirements) and with stock's answers. Each of the 23 requirements
records the cap, the requirement, the minimum and comparison, FeMe's
value, stock's value, a status and the row. The status is one of:
- `meets`;
- `matches-stock-below-12_2`: C5 (VRS tier 1) and G5 (32 address bits
  per resource);
- `deferred Wn`: H1 (feature level 12_1 rather than 12_2; W7) and H2
  (raytracing tier; W5).

The report also lists the status of every W4 row.
`os-routed-warp-compiler-{owned,reference}-graphics-gap-report`
regenerate the report from the live caps of the driver under test and
the recorded column of the other, and require a byte match. They fail
when a live cap diverges from the JSON, and when a requirement is below
12_2 without matching stock or carrying a deferral. Set
`FEME_GAP_REPORT_WRITE=<path>` to write the regenerated report.

**Zero-element null buffer views.** Stock accepts buffer SRVs and UAVs
with `NumElements` 0 on a null resource: loads read zero,
`GetDimensions` reports zero and writes are dropped. FeMe rejected them
and removed the device. It now accepts them like stock
(`-graphics-null-buffer-views`: typed, structured and raw SRVs and a
typed UAV).

**Guard band.** Slice 3 recorded that stock splits triangles that cross
the viewport and FeMe does not. Testing the installed stock showed that
both drivers clip at the viewport, with no guard band, and shade
duplicate coarse pixels along the split edge. The `vrs` probe now has
2x2 and 4x4 "viewport clipped" cases, and FeMe matches their invocation
counts. The newer stock source clips to a guard band of plus or minus
2^22 pixels. Revisit this in W7 if the inbox WARP adopts it.

**Corpus (H4).** `--graphics-corpus` gains a `corpus-w4` mode
(`GraphicsCorpusW4.hlsl`), compared exactly with hashes captured from
stock. Its scenes are:
- `mesh-amplification`;
- `vrs-coarse`;
- `conservative`, with inner coverage;
- `rov-order`;
- `depth-bounds`;
- `tiled-null-tiles`, sampling with null tiles;
- `conservative-vrs`;
- `conservative-msaa-depth`;
- `lines-vrs`;
- `stencil-coarse`;
- `view-instancing`, into an array render target.

Each scene requires a minimum number of distinct output values, so an
empty frame cannot pass. The scenes cover the combinations slice 3 left
untested: conservative rasterization with VRS, per-sample depth under
conservative MSAA, lines under VRS and stencil under coarse shading.

**Stock behaviours the corpus found.**
- **Inner coverage (matched, WARP only).** Stock evaluates
  conservative inner coverage with the edge equations of the whole,
  unclipped triangle, and reuses them for every piece of a clipped fan.
  FeMe computed them per fan piece. The executor now computes them once
  from the snapped, unclipped vertices when every w is positive.
- **Coarse stencil (matched, WARP only).** Stock's coarse (VRS) depth
  and stencil path ignores the stencil test and stores stencil 0,
  whatever the operations and masks. This extends slice 3's coarse-depth
  quirk. Under a coarse rate FeMe now uses a stencil state that always
  passes and writes zero. The Vulkan path is unchanged.
- **View-instancing replay leak (not matched).** After a pipeline with
  view instancing, stock keeps replaying every later draw on the device
  once per view, even in new command lists whose pipelines have no view
  instancing. This is a stock bug. FeMe does not copy it, and the corpus
  renders its view-instancing scene last.
- **Sloped per-sample depth (deferred to W7).** Stock evaluates depth
  from a plane equation, and FeMe interpolates it barycentrically. Sloped
  per-sample depth under MSAA therefore differs by a few ULPs (up to
  about 5e-4 on subpixel triangles), even without conservative
  rasterization. `conservative-msaa-depth` uses a flat depth per triangle
  and matches exactly. Bit-exact sloped depth is deferred to W7.

**Deliberate breaks** (each failed as expected and was reverted):
- computing inner coverage per fan piece failed owned `corpus-w4` on
  `conservative`;
- keeping the pipeline's stencil state under coarse shading failed it on
  `stencil-coarse`, for colour and stencil;
- changing FeMe's recorded shader model in the JSON failed both
  gap-report twins.

The reference twins, which do not load FeMe, still passed.

Results: `check-feme` 4645 passed, 0 failed; the native warp-compiler lit
suite 25/25; the package filter
`admission|quota|dispatch|graphics|caps|reserved|64kb|mesh|feedback|residency`
251/251, including the new gap-report, null-buffer-views and corpus-w4
twins. The full package lit passes 11299 of 11304 tests. The only
failures are the three known shim-link failures (private-ordinal,
public-exports and reference forwarding) and the two known stride-2048
record-counter timeouts.

Every W4 row is now Covered or Deferred, so W4 is complete (see the
status note at the top of the list below).

### W4 finite acceptance list (from stock WARP)

**W4 complete (2026-12-17).** Every row below is Covered or Deferred, and the rows that stock does not support say so. Slices 1 to 8 cover the feature level 12_2 advanced graphics and resource features at stock WARP's values, with owned and stock-reference controls on the production service package: DDI 0110, shader model 6.5, depth bounds, conservative rasterization tier 3 with inner coverage, ROVs, view instancing, VRS tier 1, tiled resources tier 3 with per-texel residency, mesh and amplification shaders, sampler feedback 1.0, the OPTIONS14 to 19 binding and raster features, cross-driver MS sharing, the machine-readable gap report (`feme/docs/WARPW4GapReport.json`) and an off-screen W4 corpus that matches stock exactly ([W4 caps, gap report and close](#w4-caps-gap-report-and-close)). Deferrals and their milestones:

- W5: DXR library targets (B4), and DXR 1.1 with `RayQuery` (H2).
- W6: SM 6.6 64-bit atomics (B9) and mesh derivatives (B10); executing A12 sampler flags once FeMe reports SM 6.7; work graphs (G10). Relaxed casting (G7) and enhanced barriers landed in W6 slice 1.
- W7: feature level 12_2 reporting (H1, W4-D3); stock's values for the options outside W4, including the 0102 heap sizes (G10); bit-exact sloped per-sample depth, where stock evaluates a plane equation and FeMe interpolates barycentrically; tiled decoded storage for feedback resolves; and a guard band, if the inbox WARP adopts the newer source's.
- Stock does not support; FeMe matches: VRS tier 2 (C5), per-primitive shading rate and the sum combiner (E7), 40 address bits per resource (G5), and tiled resources tiers 4 and 5 (D1).

Recorded deviations that remain, each documented in its slice: stock's view-instancing replay leak, which FeMe does not copy; `RSSetShadingRate` on a tier-0 device makes Close fail; the tile band depends on the processor count, as on stock; the tiled write-then-read, aliased last-writer, destroyed-heap and out-of-grid box behaviours ([W4 tiled resources](#w4-tiled-resources)); and the mesh out-of-range index behaviour ([W4 mesh and amplification shaders](#w4-mesh-and-amplification-shaders)).

Opened 2026-12-17. Slice 1 ([W4 DDI migration](#w4-ddi-migration)) closes group A except A4. Slice 2 ([W4 shader model 6.5](#w4-shader-model-65)) closes group B except the deferred B4, B9 and B10. Slice 3 ([W4 raster features](#w4-raster-features)) closes group C. Slice 4 ([W4 tiled resources](#w4-tiled-resources)) closes group D and A4. Slice 5 ([W4 mesh and amplification shaders](#w4-mesh-and-amplification-shaders)) closes group E except E7, which stock does not support. Slice 6 ([W4 sampler feedback](#w4-sampler-feedback)) closes group F. Slice 7 ([W4 binding and misc caps](#w4-binding-and-misc-caps)) closes A8 to A13, G7 and G9. Slice 7b ([W4 tile residency status](#w4-tile-residency-status)) removes the D5 residency deviation. Slice 8 ([W4 caps, gap report and close](#w4-caps-gap-report-and-close)) closes H3 and H4. This
list bounds W4 by what stock WARP reports and executes for the feature
level 12_2 advanced graphics and resource features, under the rule that
FeMe matches stock WARP behavior. Citations are file:line in
`src\warp\warp10\UMDriver`. Citations prefixed `warp10\` or `Libraries\`
are relative to `src\warp`. W4 closes when every **Gap** row passes owned
public execution on the production service package with an independent
stock-reference control (`os-routed-warp-compiler-owned-*` and
`-reference-*`). **Deferred** rows move to the named milestone, and FeMe
keeps reporting them as unsupported. Rows marked **Stock does not
support; FeMe matches** are FL 12_2 requirements that stock WARP itself
does not meet. FeMe reports stock's value for them.

**Decisions.**

- **W4-D1: DDI migration in W4.** FeMe moves from DDI 0072 to the version
  stock WARP negotiates, 0110, as the first W4 slice. Stock exposes most
  W4 features only at DDI 0073 or later:
  - the mesh-shader and sampler-feedback tiers exist only in
    `D3D12DDI_D3D12_OPTIONS_DATA_0073` and later (Adapter.cpp:3705-3764);
  - `pfnDispatchMesh` is in the 0074 command-list table;
  - `pfnCreateMeshShader`, `pfnCreateAmplificationShader` and
    `pfnCreateSamplerFeedbackUnorderedAccessView` (0075) are in the later
    device tables;
  - ExecuteIndirect mesh arguments need `ExecuteIndirectTier` 1.1 from
    OPTIONS_0110 (Adapter.cpp:3457-3469).

  At 0110 the runtime queries every option FeMe now answers with
  E_NOTIMPL. FeMe answers each one honestly: it reports what it
  implements and reports zero or not supported for the rest. Matching
  stock for options outside W4 stays W7. This revises the W3 deferral of
  "options the runtime takes from DDI revisions after 0072" to W7: the
  migration is W4, and matching stock's non-W4 values stays W7.
- **W4-D2: shader model 6.5 in W4.** FeMe reports SM 6.5, with every SM
  6.1 to 6.5 operation working except the DXR ops (inline `RayQuery` and
  the DXR library targets), which are W5. SM 6.6 and later is W6. The W4
  features need SM 6.1 or later:
  - view instancing and barycentrics need SM 6.1;
  - the SV_ShadingRate semantic needs SM 6.4;
  - mesh, amplification and sampler-feedback shaders need SM 6.5.

  Two W3 deferrals move to W4 as a result:
  - Barycentrics, an SM 6.1 op, moves from W6 to W4, because stock
    reports `BarycentricsSupported` = 1 (Adapter.cpp:3746).
  - Minimum precision moves from W6 to W4, because stock reports
    `MinPrecisionSupport` 10 and 16 bit (Adapter.cpp:3270). DXIL encodes
    min precision with the same half and i16 types that SM 6.2 native
    16-bit ops need.
- **W4-D3: feature-level reporting stays W7.** FeMe keeps reporting
  feature level 11_0 until W7 product reconciliation. The exception is a
  runtime feature-level gate that blocks a W4 feature, like the FL 11_1
  gates W3 found for `ForcedSampleCount` 16 and shader stencil
  references. If a W4 slice hits one, it raises the reported level as far
  as that feature needs, records it in its row, and limits the reported
  level to what stock reports. Stock's installed binary reports 12_1, so
  FeMe cannot report 12_2 (row H1).

**DDI findings.** These were observed on the development machine
(Windows build 26300, inbox `D3D12Core.dll` 10.0.26100.9549, System32
`d3d10warp.dll` 10.0.26100.9711) with a throwaway forwarding shim between
the runtime and stock.
- **Stock negotiates 0110.** The installed stock binary lists 77 versions
  ending at `D3D12DDI_SUPPORTED_0110` (interface R8, build 110). The
  runtime passes Interface 0x000c0050 and Version 110 << 16 to
  `CalcPrivateDeviceSize` and `CreateDevice`.
  - The newer stock source lists versions up to 0129
    (Adapter.cpp:1451-1555).
- **The runtime's own build is 0110, so 0110 is the highest DDI FeMe can
  get.** With the shim reporting one R8 build N, for any N from 72 to
  130, the runtime still negotiated build 110 for every N above 110.
  - W0's matrix shows 0110 reaching `CreateDevice` from FeMe
    ([W0 probe](W0WindowsIntegrationProbe.md), DDI matrix). So 0110 is
    both the stock version and the ceiling.
- **Tables the runtime takes at 0110:**
  - the device core table (type 0, 992 bytes = 124 entries, stock's 0109
    table, Adapter.cpp:386-726);
  - the 3D command-list table (type 1, 600 bytes = 75 entries, stock's
    0108 table, Adapter.cpp:735-990), at indices 0 (direct) and 1
    (bundle);
  - the command-queue table (type 2, 56 bytes, unchanged
    `D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001`);
  - the 0096 extended-features table (type 27, 32 bytes), which replaces
    the 0020 table (type 8) FeMe fills today.

  `GetOptionalDDITables` returns no tables.
- **Device core table, 0072 to 0109.**
  - 12 entries change signature:
    - `CalcPrivateDepthStencilStateSize` and `CreateDepthStencilState`
      take the 0095 descriptor (depth bounds, front and back stencil
      masks);
    - `CalcPrivateRasterizerStateSize` and `CreateRasterizerState` take
      the 0102 descriptor (line rasterization mode);
    - `CalcPrivatePipelineStateSize` and `CreatePipelineState` take the
      0099 descriptor (mesh and amplification stages, view instancing,
      the 0095 depth-stencil state);
    - `CreateSampler` takes the 0096 descriptor (UINT border colours and
      non-normalized coordinates);
    - `CalcPrivateRootSignatureSize` and `CreateRootSignature` take the
      0100 descriptor;
    - `CalcPrivateHeapAndResourceSizes`, `CreateHeapAndResource` and
      `CheckResourceAllocationInfo` take the 0109 descriptor (sampler
      feedback mip region, castable formats, layouts).
  - 7 entries are new:
    - `CreateSamplerFeedbackUnorderedAccessView` (0075);
    - `CalcPrivateMeshShaderSize`, `CreateMeshShader` and
      `CreateAmplificationShader`;
    - `ImplicitShaderCacheControl` (0080);
    - `GetProgramIdentifier` and `GetWorkGraphMemoryRequirements` (0108).
- **3D command-list table, 0062 to 0108.** 8 entries are new:
  - `DispatchMesh` (0074);
  - `OmSetAlphaBlendFactor` (0092);
  - `Barrier` (0094, enhanced barriers);
  - `OmSetFrontAndBackStencilRef` (0095);
  - `RSSetDepthBias` and `IASetIndexBufferStripCutValue` (0099);
  - `SetProgram` and `DispatchGraph` (0108, work graphs).
- **Caps the runtime queries at 0110.** The type number follows each
  name.
  - Stock's answers:
    - `D3D12_OPTIONS` (1006) at the 124-byte 0089 size;
    - `SHADER` (1004) at the 64-byte 0084 size;
    - `OPTIONS_0090` (1077), `_0091` (1078), `_0093` (1079), `_0102`
      (1082), `_0109` (1087) and `_0110` (1088);
    - `OPTIONS1_0103` (1013);
    - `SM6_8_OPTIONS_0110` (1091);
    - `SHADER_MODELS` (1012), twice;
    - `3DPIPELINESUPPORT` (1007);
    - the caps FeMe already answers (GPUVA, MEMORY_ARCHITECTURE, the
      texture layouts, batched markers, queue priority and HW
      scheduling).
  - Stock fails two of them with E_UNEXPECTED, and the runtime tolerates
    both: `3DPIPELINESUPPORT1` (1074; the runtime falls back to
    `3DPIPELINESUPPORT`) and `OPTIONS_0098` (1080).
  - The runtime does not query `SAMPLER_FEEDBACK_0073` (1070), `WAVE_MMA`
    (1075) or `OPTIONS_0101` (1081).

**Shader-model findings.**
- Stock reports `HighestShaderModel` 6.8 and maximum feature level 12_1.
  - The SHADER_MODELS list in the source runs from 5.1 and 6.0 to 6.10
    (Adapter.cpp:4239-4267).
- Stock executes every SM 6.1 to 6.5 DXIL op:
  - `AttributeAtVertex` (137) and `ViewID` (138)
    (warp10\JIT\ShaderInstructions.cpp:5528-5529);
  - `Dot2AddHalf`, `Dot4AddI8Packed` and `Dot4AddU8Packed` (162-164,
    :5559-5561);
  - `WaveMatch`, `WaveMultiPrefixOp` and `WaveMultiPrefixBitCount`
    (165-167, :5564-5566);
  - the mesh ops (168-173, :5567-5572);
  - `WriteSamplerFeedback*` (174-177, :5573-5576);
  - `RayQuery` (178 and later, :5577 onward).
- It also reports:
  - native 16-bit ops, Int64 ops and doubles (Adapter.cpp:3271-3280);
  - wave ops, with public lane counts 4 to 4 and 256 total lanes in the
    installed binary (the source now says 128 maximum, Adapter.cpp:3277);
  - 64-bit atomics on typed resources, groupshared and the descriptor
    heap (Adapter.cpp:3281-3285).
- FeMe reports SM 6.0, with WaveOps, Int64, doubles, native 16-bit and
  minimum precision all 0.
  - FeMe's DXIL raising
    (`feme/lib/Transforms/DXIL/OpRaising.cpp:161-178`) covers the SM 6.0
    wave ops and the SM 6.4 dot ops (162-164). It has no entry for ops
    137, 138 or 165-177.
  - Mesh and task output wrappers exist for the Vulkan path
    (`feme/lib/Transforms/CPU/MeshOutputWrapper.cpp`,
    `TaskPayloadWrapper.cpp`, `feme/lib/Graphics/Mesh*.cpp`,
    `AmplificationDispatch.cpp`). No DXIL path reaches them.

**Stock versus FL 12_2.**
- The installed stock binary reports maximum feature level 12_1 (row
  H1). It falls short of the FL 12_2 table in three places:
  - VRS tier 1 rather than 2 (row C5);
  - 32 GPU virtual-address bits per resource rather than 40 (row G5);
  - no `3DPIPELINESUPPORT1` answer.
- The newer stock source already reports tier 2 VRS
  (Adapter.cpp:3758-3761), 40 bits on 64-bit builds
  (Libraries\PixelJIT10\public\PixelJit.h:2219) and 12_2 through
  `3DPIPELINESUPPORT1` (Adapter.cpp:4190-4220). FeMe matches the
  installed binary, because the reference controls run it. Rows C5, G5
  and H1 record the source's newer values so the rows can be revisited
  when the inbox WARP updates.

| ID | Stock WARP behavior (citation) | Status |
|---|---|---|
| A1 | Negotiate DDI 0110: `GetSupportedVersions` lists 0110 as the highest version, and the runtime creates the device at 0110 (Adapter.cpp:1451-1555) | Covered (slice 1, [W4 DDI migration](#w4-ddi-migration)). The three WARP package shims pin `D3D12DDI_SUPPORTED_0110`, so `getSupportedVersions` lists 0110 last. `os-routed-warp-compiler-owned-graphics-ddi-caps` reads the bootstrap audit and requires that the runtime created the device at `D3D12DDI_SUPPORTED_0110` (interface `0x000c0050`, build 110); the W0 prototype probe requires the same |
| A2 | Device core table at 0110, stock's 0109 table (Adapter.cpp:386-726): the 12 changed signatures and 7 new entries listed under the DDI findings | Covered (slice 1). FeMe fills `D3D12DDI_DEVICE_FUNCS_CORE_0109` (`WarpTables.cpp`, `WarpHeap.cpp` `populateWarpHeapDDIs`, `WarpTableEntries.def`). The resource entries that take `D3D12DDIARG_CREATERESOURCE_0109` translate it to the legacy descriptor: castable-format lists, sampler feedback and creation at a chosen virtual address return E_NOTIMPL, and the initial barrier layout maps to the matching legacy state, or to an internal any-state value for layouts that name no single state (buffers' undefined layout and the read layouts). The 0096 sampler descriptor's new flags are refused (A12). Mesh, amplification and sampler-feedback UAV entries refuse cleanly until E1 and F2; `GetProgramIdentifier` and `GetWorkGraphMemoryRequirements` refused until W6 E6 implemented them ([W6 E6 work graphs](#w6-e6-work-graphs)); `ImplicitShaderCacheControl` is null like stock. Tests: `feme-warp-table-tests`, `feme-warp-heap-tests` (0109 layout scenarios), `feme-warp-compiler-test --ddi` and every package probe |
| A3 | 3D command-list table at 0108, direct and bundle (Adapter.cpp:735-990): the 8 new entries listed under the DDI findings | Covered (slice 1). FeMe fills `_FUNCS_3D_0108` for direct lists and bundles. `DispatchMesh` and `Barrier`, which stock implements, record E_NOTIMPL and make Close fail without device removal until E3 and the enhanced-barrier rows implement them (`Barrier` since W6 slice 1); `SetProgram` and `DispatchGraph` did the same until W6 E6 implemented them. `OmSetFrontAndBackStencilRef` sets the reference when both faces match and records E_NOTIMPL otherwise (A8). `RSSetDepthBias` and `IASetIndexBufferStripCutValue` are no-ops; the runtime calls them while initializing every list, and they only affect pipelines with the dynamic flags, which creation refuses (A10). `OmSetAlphaBlendFactor` is null, like stock's entry |
| A4 | Command-queue table `_CORE_0001` with `UpdateTileMappings` and `CopyTileMappings` (CommandQueue.cpp:156-205) | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): `UpdateTileMappings` and `CopyTileMappings` in `_CORE_0001` on direct, compute and copy queues, ordered with each queue's work (`tiled-mappings`) |
| A5 | 0096 extended-features table, type 27 (32 bytes) | Covered (slice 1). `FillDDITable` returns the 32-byte type-27 `D3D12DDI_EXTENDED_FEATURES_FUNCS_0096` table and refuses the 0020 type-8 request with E_NOTIMPL (`feme-warp-table-tests`) |
| A6 | Every cap the runtime queries at 0110 (listed under the DDI findings): the 0089-sized `D3D12_OPTIONS` (Adapter.cpp:3702-3800), SHADER at 0084 (3268-3358), OPTIONS_0090 to _0110 (3377-3469), OPTIONS1_0103 (4130-4146), SM6_8_OPTIONS_0110 (4375) | Covered (slice 1). `getCaps` answers OPTIONS_0090, _0091, _0093, _0102, _0109, _0110, OPTIONS1_0103 and SM6_8_OPTIONS_0110 with FeMe's real values: zero for unimplemented features; 4000 sampler, 4000 static-sampler and 1,000,000 view descriptors (W2 a7); `SupportedSampleCountsWithNoOutputs` 1; `ExecuteIndirectTier` 1.0 (E4). Like stock, OPTIONS_0098, OPTIONS_0101, mis-sized options and a mis-sized 3DPIPELINESUPPORT1 return E_UNEXPECTED. `os-routed-warp-compiler-{owned,reference}-graphics-ddi-caps` checks 32 public answers against each driver's expected value, requires for the owned driver that the runtime queried each option and FeMe answered it, creates the largest reported sampler heap and checks that one more is refused, and creates a root signature 1.2. `-graphics-caps` stays green (42 options, 118 formats). The runtime queries SM6_8_OPTIONS_0110 only from SM 6.8 drivers, so no public probe reaches it. The runtime reports nine OPTIONS14 to 19 fields for every 0110 driver, whatever the driver says; they become rows A8 to A13. Matching stock on the rest stays with E, F and G10 |
| A7 | W1 to W3 behaviour unchanged at 0110 | Covered (slice 1). At 0110: `check-feme` 4641 passed, 0 failed; the native warp-compiler lit suite 24/24; the package filter `admission\|quota\|dispatch\|graphics` 126/126 with the new twins; the full package lit with only the three known shim-link failures; the W0 filter 11/11. The W0 probes' 0072 expectations changed deliberately ([W0 note](W0WindowsIntegrationProbe.md)) |
| A8 | Independent front and back stencil reference and masks: IndependentFrontAndBackStencilRefMaskSupported (OPTIONS14) and OmSetFrontAndBackStencilRef | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): separate front and back stencil references through `OMSetFrontAndBackStencilRef`, and separate back-face read and write masks from `DEPTH_STENCIL_DESC2`, match stock on D24S8 and D32S8X24 (`os-routed-warp-compiler-{owned,reference}-graphics-stencil-faces`) |
| A9 | Triangle fans: TriangleFanSupported (OPTIONS15) | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): list and indexed triangle fans draw like stock, with v[i+1] as the provoking vertex and stock's input-assembler statistics (`-graphics-triangle-fan`). Stock draws stray geometry for an indexed fan restarted by a cut index, so the fixture has no cut |
| A10 | Dynamic depth bias and index-buffer strip cut: DynamicDepthBiasSupported (OPTIONS16) and DynamicIndexBufferStripCutSupported (OPTIONS15) | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): `RSSetDepthBias` and `IASetIndexBufferStripCutValue`, including in bundles. As on stock, the PSO and the dynamic setter are last-writer-wins, even for a PSO without the dynamic flags (`-graphics-dynamic-state`) |
| A11 | Narrow quadrilateral lines and non-integral depth bias: NarrowQuadrilateralLinesSupported (OPTIONS19) | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): `QUADRILATERAL_NARROW` lines rasterize a 1-pixel-wide quad with no extension past the endpoints, and DepthBias is a float, as on stock (`-graphics-narrow-lines`) |
| A12 | Non-normalized-coordinate samplers and UINT border colors: NonNormalizedCoordinateSamplersSupported (OPTIONS17), sampler and static-sampler flags (W2 a2) | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): static samplers and sampler descriptors accept `NON_NORMALIZED_COORDINATES` and `UINT_BORDER_COLOR`, including the `OPAQUE_BLACK_UINT` and `OPAQUE_WHITE_UINT` static borders. The runtime refuses sampler flags below shader model 6.7, so the owned twin of `-graphics-sampler-flags` checks that clean refusal at FeMe's 6.5; the reference twin executes the cases, and the executor path is covered natively |
| A13 | MismatchingOutputDimensionsSupported, PointSamplingAddressesNeverRoundUp and AnisoFilterWithPointMipSupported (OPTIONS19) | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): mismatched output dimensions draw only within the extent every bound output shares, point sampling selects floor(float(u * W)), and anisotropic min/mag with a point mip filter (0x54) is accepted and rounds to the nearest mip, all as on stock (`-graphics-guarantees`) |
| B1 | `SHADER_MODELS` lists 6.1 to 6.5 (Adapter.cpp:4239-4267). The public `HighestShaderModel` is 6.8 | Covered (slice 2, [W4 shader model 6.5](#w4-shader-model-65)). FeMe lists 5.1 and 6.0 to 6.5 (`6_5_RELEASE_0071`); `-graphics-ddi-caps` expects public `HighestShaderModel` 6.5 against stock's 6.8. The SM 6.5 corpus aliases (`-graphics-pipeline-{corpus,bindings,topologies,cached-pso}-sm65`) pass on both drivers. 6.6 and later is W5/W6 |
| B2 | SM 6.1: `ViewID` (op 138, warp10\JIT\ShaderInstructions.cpp:5529) and barycentrics, `AttributeAtVertex` (op 137, :5528) with SV_Barycentrics, `BarycentricsSupported` (Adapter.cpp:3746) | Covered (slice 2). `-graphics-pipeline-sm61-view-id` (view 0, with view instancing disabled; full view instancing is C4) and `-sm61-barycentrics` (list and strip, perspective and `noperspective`, `GetAttributeAtVertex` in stock's assembly order). FeMe reports `BarycentricsSupported` = 1 like stock |
| B3 | SM 6.2: native 16-bit ops, `Native16BitOps` (Adapter.cpp:3280, 3311), and minimum precision 10 and 16 bit (3270) | Covered (slice 2). `-graphics-pipeline-sm62-native16`, `-sm62-min-precision` and `-sm62-denorm`. FeMe reports `Native16BitShaderOpsSupported` 1 and `MinPrecisionSupport` 3 like stock, computing minimum precision at 32 bits |
| B4 | SM 6.3: DXR library targets only | Covered by W5 (row A2): FeMe reports tier 1.1 and creates lib_6_3 ray-generation libraries like stock (`-graphics-pipeline-sm65-rays`). At SM 6.3 only DXR state objects consume library targets |
| B5 | SM 6.4: `Dot2AddHalf`, `Dot4AddI8Packed` and `Dot4AddU8Packed` (ops 162-164, ShaderInstructions.cpp:5559-5561) | Covered (slice 2). `-graphics-pipeline-sm64-dot`. SV_ShadingRate belongs to C5 |
| B6 | SM 6.5: `WaveMatch`, `WaveMultiPrefixOp` and `WaveMultiPrefixBitCount` (ops 165-167, ShaderInstructions.cpp:5564-5566) | Covered (slice 2). `-graphics-pipeline-sm65-wave-match`. The mesh ops are E2 (slice 5), `WriteSamplerFeedback*` are F3 (slice 6), and `RayQuery` is W5; `-sm65-refusals` checks that RayQuery and DXR libraries are refused without device removal |
| B7 | Wave ops, which FL 12_2 requires (`WaveOps`, Adapter.cpp:3275-3278): the installed binary reports 4 to 4 lanes and 256 total lanes | Covered (slice 2). FeMe reports `WaveOps` 1 with 4-lane waves and four lanes per logical processor in total, matching stock (`-graphics-caps`) |
| B8 | 64-bit integer ops, which FL 12_2 requires (`Int64Ops`, Adapter.cpp:3279), and double-precision ops (`Doubles`, 3271) | Covered (slice 2). `-graphics-pipeline-sm60-int64-double`; both caps match stock (`-graphics-caps`) |
| B9 | 64-bit atomics on typed resources, groupshared and the descriptor heap (Adapter.cpp:3281-3285; OPTIONS9 and OPTIONS11) | Covered in W6 slice 3 (row C3). These are SM 6.6 ops (W2 b7) |
| B10 | `DerivativesInMeshAndAmplificationShaders` (Adapter.cpp:3283) | Covered in W6 slice 3 (row C7) |
| C1 | Depth bounds: `OMSetDepthBounds` (CommandList.cpp:526-546), `DepthBoundsTestSupported` (Adapter.cpp:3739) and the 0095 depth-stencil state's `DepthBoundsTestEnable` | Covered (slice 3, [W4 raster features](#w4-raster-features)). FeMe reports `DepthBoundsTestSupported` 1 and tests the stored depth the way stock does, on D16, D24S8, D32 and D32S8, with stencil interaction, the [0, 1] defaults, NaN bounds, min > max, no DSV and bundles (`-graphics-pipeline-depth-bounds`) |
| C2 | Conservative rasterization tier 3 (Adapter.cpp:3717): overestimation, degenerate-triangle culling, and InnerCoverage (op 92, SV_InnerCoverage) from inner-coverage equations (warp10\HW\clipper.cpp:1417-1552, 2527) | Covered (slice 3). FeMe reports tier 3 and matches stock's coverage pixel for pixel in 38 cases at 1, 2, 4 and 8 samples: overestimation, tile-band trimming, culling, scissor, degenerate triangles (kept and back-facing) and the extrapolated depth. SV_InnerCoverage matches in 31 more, and a pipeline that reads it without conservative rasterization is refused like stock's (`-graphics-pipeline-conservative`) |
| C3 | Rasterizer-ordered views (`ROVs`, Adapter.cpp:3274, 3333) | Covered (slice 3). FeMe reports `ROVsSupported` 1, which needs feature level 11_1 (W4-D3), and shades each tile's primitives in order. An order-dependent read-modify-write passes for textures, raw and typed buffers in DXIL and DXBC (`-graphics-pipeline-rov`, `-stencil-ref`) |
| C4 | View instancing tier 1 (Adapter.cpp:3745): `SetViewInstanceMask` (CommandList.cpp:574-590), PSO view-instance locations and SV_ViewID (B2) | Covered (slice 3). FeMe reports tier 1; SV_ViewID reaches every stage, the view locations offset viewports and render-target slices, and the mask is queue state as in stock (`-graphics-pipeline-view-instancing`) |
| C5 | VRS: the installed binary reports tier 1 with `AdditionalShadingRatesSupported` 1, `PerPrimitiveShadingRateSupportedWithViewportIndexing` 0 and tile size 0. `RSSetShadingRate` with combiners (CommandList.cpp:4904-4935) feeds real coarse pixel shading in the pixel JIT (warp10\HW\pixelunit.cpp:455-463), clamped per sample count (warp10\HW\misc.cpp:142-190) | Covered for tier 1 (slice 3): FeMe reports tier 1 and `AdditionalShadingRatesSupported` 1 and shades coarsely like stock, with every rate, the sample-count clamps, ignored combiners and stock's coarse depth and coverage quirks (`-graphics-pipeline-vrs`). Stock does not support; FeMe matches for tier 2 (`RSSetShadingRateImage`, CommandList.cpp:4937-4955; SV_ShadingRate; the sum combiner), which FL 12_2 requires. The newer source reports tier 2 (Adapter.cpp:3758-3761) |
| D1 | Tiled resources tier 3: `gTiledResourcesTier` defaults to 5 (Libraries\Platform\win32\PlatformWin32.cpp:108, 575) and is limited to 3 below DDI 0117 (Adapter.cpp:3723-3733) | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): FeMe reports tier 3 and `-graphics-caps` requires it. Tiers 4 and 5 need DDI 0117 and 0126, above the runtime's 0110: stock does not support; FeMe matches |
| D2 | Reserved resources: `CreateHeapAndResource` with no heap, tile pools as heaps, and the standard tile shapes from the texture-layout caps (Adapter.cpp:3018, 3085-3129) | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): reserved buffers, 1D, 2D, arrays, mips, volumes and MSAA, with tiling, packed-mip info and allocation info equal to stock's (`tiled-resources`) |
| D3 | `UpdateTileMappings` and `CopyTileMappings` on every queue type (CommandQueue.cpp:156-205) | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): NULL, SKIP and REUSE_SINGLE_TILE ranges, box regions, aliasing, `CopyTileMappings` and heap lifetime (`tiled-mappings`) |
| D4 | `CopyTiles` in both directions between a tiled resource and a linear buffer (CommandList.cpp:981-1000) | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): both directions, boxes and null tiles; tiles copy verbatim like stock (`tiled-copy-tiles`) |
| D5 | Null and unmapped tiles read as zero through a shared zero page (warp10\HW\shaderunit.cpp:1761; Libraries\PixelJIT10\be\ProcessorGPFunctions.cpp:1311, 1500); `CheckAccessFullyMapped` (warp10\JIT\ShaderInstructions.cpp:4836); writes to null tiles are discarded | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): null tiles read zero and discard writes in copies and shaders (`tiled-shader`). Slice 7b ([W4 tile residency status](#w4-tile-residency-status)) makes `CheckAccessFullyMapped` and every status out-parameter report per-texel residency over stock's footprint for DXIL and DXBC (`os-routed-warp-compiler-{owned,reference}-graphics-tiled-residency`, `-tiled-residency-dxbc`) |
| D6 | Standard 64KB swizzle (`StandardSwizzle64KBSupported` 1, Device.cpp:8772-9051), `Deterministic64KBUndefinedSwizzle` (Adapter.cpp:3748), and the TILED support bit on 86 formats | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): the standard swizzle for 1D, 2D and 3D at every element size, stock's deterministic undefined swizzle, `WriteToSubresource`/`ReadFromSubresource`, the TILED bit on stock's 86 formats, and 64KB shares in both directions (`tiled-layout`, `tiled-swizzle`) |
| D7 | 64KB-aligned MSAA (`ReservedBufferPlacementSupported`, which is the public `MSAA64KBAlignedTextureSupported`, Adapter.cpp:3747) and MSAA reserved textures | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): `MSAA64KBAlignedTextureSupported` 1, 64KB-aligned MSAA allocation info, and reserved MSAA textures storing stock's layout (`tiled-msaa`) |
| D8 | Volume tiled resources (tier 3) and `SRVOnlyTiledResourceTier3` (Adapter.cpp:3749) | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): volume tiles and `SRVOnlyTiledResourceTier3` 1 (`tiled-resources`, `tiled-shader`) |
| D9 | MINIMUM and MAXIMUM reduction filters, which the runtime exposes only at tiled tier 2 or above (warp10\JIT\SamplerJIT.cpp:488-871) | Covered (slice 4, [W4 tiled resources](#w4-tiled-resources)): the runtime admits them at tier 3; reductions match stock (`tiled-shader`) |
| E1 | Mesh and amplification shaders: `CreateMeshShader` and `CreateAmplificationShader` (Device.cpp:9856-9910; DeviceDDITables12.cpp:3420-3421), AS/MS/PS PSOs through the 0099 PSO descriptor, `MeshShaderTier` 1 (Adapter.cpp:3764) | Covered (slice 5, ([W4 mesh and amplification shaders](#w4-mesh-and-amplification-shaders))): `-graphics-mesh-basic`, `-amplification` and `-library` create AS/MS/PS pipelines directly, from pipeline libraries and from cached blobs; `-graphics-caps` and `-graphics-ddi-caps` require tier 1 |
| E2 | The mesh DXIL ops `SetMeshOutputCounts`, `EmitIndices`, `GetMeshPayload`, `StoreVertexOutput`, `StorePrimitiveOutput` and `DispatchMesh` (ops 168-173, warp10\JIT\ShaderInstructions.cpp:5567-5572) | Covered (slice 5): DXIL raising lowers all six ops onto the existing mesh and task wrappers; `-graphics-mesh-basic` (triangle and line output, output order, maximum output), `-amplification` (payloads up to 16 KiB) and `-attributes` (per-primitive SV_PrimitiveID, RT array and viewport index, nointerpolation attributes, SV_ViewID) match stock |
| E3 | `DispatchMesh` (CommandList.cpp:2665-2690) within the mesh limits: 128 threads per group, 256 vertices and 256 primitives, the payload and output size limits, and the group-count limits | Covered (slice 5): `-graphics-mesh-limits` runs 65535 groups in each dimension and 2^22 in total, culling, empty output and out-of-range indices; the compiler refuses more than 128 threads or a payload over 16 KiB. As on stock, the driver applies no group-count limits of its own and a zero dimension draws nothing. The out-of-range index deviation is documented in the slice |
| E4 | `ExecuteIndirect` with DISPATCH_MESH arguments (CommandList.cpp:5272) and `ExecuteIndirectTier` 1.1 (Adapter.cpp:3457-3469) | Covered (slice 5): `-graphics-mesh-indirect` checks plain, count-buffer, INCREMENTING_CONSTANT, bundle and predicated mesh dispatch; FeMe reports tier 1.1 |
| E5 | PIPELINE_STATISTICS1: AS and MS invocations and MS primitives (Query.cpp:1125-1135; Context.cpp:8711); `MeshShaderPipelineStatsSupported` 1; `MSPrimitivesPipelineStatisticIncludesCulledPrimitives` FALSE (Adapter.cpp:3790) | Covered (slice 5): `-graphics-mesh-statistics` compares every PIPELINE_STATISTICS1 counter and the legacy query for plain, amplified, culled and empty mesh draws |
| E6 | `MeshShaderSupportsFullRangeRenderTargetArrayIndex` TRUE (Adapter.cpp:3775) | Covered (slice 5): FeMe reports TRUE, and `-graphics-mesh-attributes` routes per-primitive RT array indices to slice 1 |
| E7 | Per-primitive shading rate from mesh shaders and the VRS sum combiner: the installed binary reports 0 for both (OPTIONS10), although the source sets them (Adapter.cpp:3781-3789) | Stock does not support; FeMe matches |
| F1 | The SAMPLER_FEEDBACK_MIN_MIP_OPAQUE and MIP_REGION_USED_OPAQUE formats (warp10\Inc\FormatLib.h:215-216) report Support1 0x1020 and Support2 0x8000 (SAMPLER_FEEDBACK) | Covered (slice 6, ([W4 sampler feedback](#w4-sampler-feedback))): FeMe reports stock's support bits, one plane and one quality level at one sample (`-graphics-feedback-caps`); the owned format deviations are gone, so `-graphics-caps` requires stock's values |
| F2 | Feedback textures with a mip region through the 0109 resource descriptor, and `CreateSamplerFeedbackUnorderedAccessView` (Device.cpp:5879-5900) | Covered (slice 6): committed and placed maps with stock's mip-region validation, allocation sizes, footprints and refusals (`-graphics-feedback-resources`); the paired UAV binds the map in shaders (`-graphics-feedback-write`) |
| F3 | `WriteSamplerFeedback`, `-Bias`, `-Level` and `-Grad` (ops 174-177, warp10\JIT\ShaderInstructions.cpp:5573-5576, 12341-12370; warp10\JIT\SamplerJIT.cpp:3484) | Covered (slice 6): all four ops in compute, vertex and pixel shaders, for MinMip and MipRegionUsed maps, single and array; 52 cases match stock's maps exactly (`-graphics-feedback-write`) |
| F4 | Encode and decode resolves: `ResolveSubresourceRegion` with ENCODE_SAMPLER_FEEDBACK and DECODE_SAMPLER_FEEDBACK (CommandList.cpp:930-955, 3405-3420) | Covered (slice 6): decode and encode to and from R8_UINT textures and buffers, whole resources, single subresources, rectangles and offsets, byte for byte (`-graphics-feedback-resolve`); clears and copies of maps match stock (`-graphics-feedback-clear`) |
| F5 | `SamplerFeedbackTier` 1.0 (Adapter.cpp:3763), above FL 12_2's 0.9 | Covered (slice 6): FeMe reports 1.0 (100) like stock; feedback paired with reserved textures and placed-map layouts match stock (`-graphics-feedback-tiled`) |
| G1 | Resource binding tier 3, which FL 12_2 requires | Covered (W2 a-rows; W3 cleanup part A unbounded tables). Both drivers report 3. Rechecked at 0110 by A7 |
| G2 | Root signature 1.1 | Covered (W2). Both drivers report public highest version 1.2 |
| G3 | `WriteBufferImmediate` on 3D, compute and copy queues (Adapter.cpp:2926-2940) | Covered (W2 c6). Both drivers report public flags 0xf (direct, bundle, compute, copy), which meets FL 12_2 |
| G4 | Copy-queue timestamps (Adapter.cpp:3741) | Covered (W2 d4). Both drivers report 1 |
| G5 | GPU virtual-address bits: the installed binary reports 32 per resource and 47 per process (Adapter.cpp:4226) | Covered for 32 per resource, which FeMe also reports. Stock does not support; FeMe matches for FL 12_2's 40 per resource. The newer source uses 40 on 64-bit builds (Libraries\PixelJIT10\public\PixelJit.h:2219) |
| G6 | `TypedUAVLoadAdditionalFormats`, `CastingFullyTypedFormatSupported` and `UnalignedBlockTexturesSupported`, which FL 12_2 requires | Covered. Both drivers report 1 |
| G7 | Relaxed format casting (`RelaxedFormatCastingSupported`, OPTIONS_0090, Adapter.cpp:3377-3388): castable-format lists through the 0109 resource descriptor | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): FeMe reports `RelaxedFormatCastingSupported` 1, as stock does, and keeps the 0109 castable-format list. Views, render targets and depth targets may take any castable format, and block-compressed resources accept uncompressed UAV and RTV views with block-scaled extents. The runtime reports relaxed casting only alongside enhanced barriers, so until W6 row B1 the owned twin checked the clean refusal. Since W6 slice 1 both twins of `-graphics-castable-formats` run stock's BC1 block writes and castable render targets |
| G8 | `OutputMergerLogicOp` and `VPAndRTArrayIndexFromAnyShaderFeedingRasterizer`, which FL 12_2 requires | Covered (W3 A4, C9) |
| G9 | Cross-driver MS sharing: stock MS exports open in FeMe and FeMe's open in stock | Covered (slice 7, [W4 binding and misc caps](#w4-binding-and-misc-caps)): committed and shared multisample textures use stock's 2x2-quad layout and stock's private export info (storage layout 2), and shares open in both directions, including 64KB_UNDEFINED and arrays (`-graphics-msaa-share-to-owned` and `-to-reference`, four process routes) |
| G10 | Options reachable at 0110 that are not W4 features: enhanced barriers and the 0102 heap sizes, the other OPTIONS12 to 21 fields, `AlphaBlendFactorSupported`, R9G9B9E5 and A4B4G4R4, work graphs, `RecreateAtTier` | Deferred: W7. Slice 1 (A6) answers each with FeMe's real value (`-graphics-ddi-caps`). `AlphaBlendFactorSupported` and A4B4G4R4 already pass (W3 A3, W2 b5). The 0102 heap sizes stay at 4000/4000/1,000,000 against stock's 2,097,152 (W2 a7, W7). R9G9B9E5 render targets became public when slice 3 raised the reported feature level to 11_1 (C3), and they match stock. `RecreateAtTier` is 0 on both drivers. Enhanced barriers match stock since W6 slice 1 ([W6 enhanced barriers](#w6-enhanced-barriers)), shader models 6.6 to 6.8 since W6 slices 3 to 5, and work graphs since W6 E6 ([W6 E6 work graphs](#w6-e6-work-graphs)). Matching stock on the rest is W7 (W4-D1) |
| H1 | Feature-level reporting: the installed binary reports 12_1 through `3DPIPELINESUPPORT` (Adapter.cpp:4163-4183) and fails `3DPIPELINESUPPORT1` | Deferred: W7 (W4-D3). Stock does not support; FeMe matches for 12_2. The newer source reports 12_2 (Adapter.cpp:4190-4220) |
| H2 | DXR 1.1 (`RaytracingTier` 1.1 in the installed binary; the source says 1.2, Adapter.cpp:3756) and `RayQuery` | Covered by W5 ([W5 finite acceptance list](#w5-finite-acceptance-list-from-stock-warp)) |
| H3 | Machine-readable gap report | Covered (W4 caps, gap report and close). `feme/docs/WARPW4GapReport.json` lists each feature level 12_2 requirement, plus the inherited 12_0/12_1 ones (23 in all). Each entry gives the requirement, the minimum, the comparison, FeMe's value, stock's value, a status (meets, matches-stock-below-12_2, or deferred Wn) and the row. It also lists the status of every W4 row. `-graphics-gap-report` (owned and reference twins) regenerates the report from the live answers plus the other driver's recorded column and requires a byte match. A live cap that diverges from the JSON fails, and so does any requirement that is below 12_2 without matching stock or carrying a deferral. `FEME_GAP_REPORT_WRITE=<path>` writes the regenerated report. Deliberate break: changing FeMe's recorded shader model in the JSON failed both twins |
| H4 | Off-screen corpus with W4 features | Covered (slice 8, [W4 caps, gap report and close](#w4-caps-gap-report-and-close)). `os-routed-warp-compiler-{owned,reference}-graphics-corpus-w4` render 11 scenes and compare every output hash exactly with stock: mesh and amplification, VRS coarse shading, conservative rasterization with inner coverage, ROV order-dependent blending, depth bounds, tiled sampling with null tiles, conservative rasterization with VRS, per-sample depth under conservative MSAA, lines under VRS, stencil under coarse shading, and view instancing into an array render target. Sampler feedback is covered exactly by F3 and F4 |

Row IDs G10 to G14 are unused.

**Slice plan.** The slices are ordered by dependency:
1. **DDI migration** (A1-A7): negotiate 0110; fill the 0109 core, 0108
   command-list and 0096 extended-features tables; accept the new
   descriptors; and answer every 0110 cap honestly (W4-D1). Exit: A7,
   with W1 to W3 unchanged.
2. **SM 6.1-6.5 compiler ops** (B1-B8): ViewID, barycentrics, native
   16-bit and min precision, Int64 and doubles, the dot ops, WaveMatch
   and WaveMultiPrefix, and wave ops reported at stock's lane counts.
   Then report SM 6.5.
3. **Raster features** (C1-C5): depth bounds, conservative rasterization
   tier 3 with InnerCoverage, ROVs, view instancing and VRS tier 1.
4. **Tiled resources** (D1-D9): reserved resources, tile mappings,
   CopyTiles, null tiles, the 64KB swizzle and TILED bits, MSAA and
   volume tiles, and min/max reduction filters. Done
   ([W4 tiled resources](#w4-tiled-resources)).
5. **Mesh and amplification** (E1-E6): shaders, PSOs, DispatchMesh,
   indirect mesh dispatch and PIPELINE_STATISTICS1. Done
   ([W4 mesh and amplification shaders](#w4-mesh-and-amplification-shaders)).
6. **Sampler feedback** (F1-F5). Done
   ([W4 sampler feedback](#w4-sampler-feedback)).
7. **Binding and misc caps** (G7, G9): relaxed casting and cross-driver
   MS sharing; recheck G1 to G8. Done
   ([W4 binding and misc caps](#w4-binding-and-misc-caps)).
8. **Caps, gap report and close** (H3, H4): the generated gap report, the
   corpus extension and a final comparison of every W4 option with
   stock's. Done ([W4 caps, gap report and close](#w4-caps-gap-report-and-close)).

### W5 finite acceptance list (from stock WARP)

**W5 complete (2026-12-18).** Every row below is Covered. Slice 1
(acceleration-structure DDIs) covers A1, A4 and B1 to B14, and A3 for the
device and command-list entries it needs. Slice 2 (compute `RayQuery`)
covers F1 to F6, F7 for compute, and end-to-end hits for the B rows. Slice
3 (state objects and ray dispatch) covers A2, the rest of A3, C1 to C4, C8
to C10, D1 to D3, E1 to E8, G1 and G2. Slice 4 (local root arguments)
covers C5, slice 5 (indirect ray dispatch and limits) covers D4 and G3, and
slice 6 (collection dependencies and library functions) covers C6 and C7.
Slice 7 (graphics-stage queries and queries across group barriers)
completes F7. Slice 8 (caps, corpus, gap report and close) covers H1 to H4,
removes W5-D3's gate and reports tier 1.1 by default ([W5 acceleration
structures](#w5-acceleration-structures), [W5 inline ray
queries](#w5-inline-ray-queries), [W5 state objects and ray
dispatch](#w5-state-objects-and-ray-dispatch), [W5 caps, corpus, gap report
and close](#w5-caps-corpus-gap-report-and-close)). Slices 1 to 7 ran behind the gate; their rows
are unchanged without it.

Opened 2026-12-17 (autopilot). W5 is the DXR 1.1 milestone. It takes over
the DXR items that W4 (B4, H2) and W6 (W6-D1) deferred. Citations are
file:line in `src\warp\warp10\UMDriver`; those prefixed `JIT\` or `HW\` are
relative to `src\warp\warp10`, and those prefixed `Common\` are relative to
`src\Common`. DDI struct names are from `d3d12umddi.h` (Windows SDK
10.0.28000.0). The stock values are the installed binary's answers on the
inbox runtime at DDI 0110, the highest DDI the runtime negotiates (W4 DDI
findings). Each row is tested by an owned and a stock-reference probe twin
(`os-routed-warp-compiler-owned-*` and `-reference-*`) with an analytic
oracle, plus a deliberate-break check. The shared ray tracing engine and
its rules are in the ray tracing context (RT-D1 to RT-D4). W5 closes when
every row is Covered on the production service package.

**Decisions.**

- **W5-D1: the target is the installed stock binary, which reports tier
  1.1.** The current source sets `RaytracingTier` to TIER_1_2, or TIER_2_0
  under `DIRECT3D_RAYTRACING2` (Adapter.cpp:3753-3757). The first source
  (`f71dee5cb`, April 2024) set TIER_1_1. The change to 1.2 (`d5e891626`,
  January 2025) also added a runtime clamp that reports 1.2 drivers as 1.1
  to apps ("Switch to 1.2 once ready to ship it") while still sizing DDI
  structs from the driver's value. The current runtime source has no clamp
  (`Common\Inc\D3D12DDIVersionedShaderModel.cpp`:615-632, 689-695). The
  installed pair (d3d10warp 10.0.26100.9711, D3D12Core 10.0.26100.9549) is
  the 26100 branch and reports 1.1 to apps: either the binary predates
  `d5e891626` or the inbox runtime has the clamp. FeMe reports DDI TIER_1_1
  and so matches the installed answer either way. Opacity micromaps (tier
  1.2, the `_0110` OMM build type, flags and postbuild/copy paths) and
  shader execution reordering (`HitObject_*`, DXIL ops 262 and later,
  SM 6.9) are excluded: the installed stock does not expose them, and SM
  6.9 needs a DDI above FeMe's 0110 ceiling. They are reconsidered only if
  the installed stock starts to report them (RT-D4).
- **W5-D2: FeMe's execution model is its own.** Stock converts every ray
  stage to a pixel-JIT shader, runs waves of rays and buckets lanes by
  shader record (`HW\raytracing.cpp`:3318-3410). FeMe follows RT-D2
  instead: ray stages run at wave width 1, `TraceRay` and `CallShader` are
  runtime calls that recurse on the native stack bounded by the pipeline's
  `MaxTraceRecursionDepth` (at most 31), and inline `RayQuery` ops are
  per-lane scalar calls. The acceptance rows test observable results, not
  stock's internals. BVH layout, scratch use and serialized bytes are
  FeMe's own; only sizes and round trips are compared.
- **W5-D3: DXR was gated during development (removed at close).** Until
  W5 closed, `RaytracingTier` stayed NOT_SUPPORTED and the DXR DDIs kept
  refusing unless an experimental environment variable was set (RT-D3).
  Slice 8 removed the gate and the variable: FeMe always reports tier 1.1
  and fills every DXR DDI, like stock. No earlier milestone kept an opt-out.
- **W5-D4: stock commits hits below `TMin` on non-planar geometry.** A ray
  that starts on a triangle grid whose vertices are not coplanar (the
  corpus mirror after a refit, and the same grid built fresh) commits a hit
  on the grid at t of about 3e-7 or -0 on stock, below the ray's `TMin` of
  0.05. FeMe honors `TMin` and reports no hit, as the DXR spec requires.
  This is a stock bug; the corpus keeps its mirror on a flat grid, and the
  gap report lists it as an accepted deviation.

| ID | Stock WARP behavior (citation) | Status |
|---|---|---|
| A1 | `OPTIONS5.RaytracingTier` reports TIER_1_1 on the installed binary (W5-D1; Adapter.cpp:3753-3757; probe `WarpGraphicsCorpusProbe.cpp`:760-761 records stock 1.1). `OPTIONS5.RenderPassesTier` stays 0 (Adapter.cpp:3752; `GraphicsCapsOptions.inc`:24). FeMe reports DDI `D3D12DDI_RAYTRACING_TIER_1_1` (`d3d12umddi.h`:7703-7709) | Covered (slices 1 and 8): FeMe reports DDI TIER_1_1 and apps see 1.1 like stock (`-graphics-caps`, `-graphics-ddi-caps`, `-graphics-gap-report-w5`; stock answers DDI 0xb, so the DDI level carries 1.1 too). `RenderPassesTier` 0 matches stock |
| A2 | Shader model gating: the runtime refuses a tier above 1.0 without SM 6.5, and any tier without SM 6.3 (`Common\Inc\D3D12DDIVersionedShaderModel.cpp`:615-632, 673-688). With the tier reported, `lib_6_3` to `lib_6_8` DXIL libraries and the six ray shader kinds are accepted (W4 B4 deferral) and the `-graphics-pipeline-sm65-refusals` probes (`WarpGraphicsShaderModelProbe.cpp`:840-885) become acceptances | Covered (slice 3): `-graphics-sm65-rays` (formerly `sm65-refusals`) runs the W4 refusal fixtures, and FeMe accepts the compute `RayQuery` shader and the `lib_6_3` library like stock (owned and reference). The `rt-pipeline-*` modes run `lib_6_3`, `lib_6_5` and a PAQ-annotated `lib_6_7` library with all six ray shader kinds |
| A3 | DDI tables at 0110: the device table fills `CalcPrivateStateObjectSize`, `CreateStateObject`, `DestroyStateObject`, `GetRaytracingAccelerationStructurePrebuildInfo`, `CheckDriverMatchingIdentifier`, `GetShaderIdentifier`, `GetShaderStackSize`, `GetPipelineStackSize`, `SetPipelineStackSize`, `CalcPrivateAddToStateObjectSize` and `AddToStateObject` (DeviceDDITables12.cpp:4415-4425); the command-list and bundle tables fill `BuildRaytracingAccelerationStructure`, `EmitRaytracingAccelerationStructurePostbuildInfo`, `CopyRaytracingAccelerationStructure`, `SetPipelineState1` and `DispatchRays` (DeviceDDITables12.cpp:1335-1339) | Covered (slices 1 and 3): the device table fills every listed entry, and the direct, compute and bundle tables fill `SetPipelineState1` and `DispatchRays` (bundles still refuse the acceleration-structure entries, which the API does not allow there). `rt-pipeline-trace` and `rt-pipeline-objects` reach every entry on owned and stock |
| A4 | `CheckDriverMatchingIdentifier` for `D3D12DDI_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE`: unknown GUID gives UNRECOGNIZED, wrong version gives INCOMPATIBLE_VERSION, a match gives COMPATIBLE_WITH_DEVICE; other types give UNSUPPORTED_TYPE (Device.cpp:15955-15977). FeMe returned UNSUPPORTED_TYPE for all before W5 | Covered (slice 1): own identifier COMPATIBLE_WITH_DEVICE (0), another GUID UNRECOGNIZED (2), another version INCOMPATIBLE_VERSION (3), on owned and stock (`-graphics-rt-as-copy`) (`WarpTablesTests.cpp`) |
| B1 | `GetRaytracingAccelerationStructurePrebuildInfo` (`D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054`): result, scratch and update-scratch sizes for BLAS (from primitive and triangle counts) and TLAS (from instance count), for both `DescsLayout` values (Device.cpp:15896-15953), aligned to the 256-byte AS alignment (Device.cpp:18228, 18251). Sizes are FeMe's own (W5-D2) but must be nonzero, aligned and sufficient for every later row | Covered (slice 1; `-graphics-rt-as-build`). Oracle: nonzero sizes, and every later build, update and copy fits them. Stock's sizes are not 256-aligned and its update scratch is 0 even with ALLOW_UPDATE (triangle-quad BLAS 216/244/0, 1-instance TLAS 168/212/0, empty TLAS 16/24/0); FeMe aligns to 256 and asks 256 bytes of update scratch, which the oracle allows |
| B2 | BLAS triangle build (`D3D12DDIARG_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_0054`; CommandList.cpp:2490-2587; Context.cpp:13839-14140): index formats R16_UINT, R32_UINT and UNKNOWN (`HW\raytracing.cpp`:526-528); the 13 tier 1.1 vertex formats R32G32_FLOAT, R32G32B32_FLOAT, R16G16_FLOAT, R16G16B16A16_FLOAT, R16G16_SNORM, R16G16B16A16_SNORM, R16G16_UNORM, R16G16B16A16_UNORM, R10G10B10A2_UNORM, R8G8B8A8_UNORM, R8G8_UNORM, R8G8B8A8_SNORM and R8G8_SNORM (`HW\raytracing.cpp`:503-517); vertex stride; optional `Transform3x4` (`HW\raytracing.cpp`:297-316); geometry flags OPAQUE and NO_DUPLICATE_ANYHIT_INVOCATION | Covered (slice 1; `-graphics-rt-as-build`): all 13 vertex formats, the three index formats, a padded stride, `Transform3x4` and both geometry flags build on owned and stock with postbuild relationships; owned traversal of every format scene hits the right triangle (`-graphics-rt-as-traverse`). End to end (slice 2): `-graphics-rt-query-traverse` traces the same scenes with compute `RayQuery`, alternating root and table AS bindings and direct and compute lists, and gets the analytic hits on owned and stock |
| B3 | BLAS procedural build: AABB geometry with `AABBs.StrideInBytes` (`HW\raytracing.cpp`:552-617), with several AABB geometries per BLAS in `GeometryIndex` order (all geometries in one BLAS share a type) | Covered (slice 1): padded-stride AABBs and several AABB geometries build on both; owned traversal commits the procedural candidate. End to end (slice 2): `-graphics-rt-query-traverse` traces the same scenes with compute `RayQuery`, alternating root and table AS bindings and direct and compute lists, and gets the analytic hits on owned and stock |
| B4 | TLAS build from `D3D12_RAYTRACING_INSTANCE_DESC` with ARRAY and ARRAY_OF_POINTERS layouts (`HW\raytracing.cpp`:273-295): `Transform`, 24-bit `InstanceID`, 8-bit `InstanceMask`, 24-bit `InstanceContributionToHitGroupIndex` and the instance flags; a null `AccelerationStructure` makes the instance inactive (`HW\raytracing.cpp`:188-271) | Covered (slice 1): ARRAY and ARRAY_OF_POINTERS TLAS builds with IDs, masks, contributions, flags and a null BLAS on both; owned traversal checks instance ID, index and mask per layout. A NaN-transform instance builds on stock (168 bytes) and is inactive in FeMe's traversal. End to end (slice 2): `-graphics-rt-query-traverse` traces the same scenes with compute `RayQuery`, alternating root and table AS bindings and direct and compute lists, and gets the analytic hits on owned and stock |
| B5 | Build flags: ALLOW_UPDATE and PERFORM_UPDATE are honored, and an update refits the existing tree (Context.cpp:13839-14140); an update with a different source and destination clones first (Context.cpp:13960-13990). PREFER_FAST_TRACE, PREFER_FAST_BUILD, MINIMIZE_MEMORY and ALLOW_COMPACTION are accepted and change nothing observable | Covered (slice 1; `-graphics-rt-as-update`): in-place and cross-buffer BLAS and TLAS updates keep their postbuild sizes on both, the update source is unchanged, and owned traversal sees the refitted geometry; the other flags are accepted. End to end (slice 2): `-graphics-rt-query-traverse` traces the same scenes with compute `RayQuery`, alternating root and table AS bindings and direct and compute lists, and gets the analytic hits on owned and stock. Stock bug recorded: a BLAS updated into a different destination traces as empty on stock (cross-buffer TLAS updates trace correctly), so stock is held only to the in-place BLAS results there |
| B6 | Postbuild info requested inline in `BuildRaytracingAccelerationStructure` is written after the build completes (CommandList.cpp:2567-2586) | Covered (slice 1): inline postbuild info equals the separately emitted info on both |
| B7 | `EmitRaytracingAccelerationStructurePostbuildInfo` (CommandList.cpp:2589-2609; Context.cpp:14166) for COMPACTED_SIZE and CURRENT_SIZE: stock writes the full size for both, so compaction never shrinks (`HW\raytracing.cpp`:1221-1224). FeMe's compacted size must be at most its current size | Covered (slice 1): compacted == current on both (stock: also == the prebuild result size). Stock bug recorded: an empty TLAS reports current and compacted 0xFFFFFFF0 (a 32-bit wrap); the probe tolerates it on stock only |
| B8 | Postbuild TOOLS_VISUALIZATION: decoded size from header, geometry descs and triangle or AABB data for a BLAS, or header and instance descs for a TLAS (`HW\raytracing.cpp`:1250-1258, 1284-1310) | Covered (slice 1): the probe requires at least a header plus geometry or instance data. Stock answers 192 for the quad BLAS (FeMe 136) and 8 + 64n for an n-instance TLAS (FeMe matches) |
| B9 | Postbuild SERIALIZATION: `SerializedSizeInBytes` and `NumBottomLevelAccelerationStructurePointers` (the TLAS instance count; zero for a BLAS) (`HW\raytracing.cpp`:1237-1248, 1268-1282) | Covered (slice 1): pointer count is the TLAS instance count (0 for a BLAS) and the size covers the 56-byte header plus pointers on both. Stock: BLAS current + 56, TLAS current + 56 + 8n (empty TLAS 4294967336 from the B7 wrap) |
| B10 | `CopyRaytracingAccelerationStructure` CLONE and COMPACT (CommandList.cpp:2611-2628; Context.cpp:14203): stock treats them the same (`HW\raytracing.cpp`:1571-1578); traces against the copy match the source | Covered (slice 1; `-graphics-rt-as-copy`): clone and compact keep the source's postbuild answers on both; owned traversal of a compacted TLAS matches its source. End to end (slice 2): `-graphics-rt-query-traverse` traces the same scenes with compute `RayQuery`, alternating root and table AS bindings and direct and compute lists, and gets the analytic hits on owned and stock |
| B11 | Copy SERIALIZE and DESERIALIZE (`HW\raytracing.cpp`:1579, 1751): the serialized header carries the driver-matching identifier checked by A4 and the BLAS pointers, and deserializing to a new address and tracing gives the original results | Covered (slice 1): the header carries the identifier A4 accepts, the pointer list and sizes; deserialized structures report the source's postbuild sizes and reserialize to the same header on both; owned traversal of deserialized and pointer-retargeted copies matches. End to end (slice 2): `-graphics-rt-query-traverse` traces the same scenes with compute `RayQuery`, alternating root and table AS bindings and direct and compute lists, and gets the analytic hits on owned and stock |
| B12 | Copy VISUALIZATION_DECODE_FOR_TOOLS (`HW\raytracing.cpp`:1921): a BLAS decodes to R32G32B32_FLOAT triangles without an index buffer (`HW\raytracing.cpp`:2012-2014) and a TLAS decodes to instance descs | Covered (slice 1): a BLAS decodes to flags 1, six R32G32B32_FLOAT vertices, no index buffer and stride 12 on both; a TLAS decodes to its instance descs |
| B13 | Acceleration-structure SRVs: `CreateShaderResourceView` with the RAYTRACING_ACCELERATION_STRUCTURE dimension stores the GPU address (Device.cpp:2324, 2474-2484; ResourceViews.cpp:731, 774, 798, 964, 1095), and a root SRV binds the address directly | Covered (slice 1; `-graphics-rt-as-views`): AS SRVs (including a null location and a copied descriptor) and root SRVs on graphics and compute root signatures, on both. End to end (slice 2): `-graphics-rt-query-traverse` traces the same scenes with compute `RayQuery`, alternating root and table AS bindings and direct and compute lists, and gets the analytic hits on owned and stock |
| B14 | Resource state and barriers: buffers in the RAYTRACING_ACCELERATION_STRUCTURE state (CommandList.cpp:666), UAV barriers ordering build, copy, postbuild and trace, and the enhanced-barrier AS sync and access bits (Context.cpp:8608-8612). Builds on direct and compute queues | Covered (slice 1): UAV barriers and enhanced AS sync and access bits around builds, copies and postbuild, on direct and compute queues, on both. The runtime creates AS buffers without `D3D12DDI_RESOURCE_FLAG_0088_RAYTRACING_ACCELERATION_STRUCTURE` and with an unknown initial state, so FeMe marks a buffer as an AS on first AS use and never decays it |
| C1 | `CreateStateObject` and `DestroyStateObject` for RAYTRACING_PIPELINE and COLLECTION types (`D3D12DDIARG_CREATE_STATE_OBJECT_0054`; Device.cpp:15753-15895); destruction is deferred while the context is busy (Device.cpp:15863-15893) | Covered (slice 3; `-graphics-rt-pipeline-objects`): RAYTRACING_PIPELINE and COLLECTION objects create, dispatch and destroy on owned and stock. Recorded work retains the linked runtime pipeline, so destruction never waits; an `AddToStateObject` child keeps tracing after its parent is released |
| C2 | DXIL library subobjects with export lists and renames; ray generation, intersection, any-hit, closest-hit, miss and callable entry points are compiled, and other exports stay functions (DeviceFunctions.cpp:4889-5031) | Covered (slice 3): FeMe compiles each ray export of a library by ordinal (`FeMeWarpCompiledShaderInfo::Phase`, ABI 43) and applies export lists and renames (`RenamedHit` from `Hit`); helper functions stay functions; unknown and renamed-away names give null identifiers (`-graphics-rt-pipeline-objects`). Raising: `feme/test/Tools/dxil-raise-ray-library.hlsl`; compiler: `feme/test/Tools/warp-compiler-raytracing.hlsl` |
| C3 | Hit groups (`D3D12DDI_HIT_GROUP_DESC_0054`) of TRIANGLES and PROCEDURAL_PRIMITIVE type with any subset of closest-hit, any-hit and intersection imports (DeviceFunctions.cpp:5034-5061, 5774-5789) | Covered (slice 3; `-graphics-rt-pipeline-trace`): triangle groups with any-hit and closest-hit and with closest-hit only, and procedural groups with intersection, any-hit and closest-hit and without any-hit, on owned and stock |
| C4 | Shader config (payload and attribute sizes) and pipeline config (`MaxTraceRecursionDepth`) and pipeline config1 (`D3D12DDI_RAYTRACING_PIPELINE_CONFIG_0075` flags SKIP_TRIANGLES and SKIP_PROCEDURAL_PRIMITIVES, which apply to every `TraceRay`) (DeviceFunctions.cpp:5745-5760; `JIT\ShaderInstructions.cpp`:16155-16161) | Covered (slice 3): shader config and pipeline config in every object, and pipeline config1 SKIP_TRIANGLES and SKIP_PROCEDURAL_PRIMITIVES joining every `TraceRay`'s `RayFlags()` (`-graphics-rt-pipeline-objects`). FeMe passes the config1 skip flags to the shared executor (`RayPipeline::RayFlags`) |
| C5 | Global and local root signatures associated by subobject-to-exports and DXIL subobject-to-exports associations, which the runtime resolves into the export summary (DeviceFunctions.cpp:4976-4987); local root arguments read from each shader record (`HW\raytracing.cpp`:2950) | Covered (slices 3 and 4): global root signatures bind every export through the compute root signature. The UMD snapshots each local root signature named in the export summary, gives a hit group its own association or else its first shader's, and at execution binds every distinct shader record from the record's bytes at +32 (constants, root descriptors and descriptor tables in DXR layout) merged with the global bindings. `-graphics-rt-pipeline-objects` "objects local root signature" traces with local constants and a local root SRV on ray generation, miss and closest-hit records, two records of one hit group with different arguments, on direct and compute lists and bundles, on owned and stock |
| C6 | State object config flags ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS, ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS and ALLOW_STATE_OBJECT_ADDITIONS, and the node mask subobject (DeviceFunctions.cpp:5733-5743) | Covered (slices 3 and 6; `-graphics-rt-pipeline-objects`): ALLOW_STATE_OBJECT_ADDITIONS gates `AddToStateObject`; a collection with ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS holds a hit group whose closest and any-hit shaders a pipeline supplies, a collection with ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS supplies a shader to a pipeline hit group, and the pipeline carries node mask 1; both resolved hit groups trace, on owned and stock |
| C7 | Existing collections, whole or by export with renames, including collections with unresolved hit groups and functions that the pipeline resolves; pipeline config, shader config and flags combine with the collection's (DeviceFunctions.cpp:4772-4886) | Covered (slices 3 and 6; `-graphics-rt-pipeline-objects`, `warp-compiler-raytracing.hlsl`): collections imported whole and by export with a renamed hit group and combined configs; collection hit groups that the pipeline resolves (C6); a closest-hit shader that calls a function another library of the pipeline defines, or that a collection defines; and a collection whose shader calls a function defined only in the importing pipeline, which stock creates but whose import the runtime refuses with E_INVALIDARG. FeMe matches each answer |
| C8 | `CalcPrivateAddToStateObjectSize` and `AddToStateObject` (`D3D12DDIARG_ADD_TO_STATE_OBJECT_0072`; Device.cpp:15804-15861): the child inherits every export of the parent (DeviceFunctions.cpp:5704-5720), and parent and child can be used and destroyed independently | Covered (slice 3; `-graphics-rt-pipeline-objects`): the child inherits every parent export and adds its own, the parent does not see the child's, the parent's identifiers are unchanged in the child, and parent and child dispatch independently (the child also after the parent is released) on owned and stock |
| C9 | `GetShaderIdentifier` (DeviceFunctions.cpp:5860-5876): 32-byte identifiers for shaders and hit groups, unknown names give null, and an export's identifier is the same in collections, pipelines and `AddToStateObject` children. At dispatch an all-zero identifier is a no-op, and a malformed or wrong-kind identifier is reported and skipped (`HW\raytracing.cpp`:2885-2944) | Covered (slice 3): nonzero, distinct 32-byte identifiers, stable across queries; null for unknown names; all-zero hit, miss and ray generation records are no-ops (`-graphics-rt-pipeline-trace` "null * record"). FeMe identifiers are process-unique keys assigned when a library or hit group is added, so they are the same in collections, pipelines that import them (also under a rename) and `AddToStateObject` children; stock gives the same answers (measured: "identifier stability: collection to pipeline same, renamed import same") |
| C10 | Stack sizes: `GetShaderStackSize` returns 0 and `GetPipelineStackSize` returns the last `SetPipelineStackSize` value, starting at 0 (DeviceFunctions.cpp:5878-5895). FeMe matches these answers | Covered (slice 3; `-graphics-rt-pipeline-objects`): shader stack sizes are 0 for every export and hit group stage, the pipeline stack size starts at 0 and returns the last value set, on owned and stock |
| D1 | `SetPipelineState1` (CommandList.cpp:2630-2645; Context.cpp:2305) on direct and compute lists and bundles, with the global root signature bound through the compute root signature | Covered (slice 3; `-graphics-rt-pipeline-trace`): `SetPipelineState1` with the global root signature bound through `SetComputeRootSignature` on direct and compute lists and in bundles, on owned and stock |
| D2 | `DispatchRays` (`D3D12DDIARG_DISPATCH_RAYS_0054`; CommandList.cpp:2647-2660; Context.cpp:6671; `HW\raytracing.cpp`:2976-3065): 1D, 2D and 3D dimensions, the ray generation record and its local root arguments, on direct and compute lists and bundles | Covered (slice 3; `-graphics-rt-pipeline-trace`) for 1D, 2D and 3D launches (7x1x1, 4x3x1, 4x3x2) on direct and compute lists and bundles, on owned and stock; ray generation local root arguments are covered with C5 |
| D3 | Shader tables: miss, hit group and callable records at `StrideInBytes` (including stride 0) (`HW\raytracing.cpp`:3370-3395); the hit group index is `RayContributionToHitGroupIndex + MultiplierForGeometryContributionToHitGroupIndex * GeometryIndex + InstanceContributionToHitGroupIndex`; a record past `SizeInBytes` is skipped (`HW\raytracing.cpp`:3404-3410) | Covered (slice 3; `-graphics-rt-pipeline-trace`): miss, hit group and callable tables; the hit group index formula with ray contribution, multiplier 0 and 2 and instance contribution; strides 0, 64 and 128; on owned and stock |
| D4 | `ExecuteIndirect` with D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS (Device.cpp:10420; Context.cpp:6699, 9100, 9156, 9273, 10021; `HW\raytracing.cpp`:3001), with and without a count buffer | Covered (slice 5; `-graphics-rt-pipeline-trace` "pipeline indirect"): signatures ending in DISPATCH_RAYS, alone and after root constants, run three launches per call with no count buffer, a count of 2, a count of 0 and a count past the maximum, on direct and compute lists (and bundles without a count buffer or root arguments), on owned and stock. Stock's runtime fails a bundle's `Close` when its `ExecuteIndirect` takes a count buffer or a signature that changes root arguments |
| E1 | `TraceRay` (DXIL op 157; `JIT\ShaderInstructions.cpp`:5552, 16389) from ray generation, closest-hit and miss shaders: instance mask, miss index and every ray flag (FORCE_OPAQUE, FORCE_NON_OPAQUE, ACCEPT_FIRST_HIT_AND_END_SEARCH, SKIP_CLOSEST_HIT_SHADER, CULL_BACK_FACING and CULL_FRONT_FACING_TRIANGLES, CULL_OPAQUE, CULL_NON_OPAQUE, SKIP_TRIANGLES, SKIP_PROCEDURAL_PRIMITIVES) with the instance flags TRIANGLE_CULL_DISABLE, TRIANGLE_FRONT_COUNTERCLOCKWISE, FORCE_OPAQUE and FORCE_NON_OPAQUE (`JIT\RaytracingJIT.cpp`:142-224, 475-605, 863; `JIT\ShaderInstructions.cpp`:16328-16341) | Covered (slice 3; `-graphics-rt-pipeline-trace`): `TraceRay` from ray generation and closest-hit shaders with the instance mask, miss index and the ray flags FORCE_OPAQUE, FORCE_NON_OPAQUE, ACCEPT_FIRST_HIT_AND_END_SEARCH, SKIP_CLOSEST_HIT_SHADER, both facing culls, CULL_OPAQUE, CULL_NON_OPAQUE, SKIP_TRIANGLES and SKIP_PROCEDURAL_PRIMITIVES, on owned and stock; the instance flags are covered through `RayQuery` (F2) |
| E2 | Hit control: `ReportHit` (158) in intersection shaders with its t-range check and any-hit call, `IgnoreHit` (155) and `AcceptHitAndEndSearch` (156) in any-hit shaders (`JIT\ShaderInstructions.cpp`:16614, 16685, 16699), and closest-hit selection by nearest t | Covered (slice 3; `-graphics-rt-pipeline-trace`): an intersection shader reporting two hits out of order, with and without any-hit, `IgnoreHit` and `AcceptHitAndEndSearch` in triangle and procedural any-hit shaders, and nearest-t closest-hit selection, on owned and stock |
| E3 | `CallShader` (159; `JIT\ShaderInstructions.cpp`:5554, 16590) from ray generation, closest-hit, miss and callable shaders, with the callable parameter in and out | Covered (slice 3; `-graphics-rt-pipeline-trace`): `CallShader` from ray generation, closest-hit, miss and callable shaders with the parameter in and out, on owned and stock |
| E4 | Dispatch values `DispatchRaysIndex` (145) and `DispatchRaysDimensions` (146) (`JIT\ShaderInstructions.cpp`:16713) | Covered (slice 3; `-graphics-rt-pipeline-trace` launch cases) on owned and stock |
| E5 | Ray values `WorldRayOrigin`, `WorldRayDirection`, `ObjectRayOrigin`, `ObjectRayDirection`, `RayTMin`, `RayTCurrent` and `RayFlags` (144, 147-150, 153-154) in the stages the spec allows | Covered (slice 3; `-graphics-rt-pipeline-trace`): every ray value in closest-hit shaders and the world ray, `RayTMin`, `RayTCurrent` and `RayFlags` in miss shaders, with nonzero TMin and short TMax, on owned and stock |
| E6 | Hit values `InstanceIndex` (142), `InstanceID` (141), `PrimitiveIndex` (161), `GeometryIndex` (213), `HitKind` (143; `JIT\ShaderInstructions.cpp`:16797) and the triangle barycentrics attribute | Covered (slice 3; `-graphics-rt-pipeline-trace`): instance index and ID, primitive and geometry index (`lib_6_5`), hit kinds 0xFF and procedural kinds 7 and 9, triangle barycentrics and procedural attributes, on owned and stock |
| E7 | `ObjectToWorld` (151) and `WorldToObject` (152) (`JIT\ShaderInstructions.cpp`:16827), read as `ObjectToWorld3x4`, `ObjectToWorld4x3`, `WorldToObject3x4` and `WorldToObject4x3` | Covered (slice 3; `-graphics-rt-pipeline-trace`): all four transform reads for a scaled, translated instance and an identity instance, on owned and stock |
| E8 | SM 6.7 payload access qualifiers: stock applies them only on its SER path (`JIT\ShaderInstructions.cpp`:16395-16425) and otherwise passes the whole payload. FeMe accepts PAQ-annotated libraries and passes the whole payload, which gives the same results for conforming shaders | Covered (slice 3; `-graphics-rt-pipeline-trace` "Paq67LIB"): a PAQ-annotated `lib_6_7` library traces like the unannotated one on owned and stock; FeMe passes the whole payload. Raising: `feme/test/Tools/dxil-raise-ray-library.hlsl` (lib_6_7 RUN) |
| F1 | `AllocateRayQuery` (178) with template ray flags and `TraceRayInline` (179) (`JIT\ShaderInstructions.cpp`:5577, 6933, 16877) | Covered (slice 2): `-graphics-rt-query-fields` (`RayTracingQuery.hlsl` entries `TraceCS` and `TraceCullCS`) checks template flags CULL_NON_OPAQUE and SKIP_PROCEDURAL_PRIMITIVES joining the dynamic flags, the mask, and the TMin and TMax interval on owned and stock; `-graphics-rt-query-traverse` traces every B-row scene. Raising: `feme/test/Tools/dxil-raise-ray-query.hlsl` |
| F2 | `Proceed` (180), `Abort` (181) and `CandidateType` (185) (`JIT\ShaderInstructions.cpp`:16928, 17007), including procedural candidates and the ray flags of E1 | Covered (slice 2; `-graphics-rt-query-fields`): non-opaque triangle and procedural candidates, abort, cull back and front facing, cull opaque and non-opaque, skip triangles and procedural, accept first hit and the mask on owned and stock. Candidate order is unspecified: with FORCE_NON_OPAQUE on two stacked quads stock proposes both while FeMe proposes the nearer first and then drops the farther behind the committed t; the probe accepts 1 or 2 |
| F3 | `CommitNonOpaqueTriangleHit` (182) and `CommitProceduralPrimitiveHit` (183) (`JIT\ShaderInstructions.cpp`:17018) | Covered (slice 2; `-graphics-rt-query-fields`): committed triangle and procedural hits, and an uncommitted query that leaves status 0, on owned and stock |
| F4 | `CommittedStatus` (184) and the committed getters: transforms (188, 189), front face (192), barycentrics (194), t (200), instance index, instance ID, geometry and primitive index (207-210), object ray (211, 212) and instance contribution (215) | Covered (slice 2; `-graphics-rt-query-fields`): every committed getter against an analytic scaled and translated instance on owned and stock. Stock reports front face 0 for vertices that wind counterclockwise seen from the ray origin, as the DXR spec requires; the shared engine had this inverted and slice 2 fixed it (`feme/lib/RayTracing/Traversal.cpp`, `TraversalTest.cpp`) |
| F5 | Candidate getters: transforms (186, 187), procedural non-opaque (190), front face (191), barycentrics (193), triangle t (199), instance index, instance ID, geometry and primitive index (201-204), object ray (205, 206) and instance contribution (214) (`JIT\ShaderInstructions.cpp`:5577-5614) | Covered (slice 2; `-graphics-rt-query-fields`): every candidate getter for a non-opaque triangle and a procedural candidate (including a forced-opaque procedural) on owned and stock |
| F6 | Query values `RayFlags` (195), `WorldRayOrigin` (196), `WorldRayDirection` (197) and `RayTMin` (198) | Covered (slice 2; `-graphics-rt-query-fields`) on owned and stock |
| F7 | `RayQuery` in every stage that stock's shared op table allows: compute, pixel, vertex, mesh, amplification and the ray stages (`JIT\ShaderInstructions.cpp`:5577-5614) | Covered (slices 2 and 7): compute, with AS root SRVs and table SRVs on direct and compute lists (slice 2). Slice 7 adds a ray context to the vertex, fragment, mesh and task argument structs, so `RayLoweringPass` accepts queries in vertex, pixel, mesh and amplification shaders; each draw carries the UMD resolver's `RayQueryContext` to every stage. `-graphics-rt-query-fields` traces the opaque and non-opaque triangle cases from `TraceVS` (one point), `TracePS` (one pixel), `TraceMS` and `TraceAS` (with `EmptyMS`), and requires each record to equal the compute record word for word on owned and stock. Raising: `feme/test/Tools/dxil-raise-ray-query-graphics.hlsl` (vs, ps, ms and as 6.5). Unit: `RayTracingStageTest.VertexStageRunsInlineQueries`. Compute shaders with group barriers: the shared entry wrapper now routes functions whose allocas, such as query state, live across a barrier through barrier continuations, which keep allocas in per-wave storage (`RayTracingStageTest.QueriesAcrossGroupBarriers`, two waves of four lanes). Hull, domain and geometry shaders still diagnose inline queries; stock's op table excludes them. Deliberate break: dropping the draw's ray context crashes the owned twin |
| G1 | `MaxTraceRecursionDepth` up to 31 (Device.hpp:4874; DeviceFunctions.cpp:5748): recursion to the declared depth works. Stock does not enforce the depth; exceeding it is undefined, so FeMe's native-stack bound (W5-D2) is tested only up to the declared depth | Covered (slice 3; `-graphics-rt-pipeline-trace`): recursion to depths 2, 8 and 31 on owned and stock. FeMe links every pipeline with the API maximum of 31 and its native-stack budget, like stock, which does not enforce the declared depth |
| G2 | Payload and attribute sizes: attributes up to `D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES` (32), payloads up to the declared maximum; collections take the smaller of the declared limits (Device.hpp:4876-4877; DeviceFunctions.cpp:4880-4883) | Covered (slice 3; `-graphics-rt-pipeline-objects`): attribute size 32 is accepted and 36 refused, and a declared depth of 32 refused, on owned and stock with the device healthy; the 20-byte payload and 8-byte procedural attributes pass through every stage |
| G3 | Dispatch and scene limits: the largest `DispatchRays` the runtime allows (width times height times depth at most 2^30), 24-bit instance IDs and contributions, the 256-byte AS alignment and the 32-byte identifier and shader-record alignments | Covered (slice 5; `-graphics-rt-pipeline-trace`): a 2^30-ray launch (32768 x 32768) of an all-zero ray generation record runs nothing; instance ID and hit group contribution 0xFFFFFF trace through a TLAS placed 256 bytes into its buffer (InstanceID reads 0xFFFFFF); hit tables with 96- and 128-byte strides index correctly; on owned and stock. Past the limit stock's release runtime accepts a 2^31-ray launch (an all-zero ray generation record runs nothing), while FeMe fails the dispatch and removes the device; the API calls such launches invalid, so FeMe keeps its bound |
| H1 | Caps match stock with no W5-owned deviations: the W6 F1 deviation for `OPTIONS5.RaytracingTier` (`WarpGraphicsCorpusProbe.cpp`:760-761, 1157-1158) is removed | Covered (slice 8): the caps probe no longer accepts W5 as a deviation owner; `RaytracingTier` matches stock in `-graphics-caps` (51 options, 118 formats) and `-graphics-ddi-caps` (37 answers), and the W4 and W6 gap reports record it as met. Deliberate break: reporting NOT_SUPPORTED again fails both caps twins |
| H2 | W5 corpus scenes with owned and stock-reference twins: triangle and procedural BLAS, multi-instance TLAS, any-hit alpha test, callable shaders, recursion, refit, compaction and serialization round trips, and `RayQuery` in compute and pixel shaders | Covered (slice 8; `-graphics-rt-corpus`): seven renders of `RayTracingCorpus.hlsl` match stock golden hashes on owned and stock (see [W5 caps, corpus, gap report and close](#w5-caps-corpus-gap-report-and-close)) |
| H3 | Generated W5 gap report `feme/docs/WARPW5GapReport.json` with no open rows | Covered (slice 8; `-graphics-gap-report-w5`): every row covered, the W5 capabilities match stock, and the accepted deviations are listed |
| H4 | Close: W5-D3's default flips on, the W4 H2 and W6-D1 deferrals point here as Covered, and the milestone and exit rows are updated | Covered (slice 8): the gate is removed, W4 B4 and H2 and the W6 DXR deferral read Covered by W5, and the milestone table marks W5 Complete |

**Slice plan.**

1. **Exposure, plumbing and acceleration structures** (A1, A3, A4, B1 to
   B14): done as slice 1 except C1 and the pipeline entries of A3.
2. **`RayQuery`** (F1 to F7), which turns B2 to B13's white-box traversal
   into end-to-end hits.
3. **State objects, dispatch and ray shaders** (A2, A3, C1 to C10, D1 to
   D3, E1 to E8, G1, G2): done; slice 4 adds C5's local root arguments
   and slice 6 C6 and C7's collection dependencies and library functions.
4. **Indirect dispatch, limits and graphics queries** (D4, G3, F7): D4 and
   G3 are done (slice 5), F7 in slice 7.
5. **Caps, corpus, gap report and close** (A1, A2, H1 to H4): done as
   slice 8.

### W5 acceleration structures

Slice 1 (D3D track) implements the acceleration-structure DDIs behind
W5-D3's gate. The blob is the shared FeMeRayTracing engine's
(`feme/include/feme/RayTracing`), written at the destination GPU address;
the owned compiler DLL exports a C bridge (`WarpRayTracing.cpp`,
`WarpRayTracingABI.h`) and the UMD (`WarpTables.cpp`) records builds,
postbuild emits and copies, then executes them on the queue timeline like
copies. GPU addresses resolve through the UMD's buffer machinery, which
also implements the engine's address resolver for BLAS pointers, and the
engine validates every blob it reads. Scratch, staging and pointer arrays
are reserved through W2's bounded admission; failures are clean
refusals.

Tests (owned and stock-reference twins under the package lit):
`-graphics-rt-as-build`, `-graphics-rt-as-update`, `-graphics-rt-as-copy`,
`-graphics-rt-as-views` and, until the close removed the gate,
`-graphics-caps-rt` and `-graphics-ddi-caps-rt`, plus owned-only
`-graphics-rt-as-traverse`, which reads the built bytes back and traverses
them with the engine's `RayQuery`. Prebuild sizes are implementation
specific, so the oracles are relationships: prebuild sizes fit every
build, compacted <= current <= prebuild, inline and emitted postbuild
agree, updates and copies keep the postbuild answers, serialized headers
carry the identifier, sizes and instance-count pointers, deserialized
structures answer like their sources, and the driver-matching and
visualization answers above. Deliberate breaks caught: compacted size
+256, a flipped identifier byte, an extra serialized pointer, a short
visualization size, skipped inline postbuild, and the gate forced on
(the ungated caps probes fail).

Empirical stock findings: prebuild sizes are unaligned and independent
of vertex data, update scratch is 0, compacted == current == the prebuild
result, and DDI caps already report tier 1.1 (0xb). Stock wraps an empty
TLAS's size to 0xFFFFFFF0. A NaN-transform instance builds. The probe found one FeMe-only rule: copy-descriptor
sources must be in a CPU-only heap, which stock does not enforce.

### W5 inline ray queries

Slice 2 compiles SM 6.5 `RayQuery` in compute shaders behind W5-D3's
gate. `OpRaisingPass` raises DXIL ops 178 to 215 to the canonical
`feme.ray.query.*` calls (the mapping table in FeMeCPUDesign.md "Ray
tracing") and raises a `RaytracingAccelerationStructure` SRV to a
`dx.RawBuffer` handle of the named element `feme.dx.RTAccelerationStructure`
(one 8-byte GPU address). Root binding planning marks such a binding
`BufferKind` 3, and the UMD (`WarpTables.cpp`) binds a root SRV or an AS
table SRV as an 8-byte inline buffer holding the address. The compiler ABI
is version 42: the dispatch descriptor carries a ray resolver callback
(`WarpShaderCompilerABI.h`), which the owned runtime wraps as the engine's
address resolver (`WarpRayResolver.h`) and passes to the engine's
`RayQueryContext` for every compute dispatch. `RayLoweringPass` then
lowers the queries to per-lane runtime calls. Unused
`llvm.dx.resource.casthandle` bridges on AS handles are erased after
raising, because resource lowering refuses a function with any handle
use it does not recognize.

Tests: `-graphics-rt-query-traverse` (owned and stock) traces every slice
1 scene with `RayQuery`, alternating root and table bindings and direct
and compute lists; `-graphics-rt-query-fields` (owned and stock) checks
every query getter, flag, commit and abort against an analytic scene; the
raising test `feme/test/Tools/dxil-raise-ray-query.hlsl` checks the op
mapping. Deliberate breaks caught: committed `ObjectToWorld` raised as
`WorldToObject` (both the raising test and `-graphics-rt-query-fields`
fail), and the engine's original inverted front face (`-graphics-rt-query-fields`
fails on front face and both facing culls; stock agreed with the oracle).

Shared-engine change: `feme/lib/RayTracing/Traversal.cpp` reported front
facing for counterclockwise winding seen from the ray origin; DXR and
stock make clockwise the front face. The fix flips the facing rule, and
`TraversalTest.cpp` and `RayTracingStageTest.cpp` now expect the spec's
answers.

Empirical stock findings: a null AS descriptor in a table removes the
device on stock (FeMe traces nothing, owned-only check); with
FORCE_NON_OPAQUE stock proposes every overlapping candidate, while FeMe
skips candidates behind the committed t; a BLAS updated into a different
destination traces as empty on stock.

Slice 7 (row F7) extends inline queries to graphics stages and to compute
shaders with group barriers. These shared-code changes:

- `FemeVertexArgs`, `FemeMeshArgs` and `FemeTaskArgs` take a `RayContext`
  from a reserved pointer, and `FemeFragmentArgs` appends one
  (`RuntimeABI.h`, `StageArgsLayout.h`).
- The vertex and fragment wrappers bind it, and the entry wrapper loads it
  for mesh and task stages. `RayLoweringPass` accepts vertex, pixel, mesh
  and amplification shaders.
- The graphics executor forwards `DispatchResources::RayContext` to every
  stage.
- `splitAtGroupSyncBarriers` sends a multi-wave function to barrier
  continuations when an entry alloca defined before the first barrier is
  used after it. The linear region-outlining path spilled only the
  alloca's address, and the storage died with the region frame. The
  continuation path keeps such allocas in per-wave storage.

The owned runtime gives each draw the UMD resolver's `RayQueryContext`
(`FeMeWarpDrawGraphics`). The compiler ABI is unchanged, because each
stage's dispatch descriptor already carried the resolver.

Tests:

- `-graphics-rt-query-fields` traces from `TraceVS`, `TracePS`, `TraceMS`
  and `TraceAS`. Each record must equal the compute record.
- `dxil-raise-ray-query-graphics.hlsl` raises each stage.
- `RayTracingStageTest` runs queries in a vertex stage and across group
  barriers in two waves.

Deliberate breaks:

- Without the draw's context, the owned twin crashes.
- Without the continuation routing, the barrier unit test reads zeros.

### W5 state objects and ray dispatch

Slice 3 implements DXR 1.0 state objects and `DispatchRays` behind W5-D3's
gate. The compiler accepts DXIL libraries (program kind 6) only with the
gate: `MetadataRaisingPass` rewrites each ray entry's payload, attribute
and callable parameters into `feme.ray.incoming` calls and names the entry
by its unmangled export, `OpRaisingPass` raises `CreateHandleForLib` (and
SM 6.6 `AnnotateHandle` on it) through the library's resource globals, and
`FeMeWarpCompiledShaderInfo::Phase` selects one ray export by ordinal
(ABI 43 also returns the export count and name). The UMD compiles every
export of each `DXIL_LIBRARY` subobject, applies export lists and renames,
builds hit groups, merges collections, parents and configs, and links a
pipeline's general shaders and hit groups with `FeMeWarpCreateRayPipeline`.
That object acts as a compute pipeline for root validation, binding
requirements (the union of its exports', which must agree), retention and
dispatch, so `SetPipelineState1` binds it like a compute PSO and
`DispatchRays` records a compute-style command carrying host views of the
four shader tables. The runtime prepares each export's bindings, maps
record identifiers to groups and runs the shared executor
(`feme::raytracing::dispatchRays`), which gives each stage its own
bindings (`RayShaderGroup::*Resources`) and adds the config1 skip flags to
every trace (`RayPipeline::RayFlags`).

An identifier's first eight bytes are a process-unique key assigned when
the library export or hit group is first added, so imports, renames and
`AddToStateObject` children keep it; the next four bytes are `FeMe` and the
rest are zero. An all-zero record identifier is a no-op, as on stock
(the executor also treats a null ray generation record as an empty
launch). Stack sizes follow stock (C10).

Local root arguments (C5, slice 4, compiler ABI 44): the UMD computes each
root signature's DXR record layout (constants 4-byte aligned, root
descriptors and tables 8-byte aligned) and snapshots the local root
signatures named in the export summary; a hit group uses its own
association or else its first imported shader's. `FeMeWarpRayGroupDesc::LocalArguments`
marks the groups that read records. At execution the UMD walks the four
shader tables, binds every distinct record once (local bindings read from
the record bytes, merged with the global bindings) and passes the record
addresses in `FeMeWarpDispatchRaysDesc::RecordBindings`. The runtime links a
group per bound record and fails the dispatch if a local-argument group is
reached through a record it was not given.

Library functions (C6, C7, slice 6): a DXIL library can call functions that
another library defines. Each state object keeps copies of its libraries,
its collections' and its parent's, and the UMD compiles each library export
with the others appended to the program buffer. When the library declares
external functions, the compiler imports the following libraries in turn
and links only the needed definitions with `llvm::Linker::LinkOnlyNeeded`
(after dropping their named metadata, so their entries and resources stay
out). In a collection that allows local dependencies on external
definitions, an export that fails to compile is left out instead of
failing the collection, as stock creates such a collection; the runtime
refuses a pipeline that imports it.

`ExecuteIndirect` with a DISPATCH_RAYS signature (D4, slice 5) records an
indirect ray dispatch that keeps the pipeline's local root signatures; at
execution each command applies its root constants and descriptors, reads its
`D3D12_DISPATCH_RAYS_DESC` from the argument buffer and runs like a direct
`DispatchRays`. Indirect commands carry no barriers, so tests check only
records that one command writes.

Tests: `-graphics-rt-pipeline-trace` and `-graphics-rt-pipeline-objects`
(owned and stock) run `RayTracingPipeline.hlsl` at `lib_6_3`, `lib_6_5`
and PAQ-annotated `lib_6_7` against the query-fields scene;
`-graphics-sm65-rays` (owned and stock) shows the acceptances;
`feme/test/Tools/dxil-raise-ray-library.hlsl` checks library raising and
`feme/test/Tools/warp-compiler-raytracing.hlsl` links and dispatches a
library through the compiler ABI with and without the gate.

Empirical stock findings: identifiers are the same for a collection's
export in the collection, a pipeline that imports it and a renamed
import; the runtime and stock accept a 32-byte attribute size and refuse
36 and a recursion depth of 32. Stock links functions across the libraries
of one pipeline and from a collection that defines them (with
ALLOW_EXTERNAL_DEPENDENCIES_ON_LOCAL_DEFINITIONS); it creates a collection
whose shader calls an undefined function (with
ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS), but the runtime refuses
a pipeline that imports it and defines the function (E_INVALIDARG).

### W5 caps, corpus, gap report and close

W5 slice 8 closes rows H1 to H4 of the
[W5 finite acceptance list](#w5-finite-acceptance-list-from-stock-warp)
and removes W5-D3's development gate. Every row now names its test.

**Gate removal (H4).** No earlier milestone kept an opt-out, so the
`FEME_WARP_EXPERIMENTAL_RAYTRACING` variable is gone rather than inverted:
- the UMD always reports DDI `D3D12DDI_RAYTRACING_TIER_1_1` and fills
  every DXR device and command-list entry (`WarpTables.cpp`), and accepts
  DISPATCH_RAYS command signatures;
- the compiler always admits ray libraries and `RayQuery`
  (`WarpShaderCompiler.cpp`), and the bootstrap stub's caps answer the
  tier unconditionally (`BootstrapStub.cpp`);
- the harness no longer sets it for `rt-*` modes, and the `caps-rt`,
  `ddi-caps-rt` and `sm65-rays-rt` modes are folded into `caps`,
  `ddi-caps` and `sm65-rays` (formerly `sm65-refusals`, which now requires
  both drivers to accept the W4 refusal fixtures);
- `feme/test/Tools/warp-compiler-raytracing.hlsl` no longer has an ungated
  RUN line.

**Caps audit (H1).** W5 is no longer an accepted deviation owner, so
`-graphics-caps` and `-graphics-ddi-caps` fail if any answer still names
it. `OPTIONS5.RaytracingTier` matches stock (1.1, DDI 0xb) in both.
`-graphics-caps` matches stock on 51 options and 118 formats (2 OPTIONS13
fields deferred to W7), and `-graphics-ddi-caps` matches 37 answers with
8 owned deviations, all W7 or E6. The W4 report's `RaytracingTier`
requirement now "meets" and its B4 and H2 rows read "covered (W5)"; the
W6 report lists `RaytracingTier` as `matches-stock`.

**Gap report (H3).** `feme/docs/WARPW5GapReport.json` follows the W6
report. It lists the W5 capabilities (`RaytracingTier`,
`RenderPassesTier`, `HighestShaderModel`), each `matches-stock`, every W5
row as covered, and the accepted deviations from stock:
- prebuild sizes and update scratch, and the tools-visualization size of a
  BLAS, are FeMe's own (B1, B8; W5-D2);
- stock bugs: a cross-buffer BLAS update traces as empty (B5), an empty
  TLAS reports wrapped sizes (B7, B9), and a ray that starts on non-planar
  geometry commits a hit below `TMin` (W5-D4);
- invalid usage where FeMe stays stricter or keeps the device: a null AS
  descriptor (stock removes the device), `CopyDescriptors` from a
  shader-visible heap, and a `DispatchRays` above 2^30 rays (stock
  accepts it; FeMe fails it and removes the device) (B13, G3);
- a collection that calls a function only the importing pipeline defines,
  where FeMe matches each runtime answer (C7);
- candidate order under FORCE_NON_OPAQUE, which the spec leaves
  unspecified (F2);
- opacity micromaps and shader execution reordering, which the installed
  stock does not expose (W5-D1), and FeMe's own execution model and BVH
  (W5-D2).

`os-routed-warp-compiler-{owned,reference}-graphics-gap-report-w5`
regenerate the report and require a byte match (set
`FEME_GAP_REPORT_WRITE` to regenerate). They fail on a live answer that
differs from the JSON, a W5 capability that does not match stock, and a
row that is not covered.

**Corpus (H2).** `-graphics-rt-corpus` (`RayTracingCorpus.hlsl`, shader
model 6.5) renders one 40 x 30 scene and hashes each image against a hash
captured from stock. The scene is a TLAS of four instances:
- two instances (one rotated and scaled) of a BLAS of an opaque 2 x 2
  triangle grid and a non-opaque quad that an any-hit shader cuts into
  stripes (alpha test);
- a procedural BLAS of three AABBs with an intersection shader that
  reports the inscribed spheres;
- the grid scaled into a mirror floor whose closest-hit shader traces a
  reflection ray (recursion depth 2).

A miss shader calls a sky callable shader.

Each pixel stores its kind (sky, triangle, alpha-tested, sphere, mirror)
and quantized IDs, barycentrics and normals. The renders are:
- a `lib_6_5` pipeline through `DispatchRays`;
- the same camera with inline `RayQuery` in a compute shader and in a
  pixel shader, which run the alpha and sphere tests on the candidates and
  follow the mirror with a second query;
- the pipeline over a TLAS of compacted BLASes that is then compacted;
- the pipeline over deserialized BLASes and a deserialized TLAS whose
  pointer list is retargeted to them;
- the pipeline over an updatable copy, then after in-place refits that
  lift half of the grid's vertices and move the second grid instance.

The first six renders must equal one golden and the refit another, so the
pipeline, the compute and pixel queries and every structure copy agree
with each other as well as with stock. Each image must also contain at
least four pixels of every kind and 64 distinct values, so an empty frame
cannot pass.

**Findings.**
- **Nested divergent diamonds in a loop (FeMe bug, fixed).** DXC rotates
  `while (Q.Proceed())` into a do-while whose header opens a nested
  if/else with stores before the exit test. The CPU linearizer admitted a
  divergent diamond in a uniform pass-through region only when every
  other block ended in an unconditional branch, so the nested diamond
  failed, and QueryCS did not compile. It now admits any block of the
  cycle without invocation-mask ops and flattens enclosing diamonds first
  (dominator-tree order). Covered by
  `feme/test/Tools/feme-run/HLSL/divergent-do-while-nested-diamond.hlsl`
  (DXC-compiled, wave sizes 4 to 32) and the query renders.
- **`CommittedRayT` before a commit (FeMe bug, fixed).** The shared
  engine's `RayQuery::initialize` left the committed t at 0, so the
  sphere test, which compares a candidate's t with `CommittedRayT()`,
  rejected every sphere until something was committed. The DXR spec says
  `CommittedRayT` is the ray's `TMax` until a commit. Covered by
  `TraversalTest.ProceduralCandidatesAndCommit` and the query renders.
- **Fast-math reassociation (corpus adjusted).** DXC's default fast-math
  flags let the library and the compute compiles reassociate the camera
  math differently, which moved edge pixels between the pipeline and the
  query renders. The fixtures are now compiled with `-Gis`
  (`graphics_pipeline_<mode>_flags` in the fixture CMake).
- **Shared-edge ties (corpus adjusted).** One camera ray landed on the
  diagonal two grid triangles share, where which triangle is hit is
  implementation-defined. The camera is moved off center, and the
  reflection ray's `TMin` is raised to 0.05.
- **Hits below `TMin` on non-planar geometry (stock bug, W5-D4).** After
  the refit lifts half of the grid's vertices, stock commits the
  reflection ray's hit on the grid it starts from at t of about 3e-7,
  below its `TMin` of 0.05, for refits and fresh builds alike. FeMe
  reports no hit. The mirror instance keeps the flat grid; the rest of the
  scene still refits.

**Deliberate breaks** (each failed as expected and was reverted):
- reporting `RaytracingTier` NOT_SUPPORTED again failed both `caps` and
  `ddi-caps` owned twins;
- marking H2 as a gap in the W5 JSON failed both `gap-report-w5` twins;
- changing the scene golden failed both `rt-corpus` twins;
- reverting the linearizer change failed
  `divergent-do-while-nested-diamond.hlsl`;
- reverting the `CommittedRayT` fix failed
  `TraversalTest.ProceduralCandidatesAndCommit` and the owned
  `rt-corpus` twin.

Results:
- the package lit filter
  `graphics-(caps|ddi-caps|gap-report|corpus|rt-|sm65)` passes 45/45, with
  no ray tracing variable set;
- the full package lit passes 11377 of 11383 tests; the only failures are the known private-ordinal, public-exports and reference-forwarding interception tests, `os-routed-warp-compiler-owned-service-compiler-admission` (which also fails on the merged base without the W5 close changes) and the two stride-2048 timeouts;
- warp-compiler lit passes 25 of 25 tests (27 including the new divergent linearizer test);
- check-feme passes 4712 tests with 11 unsupported and no failures;
- `FeMeRayTracingTests` passes 40/40.

Every W5 row is Covered.

### W6 finite acceptance list (from stock WARP)

**W6 complete (2026-12-17; E6 2026-12-19).** Every row below is Covered. Slices 1 to 6 cover enhanced barriers, DXGI presentation, shader models 6.6 to 6.8 without DXR, the W6 gap report (`feme/docs/WARPW6GapReport.json`) and an off-screen W6 corpus that matches stock exactly, with owned and stock-reference controls on the production service package ([W6 caps, corpus, gap report and close](#w6-caps-corpus-gap-report-and-close)). Deferrals and their milestones:

- After W5: work graphs (E6, W6-D2). Closed 2026-12-19 against the [W6 E6 finite work-graph acceptance list](#w6-e6-finite-work-graph-acceptance-list-from-stock-warp); FeMe reports tier 1.0 like stock.
- W5: DXR operations, payload access qualifiers, `RayQuery` and `RaytracingTier` (W6-D1). Covered by W5, which reports tier 1.1 like stock.
- W7: feature level 12_x reporting; the OPTIONS13 fields and the 0102 heap sizes (W6-D3); bit-exact sRGB encoding of values close to a rounding tie, where stock's rounding differs from FeMe's.

Opened 2026-12-17 (autopilot). W6 is the presentation and modern-options
milestone. This list covers every W6 item that does not depend on W5
(DXR). Citations are file:line in `src\warp\warp10\UMDriver`; those
prefixed `JIT\` are relative to `src\warp\warp10`. W6 closes when every
**Gap** row passes owned public execution on the production service
package with an independent stock-reference control
(`os-routed-warp-compiler-owned-*` and `-reference-*`). The stock values
are the installed binary's answers on the inbox runtime at DDI 0110, which
is the highest DDI the runtime negotiates (W4 DDI findings).

**Decisions.**

- **W6-D1: shader models are reported in steps.** FeMe reports 6.6, then
  6.7, then 6.8 (stock's `HighestShaderModel`), each once every non-DXR
  operation of that model works, as W4-D2 did for 6.5. DXR operations,
  payload access qualifiers and `RayQuery` stay W5.
- **W6-D2: work graphs follow W5.** Work graphs (`WorkGraphsTier`,
  `SetProgram`, `DispatchGraph`, `GetProgramIdentifier`,
  `GetWorkGraphMemoryRequirements` and DXIL ops 238 to 253) need the state
  object and DXIL library linking machinery that DXR also needs. They are
  built after W5 on that foundation (row E6). They are the only W6 item
  that depends on W5. Resolved 2026-12-19: E6 is Covered and FeMe reports
  `WorkGraphsTier` 1.0 by default.
- **W6-D3: the OPTIONS13 fields and the 0102 heap sizes stay W7**, as
  W4-D1 decided. W6 does not change their answers.

| ID | Stock WARP behavior (citation) | Status |
|---|---|---|
| A1 | DXGI table (`D3D12DDI_TABLE_TYPE_DXGI`): stock fills `DXGI1_4_DDI_BASE_FUNCTIONS` (Adapter.cpp:979-988); FeMe refuses the table type | Covered (slice 2, [W6 presentation](#w6-presentation)): FeMe fills the table with stock's null and non-null entries; gamma caps, residency, priority and residency trim answer like stock and the others refuse. The inbox D3D12 runtime never asks for the table, so only `warp-table-contract` (`feme-warp-table-tests`) reaches it |
| A2 | Command-list `Present` (0051) on direct queues (CommandList.cpp:1140-1260): the present copy is queued with the list's work and the runtime's present callback data is filled | Covered (slice 2): `os-routed-warp-compiler-{owned,reference}-graphics-present-{flip,resize,blt,queries}`; refusals in `feme-warp-compiler-test --ddi` |
| A3 | Command-list `Blt` (DeviceFunctions.cpp:2195-2304): a resource blit with copy-state transitions | Covered (slice 2) for unscaled, unrotated copies between copy-compatible formats; resolves, stretching and rotation refuse. The inbox runtime never calls it, so only `feme-warp-compiler-test --ddi` reaches it |
| A4 | `GetPresentPrivateDriverDataSize` returns 0 outside host-managed presentation (Device.cpp:9643-9651) | Covered (slice 2): FeMe returns 0; every present test reaches it |
| A5 | Swap-chain back buffers: flip-model (FLIP_DISCARD, FLIP_SEQUENTIAL) and bitblt-model swap chains in the display formats stock reports (R8G8B8A8_UNORM with SRGB views, B8G8R8A8_UNORM, R10G10B10A2_UNORM, R16G16B16A16_FLOAT), `ResizeBuffers`, and the present-related format support bits | Covered (slice 2): `os-routed-warp-compiler-{owned,reference}-graphics-present-{flip,resize,blt}`; format support in `-graphics-caps`. D3D12 refuses bitblt-model chains before the driver, on both drivers |
| A6 | Windowed presentation end to end: a windowed program draws and presents frames on the WARP adapter and the window shows them | Covered (slice 2): `os-routed-warp-compiler-{owned,reference}-graphics-present-{flip,resize,blt,queries}` check every frame in a readback and in the window |
| B1 | `EnhancedBarriersSupported` 1 (Adapter.cpp:3788-3797) | Covered (slice 1). FeMe reports 1, as stock does (`-graphics-ddi-caps`) |
| B2 | Command-list `Barrier` (0094): global, texture and buffer barrier groups with sync, access and layout transitions, subresource ranges and the discard flag (CommandList.cpp:3151-3164) | Covered (slice 1, [W6 enhanced barriers](#w6-enhanced-barriers)): `-graphics-enhanced-barriers` and the `testWarpEnhancedBarrierHistory` heap unit test |
| B3 | Layout-based creation: committed, placed and reserved resources with an initial layout through the 0109 descriptor, mixed with legacy barriers | Covered (slice 1): `-graphics-enhanced-layouts` |
| B4 | Relaxed format casting (W4 row G7): the runtime exposes it once enhanced barriers are reported (Adapter.cpp:3377-3388) | Covered (slice 1): both twins of `-graphics-castable-formats` run stock's checks, and `-graphics-ddi-caps` matches stock |
| B5 | Enhanced barriers on compute and copy queues, split barriers (`SYNC_SPLIT`) and the queue-specific layouts | Covered (slice 1): `-graphics-enhanced-queues` |
| C1 | SM 6.6 resource handles: `CreateHandleFromBinding` and `AnnotateHandle` for every resource class and stage (JIT\ShaderInstructions.cpp:5617-5618) | Covered (slice 3, [W6 SM 6.6](#w6-sm-66)): `-graphics-sm66-handles` reads raw, structured, typed and texture SRVs, a constant buffer and two samplers in compute, vertex and pixel shaders, and the `corpus`, `bindings`, `topologies` and `cached-pso` modes rerun at 6.6 as `-sm66` twins |
| C2 | Dynamic resources: `CreateHandleFromHeap` (`ResourceDescriptorHeap` and `SamplerDescriptorHeap`) with the root-signature heap-indexing flags (JIT\ShaderInstructions.cpp:5619, 12081-12100) | Covered (slice 3): `-graphics-sm66-heap` reads the same resources through `ResourceDescriptorHeap` and `SamplerDescriptorHeap`, writes a heap-indexed UAV, and selects samplers by a non-uniform heap index in a pixel shader. `corpus-w6` (slice 6) also selects textures by a non-uniform heap index |
| C3 | 64-bit integer atomics on raw and structured buffers, typed R64 UAVs, groupshared and heap-indexed resources (Adapter.cpp:3278-3305, OPTIONS9 and OPTIONS11; W4 row B9) | Covered (slice 3): `-graphics-sm66-atomic64` runs every 64-bit operation on raw, structured, groupshared, typed R32G32_UINT texture and buffer, and heap-indexed resources, with the returned originals. FeMe reports the three caps, as stock does |
| C4 | `Pack4x8` and `Unpack4x8` (JIT\ShaderInstructions.cpp:5620-5621, 15805) | Covered (slice 3): `-graphics-sm66-pack` checks the four pack modes and both unpack signs at 32 and 16 bits |
| C5 | `IsHelperLane` (JIT\ShaderInstructions.cpp:5622, 14416) | Covered (slice 3): `-graphics-sm66-helper` reads the helper lanes of a one-pixel quad through `QuadReadAcross*` and checks vertex and compute lanes |
| C6 | The `WaveSize` entry attribute, with stock's acceptance of each size (stock picks the wave size per shader, shaderinfo.cpp:327-330, 555-561) | Covered (slice 3): `-graphics-sm66-wave-size`. Both drivers report four-lane waves, so the runtime refuses sizes 8 to 128 at pipeline creation and `WaveSize(4)` runs |
| C7 | Derivatives and implicit-LOD sampling in compute, mesh and amplification shaders (`DerivativesInMeshAndAmplificationShadersSupported`, Adapter.cpp:3283; W4 row B10) | Covered (slice 3): `-graphics-sm66-derivatives` checks fine and coarse derivatives, implicit-LOD `Sample`, `SampleBias` and `CalculateLevelOfDetail` over 2x2 and linear quads in compute, mesh and amplification shaders. FeMe reports the cap, as stock does |
| C8 | SM 6.6 float bitwise atomics (`InterlockedCompareStoreFloatBitwise`, `InterlockedCompareExchangeFloatBitwise`) | Covered (slice 3): `-graphics-sm66-float-atomics` covers raw, structured, groupshared, typed and heap-indexed R32_FLOAT targets, signed zeros and NaN bit patterns, and `InterlockedExchange` on floats |
| C9 | `SHADER_MODELS` lists 6.6 (Adapter.cpp:4250-4269) | Covered (slice 3): FeMe reports 6.6 (W6-D1); `-graphics-caps`, `-graphics-ddi-caps` and `-graphics-gap-report` match the new values |
| D1 | Advanced texture ops (`AdvancedTextureOpsSupported` 1, Adapter.cpp:3411-3420): `TextureGatherRaw`, `SampleCmpLevel`, non-immediate texel offsets and integer-format sampling (JIT\ShaderInstructions.cpp:5626-5627, 12298, 12335) | Covered (slice 4, [W6 SM 6.7](#w6-sm-67)): `-graphics-sm67-texture-ops` checks 16-, 32- and 64-bit `GatherRaw`, `SampleCmpLevel` at explicit LODs, dynamic offsets outside [-8, 7] on `Load`, `SampleLevel`, `SampleGrad`, `SampleCmpLevel`, `Gather` and `GatherRaw`, and UINT `Sample`, `SampleBias`, `SampleLevel` and `SampleGrad`. FeMe reports the cap, as stock does |
| D2 | Writeable MSAA textures (`WriteableMSAATexturesSupported` 1): `TextureStoreSample` and `RWTexture2DMS`/`RWTexture2DMSArray` (JIT\ShaderInstructions.cpp:5628, 12838-12871) | Covered (slice 4): `-graphics-sm67-msaa-uav` stores and loads every sample of 4x `RWTexture2DMS` and `RWTexture2DMSArray` UAVs and reads them back through MS SRVs. FeMe reports the cap, as stock does |
| D3 | `QuadVote` (`QuadAny`, `QuadAll`; JIT\ShaderInstructions.cpp:5625, 15627-15645) | Covered (slice 4): `-graphics-sm67-quad-vote` votes over per-lane patterns in compute quads and in a pixel shader |
| D4 | The `WaveOpsIncludeHelperLanes` entry attribute | Covered (slice 4): `-graphics-sm67-helper-lanes` counts and sums wave lanes in a one-pixel quad with and without the attribute |
| D5 | Executing the 0096 sampler flags (W4 row A12): UINT border colours and non-normalized coordinates, on dynamic and static samplers | Covered (slice 4): with shader model 6.7 reported, the owned `-graphics-sampler-flags` twin now runs its static and descriptor sampler cases instead of the refusal path and matches stock |
| D6 | `SHADER_MODELS` lists 6.7 | Covered (slice 4): FeMe reports 6.7 (W6-D1); `-graphics-caps`, `-graphics-ddi-caps` and `-graphics-gap-report` match the new values |
| E1 | `SampleCmpGrad` and `SampleCmpBias` (`SampleCmpGradientAndBiasSupported` 1; JIT\ShaderInstructions.cpp:5661-5662, 12374-12381) | Covered (slice 5, [W6 SM 6.8](#w6-sm-68)): `-graphics-sm68-sample-cmp` checks `SampleCmpBias` in a pixel shader at biases -1, 0 and 1, with an offset and with a MinLOD clamp, and `SampleCmpGrad` in a compute shader at three gradient sizes, with an offset and with a clamp. FeMe reports the cap, as stock does |
| E2 | `StartVertexLocation` and `StartInstanceLocation` (`ExtendedCommandInfoSupported` 1; JIT\ShaderInstructions.cpp:5663-5664, 18063-18080) | Covered (slice 5): `-graphics-sm68-start-location` reads both values and `SV_VertexID`/`SV_InstanceID` in direct, indexed, indirect and indexed indirect draws. FeMe reports the cap, as stock does |
| E3 | The `WaveSizeRange` entry attribute | Covered (slice 5): `-graphics-sm68-wave-size-range`. Ranges containing 4 run with four-lane waves; the runtime refuses ranges that exclude 4 at pipeline creation and the device stays healthy |
| E4 | `BarrierByMemoryType` and `BarrierByMemoryHandle` outside work graphs (JIT\ShaderInstructions.cpp:5651-5652) | Covered (slice 5): `-graphics-sm68-barriers` exchanges values between waves through groupshared memory and the UAV across group-synchronizing memory-type and handle barriers, and runs the non-synchronizing forms |
| E5 | `SHADER_MODELS` lists 6.8, stock's `HighestShaderModel` | Covered (slice 5): FeMe reports 6.8 (W6-D1), at first with `WorkGraphsTier` NOT_SUPPORTED (W6-D2) and since E6 with tier 1.0; `-graphics-caps`, `-graphics-ddi-caps` and `-graphics-gap-report` match the new values |
| E6 | Work graphs (`WorkGraphsTier` 1.0, OPTIONS21) | Covered (W6-D2, [W6 E6 finite work-graph acceptance list](#w6-e6-finite-work-graph-acceptance-list-from-stock-warp)): FeMe reports tier 1.0 like stock by default; every work-graph row is Covered except B9 (generic programs), which released runtimes refuse before the driver; `os-routed-warp-compiler-{owned,reference}-graphics-wg-corpus` matches stock ([W6 E6 work graphs](#w6-e6-work-graphs)) |
| F1 | Caps: every option matches stock except the W5 and W7 deferrals, with no W6 entries left in the owned-deviation tables | Covered (slice 6, [W6 caps, corpus, gap report and close](#w6-caps-corpus-gap-report-and-close)): every owned deviation in `-graphics-caps` and `-graphics-ddi-caps` names its owner (W5, W7 or, until E6 closed, E6 after W5), and both twins fail an unowned deviation or an owner on an answer that matches stock. No W6 entries remained |
| F2 | Off-screen corpus with W6 features | Covered (slice 6): `os-routed-warp-compiler-{owned,reference}-graphics-corpus-w6` render seven W6 scenes and compare 15 outputs exactly with hashes captured from stock |
| F3 | Gap report updated for W6 | Covered (slice 6): `feme/docs/WARPW6GapReport.json` and `os-routed-warp-compiler-{owned,reference}-graphics-gap-report-w6`; the W4 report's G10 row now records enhanced barriers as covered |

**Slice plan.** The slices are ordered so each one's tests can run
through the inbox runtime:
1. **Enhanced barriers** (B1-B5), including relaxed casting.
2. **Presentation** (A1-A6).
3. **Shader model 6.6** (C1-C9). C1 comes first: DXC emits SM 6.6
   handles for every 6.6 shader.
4. **Shader model 6.7** (D1-D6).
5. **Shader model 6.8** (E1-E5).
6. **Caps, corpus, gap report and close** (F1-F3).

### W6 E6 finite work-graph acceptance list (from stock WARP)

**E6 complete (2026-12-19).** Every row is Covered except B9 (generic
programs), which released runtimes refuse before the driver; the
measured refusal is its evidence and it is not an open gap. FeMe reports
`WorkGraphsTier` 1.0 by default: slice 7 removed WG-D4's development
gate, added the work-graph corpus and regenerated the gap reports
([W6 E6 work graphs](#w6-e6-work-graphs)). Slice 5 covers B5 and B6 (`wg-state-objects`), and slice 6
covers rows G1 to G6 (`wg-limits` and the invalid-input modes over
`WorkGraphLimits.hlsl`).
Slice 1 raises lib_6_8 node shaders
(`dxil-raise-node-library.hlsl`), slice 2 adds the CPU scheduler to the
runtime (`warp-compiler-work-graph.hlsl` and `feme-warp-compiler-test`),
and slice 3 adds the DDIs, the work-graph state objects and the `wg-caps`,
`wg-launch`, `wg-inputs` and `wg-bundle` probe twins over
`feme/utils/windows-warp-interposition/WorkGraph.hlsl`
([W6 E6 work graphs](#w6-e6-work-graphs)).

Opened 2026-12-19 (autopilot). E6 is the work-graph row of the W6 list.
Citations are file:line in `src\warp\warp10\UMDriver`. Those prefixed
`JIT\` or `HW\` are relative to `src\warp\warp10`, those prefixed
`PixelJIT\` are relative to `src\warp\Libraries\PixelJIT10`, and those
prefixed `Common\` or `D3DCore\` are relative to `src`. DDI struct names
are from `d3d12umddi.h` and API constants from `d3d12.h` (Windows SDK
10.0.28000.0). The source is newer than the installed 26100-branch binary,
so every value below is measured on the installed binary on the inbox
runtime at DDI 0110 before FeMe relies on it (open questions). Each row is
tested by an owned and a stock-reference probe twin
(`os-routed-warp-compiler-owned-*` and `-reference-*`) with an analytic
oracle, plus a deliberate-break check. E6 closes when every row is Covered
on the production service package.

**Decisions.**

- **WG-D1: the target is the installed stock binary, which reports tier
  1.0.** The source reports DDI TIER_1_1 only under
  `DIRECT3D_PREVIEW_BUILD` and TIER_1_0 otherwise (Adapter.cpp:4131-4147).
  The runtime clamps anything above 1.0 to 1.0
  (`Common\D3D12DDIVersioned\D3D12DDIVersionedOptionsData.cpp`:607-621),
  forces NOT_SUPPORTED below shader model 6.8 and keeps 1.1 only with the
  state objects experiment
  (`Common\D3D12DDIVersioned\D3D12DDIVersionedShaderModel.cpp`:555-574).
  The W6 gap report measured the installed answer: `WorkGraphsTier` 0xa,
  tier 1.0 (`feme/docs/WARPW6GapReport.json`:26). FeMe reports 6.8, so
  tier 1.0 is reachable. Tier 1.1 and everything that is preview-only in
  stock are excluded: mesh nodes and program nodes
  (`D3D12DDI_NODE_TYPE_PROGRAM_0110`, `HW\workgraph.cpp`:1042-1095),
  `SetWorkGraphMaximumGPUInputRecords`
  (`D3DCore\HighFreq\CommandList12_hf.cpp`:5461-5479), the
  graphics-root-signature and rasterize-in-order flags
  (`HW\workgraph.cpp`:1209-1214, 631, 1046) and the MLIR graph path
  (`HW\workgraph.cpp`:1499). They are reconsidered only if the installed
  stock starts to report tier 1.1.
- **WG-D2: method.** This finite list, owned and stock probe twins in
  `feme/utils/windows-adapter-probe` registered in
  `feme/utils/windows-warp-interposition/CMakeLists.txt`, a regenerated
  gap report and a work-graph corpus, as W5 did.
- **WG-D3: FeMe's execution model is its own.** Stock JIT-compiles each
  node as a compute shader at the first `DispatchGraph` after `SetProgram`
  (Draw.cpp:5774-5830) and runs a scheduler on every core that keeps
  per-depth record pools, free lists and LIFO ready lists inside the
  backing memory (`HW\workgraph.cpp`:46-164, 482-546, 772-1490). FeMe
  writes its own CPU scheduler with record queues in the application's
  backing memory and checked arithmetic, and reuses the W5 state-object
  infrastructure (`WarpRayTracing.cpp`) and DXIL library linking. The rows
  test observable results, not stock's internals: memory requirement
  values, launch batching and record order are FeMe's own; only their
  contracts are tested. Where stock leaves invalid input undefined (rows
  G2 to G4) FeMe bounds it without corrupting memory outside the backing
  range, as W5 G3 did.
- **WG-D4: work graphs were gated during development.** Until the close
  slice, `WorkGraphsTier` stayed NOT_SUPPORTED and the work-graph DDIs
  refused unless a development environment variable was set. The close
  slice (slice 7) removed the gate and the variable, and FeMe reports tier
  1.0 by default, like W5-D3.

| ID | Stock WARP behavior (citation) | Status |
|---|---|---|
| A1 | `OPTIONS21.WorkGraphsTier` 1.0: DDI caps type `D3D12DDICAPS_TYPE_OPTIONS1_0103` (`D3D12DDI_OPTIONS1_DATA_0103`) answers TIER_1_0 and a wrong `DataSize` E_UNEXPECTED (Adapter.cpp:4131-4147); FeMe answered NOT_SUPPORTED before E6 | Covered (slices 3 and 7): FeMe answers TIER_1_0 like stock by default (`BootstrapStub.cpp`, `D3D12DDICAPS_TYPE_OPTIONS1_0103`); `os-routed-warp-compiler-{owned,reference}-graphics-wg-caps` checks `OPTIONS21`, and `-graphics-ddi-caps` and `-graphics-gap-report-w6` match stock |
| A2 | DDI entries: device `GetProgramIdentifier` and `GetWorkGraphMemoryRequirements` (DeviceDDITables12.cpp:4432-4433; Device.cpp:15982, 15990) and command-list `SetProgram` and `DispatchGraph` (DeviceDDITables12.cpp:1348-1349). FeMe's `SetProgram` and `DispatchGraph` record E_NOTIMPL and fail `Close`, and the device entries refuse (`WARPHeadlessCapabilities.json.in`:171; `WarpTableEntries.def`:132) | Covered (slice 3): the four entries are filled on direct, compute and bundle lists; `os-routed-warp-compiler-{owned,reference}-graphics-wg-caps`, `-wg-launch`, `-wg-inputs` and `-wg-bundle` reach every one |
| A3 | Runtime routing: the runtime refuses work-graph subobjects below tier 1.0 and in non-EXECUTABLE state objects (`Common\StateObject\StateObjectProcessing.cpp`:11384-11393), calls `GetProgramIdentifier` only at tier 1.0 or for generic pipelines and `GetWorkGraphMemoryRequirements` only at tier 1.0 (`D3DCore\LowFreq\DriverStateObject.cpp`:1142-1150, 1346-1350), and passes `SetProgram` and `DispatchGraph` to the driver unvalidated (`D3DCore\HighFreq\CommandList12_hf.cpp`:5317-5346, 5391-5398), so the driver sees raw application input | Covered (slice 3): every probe creates an EXECUTABLE state object with a `WORK_GRAPH` subobject through the inbox runtime, which calls both device entries at tier 1.0 and passes `SetProgram` and `DispatchGraph` through; FeMe validates the raw input itself (G1 to G3) |
| B1 | `WORK_GRAPH` subobject (type 13): program name, nodes, entrypoints and flags (`D3D12DDI_WORK_GRAPH_DESC_0108`) parsed at state-object creation (DeviceFunctions.cpp:5788-5796, 5853, 5503-5690; entrypoints 5641-5660). Node type `SHADER` only at 0108 | Covered (slice 3): `WorkGraph.hlsl`'s "Main" graph (`INCLUDE_ALL_AVAILABLE_NODES`, 16 nodes, 8 entrypoints) links on both drivers; `-wg-caps` checks the graph, node and entrypoint counts and that the entrypoint indices are a permutation |
| B2 | Node properties (`D3D12DDI_*_LAUNCH_NODE_PROPERTIES_0108`): launch type, `bProgramEntry`, `InputRecordSizeInBytes`, `GroupSharedUsageInBytes`, `MaxRecursionDepth`, local root arguments table index, `pShareInputOfNode`, input nodes and the nodes sharing this node's input (DeviceFunctions.cpp:4463-4647) | Covered (slices 1 and 3): node metadata is raised from the lib_6_8 library (`dxil-raise-node-library.hlsl`) and linked into the state object; `-wg-caps` checks each entrypoint's record size (stock: Grid32 16, Grid16 8, Grid1 12, Fixed 8, NoInput 0, CrossFeed 4, Rec 4, Local 0) and `-wg-launch` exercises every launch type, local root index and `NodeShareInputOf` |
| B3 | Node outputs (`D3D12DDI_NODE_OUTPUT_0108`): output index, record size, `MaxRecords`, `MaxRecordsSharedWithOutputIndex`, `ArraySize` and `bAllowSparseNodes`; output arrays are sparse when `bAllowSparseNodes` and `ArraySize` above 0x100, and unbound slots are null (DeviceFunctions.cpp:4402-4461, 4649-4701) | Covered (slices 1 to 3): output indices, record sizes, `MaxRecords`, `MaxRecordsSharedWith` and node arrays are raised and linked; `-wg-launch` writes through every output kind, including a node array and an empty output |
| B4 | Depth and recursion: each node reserves `MaxRecursionDepth` + 1 indices (DeviceFunctions.cpp:5585-5586); depth plus recursion stays below 32 (DeviceFunctions.cpp:4703-4741; `D3D12_WORK_GRAPHS_MAX_NODE_DEPTH`, `d3d12.h`:1480) | Covered (slices 2 and 3): `Rec` recurses to its `MaxRecursionDepth` on both drivers (`-wg-launch`), and the scheduler test (`warp-compiler-work-graph.hlsl`, `feme-warp-compiler-test --dxil-work-graph`) runs every level of a recursive node and refuses a cycle through two nodes |
| B5 | Collections: a collection may hold a work graph whose node shaders resolve only in the executable that imports it (DeviceFunctions.cpp:5511-5534, 4804-4858) | Covered (slice 5): the runtime allows work graphs only in EXECUTABLE state objects, so a collection supplies node libraries instead. `-wg-state-objects` builds a collection holding the `Leaf[1]` library and an executable whose graph "Collected" uses it from the main library and the collection; both drivers run the analytic result |
| B6 | `AddToStateObject` with `D3D12DDI_WORK_GRAPH_FLAG_ADD_TO_EXISTING_WORK_GRAPH`: the child copies the parent's graphs (DeviceFunctions.cpp:5703-5723), new nodes get a version (5537-5557, 5641-5650), output arrays grow and old ones stay alive for in-flight work (Device.hpp:4655-4667), and `NodeOutputIsValid` compares a node's version with the graph's (`PixelJIT\be\DescribeComputeShader.cpp`:718-756). The runtime sets the flag on additions (`Common\StateObject\StateObjectProcessing.cpp`:14324) | Covered (slice 5): `-wg-state-objects` adds `Leaf[1]` to the sparse array of a parent graph through `AddToStateObject`. The child has a new identifier, the same program index and a valid `Leaf[1]`; the parent is unchanged and still sees the slot as invalid. The owned run also adds a new entrypoint and checks that old entrypoint indices stay and the new one is appended (stock crashes on that, see below). FeMe links the child as a new program rather than versioning nodes, so old and new graphs are independent |
| B7 | `GetProgramIdentifier` (DeviceFunctions.cpp:5897-5919): work graphs and generic programs get a non-zero identifier (stock stores the object pointer in the first 8 bytes); an unknown name returns all zeros | Covered (slice 3): `-wg-caps` checks a non-zero identifier for "Main" and all zeros for an unknown name. FeMe's identifier is its own (a per-object key and a tag) |
| B8 | `GetWorkGraphMemoryRequirements` (DeviceFunctions.cpp:5921-5941): `MinSizeInBytes` covers the header and every depth's maximum output records, `MaxSizeInBytes` the records for every core (times wave size for thread launch), `SizeInBytesGranularity` the smallest depth stride; an unknown name returns zeros. FeMe's values are its own (WG-D3) but must satisfy min at most max, 8-byte alignment (`d3d12.h`:1478) and run every graph at the minimum | Covered (slice 3): `-wg-caps` checks min at most max and 8-byte alignment, and every probe runs the graph at `MinSizeInBytes`. Stock reports min 176, max 14336, granularity 0 for "Main"; FeMe reports min = max = 102464, granularity 8. An unknown index returns zeros on both |
| B9 | Generic programs: `GENERIC_PROGRAM` subobject (type 29, DeviceFunctions.cpp:5797-5801) and `SetProgram` with `D3D12DDI_PROGRAM_TYPE_GENERIC_PIPELINE` binding the program's PSO (CommandList.cpp:2696-2707) | Not reachable with released runtime (measured refusal): the inbox runtime (D3D12Core 10.0.26100.9549) and Agility SDK 1.619.0 refuse a lib_6_8 `[shader("compute")]` export in an EXECUTABLE state object, with or without a `GENERIC_PROGRAM` subobject naming it ("Export name ... is of an unrecognized shader type", E_INVALIDARG), before either driver is called; the preview SDK needs developer mode. `os-routed-warp-compiler-owned-graphics-wg-generic-program` and its `-reference-` twin measure the refusal on both drivers. If a runtime passes them, FeMe refuses the subobject (E_NOTIMPL from `CreateStateObject`). `SetProgram` with `GENERIC_PIPELINE` does reach the driver: no generic program exists to name, so FeMe refuses it and removes the device, while stock records a pipeline-state bind of the null program it reads from the identifier (both close the list; the twins check each). Not an open gap |
| C1 | `SetProgram` with `D3D12DDI_PROGRAM_TYPE_WORK_GRAPH` and `D3D12DDI_SET_WORK_GRAPH_DESC_0108`: backing memory range, local root arguments table and stride, tracked per list; a program change drops compiled nodes (CommandList.cpp:2708-2714; Context.cpp:6734-6795) | Covered (slice 3): every probe binds the backing range and the local root table with `SetProgram`; `-wg-launch` sets it twice in one list |
| C2 | `D3D12DDI_SET_WORK_GRAPH_FLAG_INITIALIZE` initializes the backing memory before the next `DispatchGraph`; without it the memory is assumed initialized and state carries over between dispatches (Context.cpp:6734-6795; `HW\workgraph.cpp`:46-164) | Covered (slice 3): `-wg-launch` dispatches every entry after `INITIALIZE`, then again without it on the same memory; on both drivers the second dispatch's writes add to the first (open question 6) |
| C3 | `D3D12DDI_DISPATCH_MODE_NODE_CPU_INPUT_0108`: records are copied when recorded, with the stride compacted to the entry's record size (CommandList.cpp:2833-2851) | Covered (slice 3): `-wg-launch` dispatches each entry with packed CPU records and `-wg-inputs` with a 64-byte stride; `-wg-bundle` overwrites the records after recording and still sees the originals |
| C4 | `MULTI_NODE_CPU_INPUT`: every node input copied into one command and launched as one graph sharing the backing memory (CommandList.cpp:2852-2893; `HW\workgraph.cpp`:727) | Covered (slice 3): `-wg-inputs` "multi-node CPU input" launches all eight entries in one command |
| C5 | `NODE_GPU_INPUT` and `MULTI_NODE_GPU_INPUT`: inputs read from GPU memory at execution time, including tiled memory (CommandList.cpp:2894-2900; `HW\workgraph.cpp`:657-702) | Covered (slice 3): `-wg-inputs` runs `NODE_GPU_INPUT` per entry and one `MULTI_NODE_GPU_INPUT`. Stock ignores `Records.StrideInBytes` and reads GPU records at the record size (`HW\\workgraph.cpp` `PushGPUEntrypoint`), so the twins use packed records; FeMe honours the stride as the API specifies, and an owned-only case checks a 64-byte stride. Tiled GPU input memory is untested |
| C6 | Input sharing at entrypoints: a node sharing an entrypoint's input gets the same entry records (Draw.cpp:5492-5496; `HW\workgraph.cpp`:636-645) | Covered (slice 3): `Grid1Mirror` (`[NodeShareInputOf("Grid1")]`) receives Grid1's entry records in `-wg-launch` (Out[176..180]) |
| C7 | Root arguments: global root arguments from the compute root signature state, and each node's local root arguments at table + index times stride (`HW\workgraph.cpp`:166-198, 1207-1245) | Covered (slice 3): every node reads the global root constant, and `Local` reads its local root constant from the table at its index times the stride (`-wg-launch`) |
| C8 | Predication suppresses `DispatchGraph` (Draw.cpp:5766; `HW\workgraph.cpp`:119-125, 834), and node launches add to `CSInvocations` (`HW\workgraph.cpp`:1325-1334) | Covered (slice 3): `-wg-inputs` "predication" skips a predicated dispatch and counts the next one's launches in `CSInvocations` (206 on both drivers, open question 8) |
| C9 | `DispatchGraph` on direct and compute lists: nodes compile at the first dispatch after `SetProgram` (Draw.cpp:5774-5830), the graph runs to completion on every core (Draw.cpp:5762-5767) and later commands see its writes; bundles share the list table (DeviceDDITables12.cpp:1273-1350) | Covered (slice 3): `-wg-inputs` runs graphs on direct and compute lists and later copies see their writes; `-wg-bundle` records `SetProgram` and `DispatchGraph` in a bundle and executes it, on both drivers (open question 4) |
| D1 | Broadcasting launch: a fixed `DispatchGrid`, or `SV_DispatchGrid` read from the record (16 or 32 bits, 1 to 3 components, byte offset); one record per launch; group IDs from the flat group index; a zero-size grid drops the record (`HW\workgraph.cpp`:548-626, 277-279, 1135-1168, 1374-1389) | Covered (slices 2 and 3): `Grid32`, `Grid16` and `Grid1` read 32- and 16-bit `SV_DispatchGrid` at an offset with 1 to 3 components, `Fixed` uses a fixed grid, and a zero grid drops its record (`-wg-launch`); the scheduler test broadcasts over a record grid |
| D2 | Coalescing launch: up to min(256, `InputMaxRecordArraySize`) records per group, partial groups when no fuller batch exists; `GetInputRecordCount` (242) returns the count (`HW\workgraph.cpp`:283-301, 1170-1184; `PixelJIT\be\DescribeComputeShader.cpp`:684-688) | Covered (slices 2 and 3): `Coal` counts its records with `GetInputRecordCount`; on both drivers the largest batch is in [1, 8] (3 on both) and the total matches the oracle (`-wg-launch`) |
| D3 | Thread launch: one record per thread, up to the wave size per launch, with output `MaxRecords` per thread (`HW\workgraph.cpp`:309-330, 1012-1022, 1186-1205) | Covered (slices 2 and 3): thread-launch nodes run one record per lane and record `WaveGetLaneCount` (4 on both, open question 8) (`-wg-launch`) |
| D4 | Empty records: nodes with no input record (`InputRecordSizeInBytes` 0) and empty outputs (`EmptyNodeOutput`, `IncrementOutputCount`) launch without record data (`HW\workgraph.cpp`:1392-1400; `JIT\ShaderInstructions.cpp`:17864-17895) | Covered (slices 2 and 3): `NoInput` launches without a record and an `EmptyNodeOutput` is incremented (`-wg-launch`) |
| D5 | Recursion: `GetRemainingRecursionLevels` (253) is `MaxRecursionDepth` minus the level, and at the last level a node's output to itself is invalid (`HW\workgraph.cpp`:1101-1122; `JIT\ShaderInstructions.cpp`:18053-18060) | Covered (slices 2 and 3): `Rec` records `GetRemainingRecursionLevels` per level and `IsValid` of its self output, false at the last level on both drivers (`-wg-launch`, Out[164..167]) |
| D6 | Node arrays: output to `NodeID` with an array index, `IndexNodeHandle` selecting the node (`HW\workgraph.cpp`:1109-1125; `JIT\ShaderInstructions.cpp`:17993-18004) | Covered (slices 2 and 3): outputs to a node array by index reach each array node (`-wg-launch`) |
| E1 | DXIL ops 238 to 253 implemented for node shaders (`JIT\ShaderInstructions.cpp`:5645-5660) | Covered (slices 1 to 3): the raising lit test covers ops 238 to 253 and `-wg-launch` executes each of them |
| E2 | `AllocateNodeOutputRecords` (238): group-uniform allocation returns one result to the group, per-thread allocation one per lane, lanes asking for 0 records allocate nothing, and thread launch treats group calls as per-thread (`JIT\ShaderInstructions.cpp`:17767-17808; `PixelJIT\be\DescribeComputeShader.cpp`:590-674) | Covered (slices 2 and 3): group-uniform and per-thread allocations, including lanes asking for zero records, in `-wg-launch` |
| E3 | `GetNodeRecordPtr` (239): input records by index (thread launch by lane, out-of-range lanes masked to a valid record) and output records after their header (`JIT\ShaderInstructions.cpp`:17810-17862) | Covered (slices 2 and 3): input records by index (coalescing and thread launch) and output records (`-wg-launch`) |
| E4 | `IncrementOutputCount` (240) and `OutputComplete` (241): stock's `OutputComplete` does nothing and outputs become visible when the producing group finishes (`JIT\ShaderInstructions.cpp`:17864-17919; `PixelJIT\be\DescribeComputeShader.cpp`:676-682; `HW\workgraph.cpp`:1364-1402) | Covered (slices 2 and 3): `IncrementOutputCount` and `OutputComplete` (`-wg-launch`); outputs become visible when the producing group finishes |
| E5 | Handle ops `CreateNodeOutputHandle` (247), `IndexNodeHandle` (248), `AnnotateNodeHandle` (249), `CreateNodeInputRecordHandle` (250) and `AnnotateNodeRecordHandle` (251) (`JIT\ShaderInstructions.cpp`:17981-18040) | Covered (slices 1 to 3): the raising lit test and `-wg-launch` exercise every handle op |
| E6 | `NodeOutputIsValid` (252): false for an index past the array, a null sparse slot or a node newer than the graph version (`JIT\ShaderInstructions.cpp`:18042-18051; `PixelJIT\be\DescribeComputeShader.cpp`:718-756) | Covered (slices 2 and 3) for null sparse slots (`Arr` binds slots 0 and 2 of four, Out[144..147]) and the last recursion level (`-wg-launch`); an index past the array is G2. The graph-version clause depends on B6 |
| E7 | Output records for a node whose input is shared are copied to every sharing node (`HW\workgraph.cpp`:1392-1400; DeviceFunctions.cpp:4577-4647) | Covered (slices 2 and 3): `Fixed`'s output records to `Coal`, whose input `Mirror` shares, reach both nodes (`-wg-launch`, Out[64..119]) |
| E8 | Record lifetime: an input record is released after the last group that reads it, entry CPU records live in the command and linearized GPU inputs are reference-counted (`HW\workgraph.cpp`:1411-1456) | Covered (slices 2 and 3): records are released after their last group; `-wg-launch` runs at the minimum backing size, and running the graph twice without `INITIALIZE` shows no leaked records |
| F1 | `BarrierByMemoryType` (244), `BarrierByMemoryHandle` (245) and `BarrierByNodeRecordHandle` (246): `GROUP_SYNC` synchronizes the group and the memory flags, including node input and output, are otherwise satisfied by coherent CPU memory (`JIT\ShaderInstructions.cpp`:17950-17979) | Covered (slices 2 and 3): memory-type, handle and node-record barriers with `GROUP_SYNC` order groupshared exchanges in `-wg-launch` |
| F2 | `FinishedCrossGroupSharing` (243) on a `globallycoherent RWDispatchNodeInputRecord` of a broadcasting node: an atomic count, exactly one group sees true, and the record is released after it (`JIT\ShaderInstructions.cpp`:17931-17948; `PixelJIT\be\DescribeComputeShader.cpp`:690-716; `HW\workgraph.cpp`:1418-1428) | Covered (slices 2 and 3): `Cross` (fed through `CrossFeed`, because graph entries may not declare `NodeTrackRWInputSharing`) counts its groups and exactly one sees `FinishedCrossGroupSharing` true (owned `-wg-launch`, `-wg-inputs` and `-wg-bundle`). The stock twins skip `CrossFeed`: the installed stock intermittently loses or misplaces the shared record (see the stock measurements in [W6 E6 work graphs](#w6-e6-work-graphs)) |
| F3 | Cross-group atomics on a shared read-write input record are visible to every group of the launch (`HW\workgraph.cpp`:1418-1440) | Covered (slices 2 and 3): `Cross`'s groups add to its shared record and the last group reads the total (owned `-wg-launch`; stock twins skip it, as in F2) |
| F4 | Scheduling: no order among records; ready nodes run before new entry records, and a node launches only when its maximum output records are free, so a graph always finishes when the backing memory is at least the minimum (`HW\workgraph.cpp`:878-901, 482-546) | Covered (slices 2 and 3): every probe finishes at `MinSizeInBytes`, and the oracles do not depend on record order |
| G1 | Backing memory: above 4 GiB or read-only fails `SetProgram` with E_INVALIDARG and a device error (Context.cpp:6734-6795); below the minimum is only asserted (`HW\workgraph.cpp`:46-107) | Covered (slice 6; `-wg-backing-large`, `-wg-backing-small`, `-wg-backing-zero`, owned and stock): FeMe refuses a size above `UINT_MAX` in `SetProgram` with E_INVALIDARG and removes the device, as the source does; a size below its requirement, or zero, fails at execution with out of memory and removes the device (G4). The process survives in every case. Measured: the installed stock never refuses, running the graph with sizes from zero to 2^64-8 and staying healthy, so the stock twins check that it runs |
| G2 | Unchecked shader limits: allocations past `MaxRecords` and an output array index past the array are not checked (`PixelJIT\be\DescribeComputeShader.cpp`:590-674); FeMe bounds them (WG-D3) | Covered (slice 6; `-wg-over-alloc`, `-wg-over-index`, owned only): four thread allocations against `MaxRecords(2)` deliver the first two records; an output index of 3 into a two-node array reads `IsValid` false and its record is dropped; the device stays healthy. Measured: stock removes the device (0x887a0020) on the over-allocation and crashes the process on the index, so these have no stock twins |
| G3 | Unchecked input limits: a record grid above `MaxDispatchGrid` and a GPU `EntrypointIndex` past the entrypoints are only asserted (`HW\workgraph.cpp`:591, 610, 657-702), and `NumRecords` times stride is not overflow-checked (CommandList.cpp:2833-2900); FeMe bounds them (WG-D3) | Covered (slice 6; `-wg-grid-above-max` owned and stock, `-wg-bad-cpu-entry` and `-wg-bad-gpu-entry` owned only): FeMe clamps a grid of 5 to `NodeMaxDispatchGrid(2)` and drops CPU and GPU inputs whose `EntrypointIndex` is past the program's, then runs the next valid dispatch; CPU input bytes are checked against 4 GiB when recorded and GPU input counts are capped at 2^20. Measured: stock runs all 5 groups, and crashes the process on either bad entrypoint |
| G4 | Execution failures (out of memory, JIT failure) set a device error and a removed device stops the scheduler (`HW\workgraph.cpp`:1474-1478; Draw.cpp:5732-5852) | Covered (slice 6; `-wg-backing-small`, `-wg-backing-zero`, and the scheduler's "small backing refused" case): backing memory too small for FeMe's queues fails the dispatch with out of memory, FeMe removes the device and later work does not run, and the process survives. JIT failure is not reachable from the API: a node that does not link fails `CreateStateObject` |
| G5 | `SetProgram` with `D3D12DDI_PROGRAM_TYPE_RAYTRACING_PIPELINE` has no branch and is ignored (CommandList.cpp:2692-2826) | Covered (slice 6; `-wg-ray-program`, owned and stock): a ray tracing `SetProgram` with a zero identifier after a work graph's is ignored on both, and the work graph still dispatches |
| G6 | API limits at their spec values on owned and stock: 32 graph depth, 256 coalescing records, record and group-shared sizes, dispatch grid limits and node array sizes | Covered (slice 6; `-wg-limits`, owned and stock, over `WorkGraphLimits.hlsl`): a 32 KiB CPU input record read at its last word with 32 KiB of groupshared memory; 600 records into a `MaxRecords(256)` coalescing node (largest batch 256 on both); a 65535-group grid; and a thread node recursing through all 32 levels (`NodeMaxRecursionDepth(31)`). A 33-level graph is refused by `CreateStateObject` with E_INVALIDARG on both. Node arrays up to the sparse threshold are B3 and E6 |
| H1 | Caps match stock with no E6-owned deviations: the `WorkGraphsTier` deviation (`WarpGraphicsCorpusProbe.cpp` `DDICaps` and `W6Caps`) is removed | Covered (slice 7): "E6 (after W5)" is no longer an accepted owner and `WorkGraphsTier` is 1.0 in both columns; `-graphics-caps` and `-graphics-ddi-caps` pass on both drivers (7 owned deviations, all W7), and putting the E6 deviation back fails the owned `-graphics-ddi-caps` twin |
| H2 | Work-graph corpus with owned and stock-reference twins: broadcasting, coalescing and thread launch, recursion, node arrays, shared input, `FinishedCrossGroupSharing`, CPU and GPU input | Covered (slice 7): `os-routed-warp-compiler-{owned,reference}-graphics-wg-corpus` over `WorkGraphCorpus.hlsl` render three scenes seven ways (direct, compute and bundle lists; CPU and GPU, single- and multi-node input) through broadcasting nodes with fixed and `SV_DispatchGrid` grids, coalescing and thread launch, a two-slot node array, `NodeShareInputOf`, empty records and a recursive entry, and match a CPU render and stock's hashes exactly. `FinishedCrossGroupSharing` stays out of the corpus because stock's implementation races (F2); the owned `-wg-launch` covers it |
| H3 | Gap report: the W6 report's `WorkGraphsTier` row reads met and every E6 row is covered (`feme/docs/WARPW6GapReport.json`:26) | Covered (slice 7): `WorkGraphsTier` reads `matches-stock` and row E6 `covered`; `-graphics-gap-report-w6` now fails any W6 row that is not covered |
| H4 | Close: WG-D4's gate is removed, W6 E6 reads Covered and the milestone rows mark W6 complete | Covered (slice 7): the gate and its environment variable are removed from code, tests and docs, W6 E6 reads Covered and both milestone rows mark W6 complete |

**Open questions** (measure on stock with a probe before relying on them):

1. The installed binary's DDI `WorkGraphsTier` (the gap report measured
   the app-level answer only).
2. Stock's `GetWorkGraphMemoryRequirements` values for reference graphs,
   and whether a graph with no outputs reports granularity 0 or
   UINT_MAX.
3. Whether the inbox 26100 runtime exposes generic programs,
   `GetProgramIdentifier` for them, and `AddToStateObject` with
   `ADD_TO_EXISTING_WORK_GRAPH`, and whether it accepts work graphs in
   collections.
4. Bundle behavior: whether the runtime or stock accepts `SetProgram` and
   `DispatchGraph` in a bundle.
5. Backing memory below the minimum, or zero: does stock hang, remove the
   device or run?
6. `DispatchGraph` without `INITIALIZE` on fresh memory and after a
   program change.
7. Invalid input (G2 and G3): stock's observable result for allocations
   past `MaxRecords`, an out-of-range node index, a grid above the
   maximum and a bad GPU `EntrypointIndex`.
8. Stock's wave size for thread launch and coalescing nodes
   (`WaveGetLaneCount`), and its `CSInvocations` count for node launches.
9. `SetProgram` with a ray tracing pipeline followed by `DispatchRays` on
   the installed stock (G5).
10. Which API limits (G6) the inbox runtime validates without the debug
    layer.

**Slice plan.**

1. **Exposure and state objects behind the gate** (A2, A3, B1 to B4, B7,
   B8, C1).
2. **Scheduler, broadcasting and CPU input** (C2, C3, C7, D1, E1 to E5,
   E8, F1, F4).
3. **Coalescing, thread launch, empty records, recursion, node arrays and
   sharing** (C6, D2 to D6, E6, E7, F2, F3).
4. **Remaining dispatch modes and list behavior** (C4, C5, C8, C9).
5. **Collections, additions and generic programs** (B5, B6, B9). Done;
   B9 is not reachable with released runtimes.
6. **Limits and invalid input** (G1 to G6). Done.
7. **Caps, corpus, gap report and close** (A1, H1 to H4). Done.

### W6 E6 work graphs

Slices 1 to 7 close the
[W6 E6 finite work-graph acceptance list](#w6-e6-finite-work-graph-acceptance-list-from-stock-warp).
Slices 1 to 6 ran behind a development gate (WG-D4); slice 7 removed it,
so FeMe reports `WorkGraphsTier` 1.0 by default.

**Design.**

- **Raising (slice 1).** `NodeRaising` turns lib_6_8 node entries, their
  metadata (launch type, grids, `SV_DispatchGrid`, inputs, outputs, arrays,
  sharing, recursion and local root index) and DXIL ops 238 to 253 into
  calls on the runtime's node ABI with typed record handles.
- **Scheduler (slice 2).** The runtime DLL schedules the graph on the CPU
  (`WarpShaderRuntime.cpp`). Record queues live in the application's
  backing memory with checked arithmetic; broadcasting, coalescing and
  thread launch, empty records, recursion limits, node arrays,
  `NodeShareInputOf`, `FinishedCrossGroupSharing` and node barriers follow
  the rows. Its memory requirement is its own (WG-D3).
- **Driver (slice 3).** `WarpTables.cpp` links the work-graph subobject
  against the raised library, as W5 links ray tracing pipelines, and
  implements `GetProgramIdentifier`, `GetWorkGraphMemoryRequirements`,
  `SetProgram` and `DispatchGraph`. CPU inputs are copied at their entry
  record size when recorded; GPU inputs are read at execution. Bundles log
  `SetProgram` and `DispatchGraph` with their copied CPU records and replay
  them into the calling list.

**Tests.** `dxil-raise-node-library.hlsl` (raising),
`warp-compiler-work-graph.hlsl` and the `feme-warp-compiler-test` work-graph
cases (scheduler), and `os-routed-warp-compiler-{owned,reference}-graphics-`
`wg-caps`, `-wg-launch`, `-wg-inputs` and `-wg-bundle` over
`WorkGraph.hlsl`, whose nodes add what they see into fixed words of one
UAV so the oracle does not depend on launch order or batching. Slice 6
adds `-wg-limits` and the invalid-input modes `-wg-backing-large`,
`-wg-backing-small`, `-wg-backing-zero`, `-wg-grid-above-max`,
`-wg-bad-cpu-entry`, `-wg-bad-gpu-entry`, `-wg-over-alloc`,
`-wg-over-index` and `-wg-ray-program` over `WorkGraphLimits.hlsl`, one
case per mode because some remove the device. Slice 5 adds
`-wg-state-objects` (collections and additions) over the same file, with
the added nodes in a second library compiled with `-DADDITION`. Modes where stock crashes or
removes the device have no stock twin; the others check stock's own
measured result. Every case ends with a device-health check, or, where
FeMe removes the device by design, checks that it did. Deliberate breaks:
reading GPU records at their size instead of their stride fails the owned
padded GPU case; replaying a bundle's records without copying them fails
`-wg-bundle`; dropping the grid clamp fails `-wg-grid-above-max` (5
groups run); and dropping `SetProgram`'s 4 GiB refusal fails
`-wg-backing-large` (the device survives); and linking an addition without
keeping the parent's entrypoint order fails `-wg-state-objects` (the old
entrypoint index dispatches the wrong node and the device is removed). The
driver stays healthy in every other break.

**Stock measurements** (installed binary, inbox runtime, DDI 0110):

- Open question 1: the DDI answers tier 1.0 and the inbox runtime routes
  work graphs to it.
- Open question 2: "Main" reports min 176, max 14336 and granularity 0;
  an unknown index reports zeros. FeMe reports min = max = 102464 and
  granularity 8.
- Open question 4: stock and the runtime accept `SetProgram` and
  `DispatchGraph` in a bundle, and the bundle replays correctly.
- Open question 6: a dispatch without `INITIALIZE` after an initialized
  one carries the backing state over on both drivers.
- Open question 8: thread and coalescing launches see four-lane waves,
  coalescing batches reach 3 records, and `CSInvocations` counts 206 for
  the standard inputs on both drivers.
- Stock reads `NODE_GPU_INPUT` and `MULTI_NODE_GPU_INPUT` records at the
  entry's record size and ignores `Records.StrideInBytes`
  (`HW\workgraph.cpp` `PushGPUEntrypoint`); with padded records it reads
  garbage grids and removes the device (0x887A0020). FeMe honours the
  stride, as the API specifies.
- The runtime refuses a graph whose entry declares
  `[NodeTrackRWInputSharing]` (E_INVALIDARG at `CreateStateObject`), so
  the fixture feeds `Cross` through a thread node.
- Open question 5: stock runs the graph with backing memory of half its
  minimum, zero, or any size up to 2^64-8 over a 1 MiB buffer, and stays
  healthy. The source's 4 GiB refusal (Context.cpp:6733-6790) is not in
  the installed binary. FeMe keeps the refusal and needs its own
  requirement (G1, G4).
- Open question 7: stock removes the device (0x887A0020) when four
  threads allocate against `MaxRecords(2)`, and crashes the process with
  an access violation on an output array index past the array or on a
  CPU or GPU `EntrypointIndex` past the program's. It runs a grid past
  `NodeMaxDispatchGrid` in full (5 groups for a maximum of 2).
- Open question 9: a ray tracing `SetProgram` with a zero identifier is
  ignored and leaves the work graph bound, on both drivers.
- Open question 10: without the debug layer the runtime (or both
  drivers) refuses a graph one level past the 32-level depth limit with
  E_INVALIDARG and accepts every G6 limit at its spec value. It also
  refuses a work-graph subobject whose `pExplicitlyDefinedNodes` repeats
  two or more of its `pEntrypoints` (one is accepted), so
  `-wg-limits` lists only the non-entry nodes explicitly.
- Open question 3: the inbox runtime exposes `GetProgramIdentifier` and
  `AddToStateObject` for work graphs but not generic programs (B9). It
  allows work graphs only in EXECUTABLE state objects; collections can
  still supply node libraries. The API has no add-to-existing flag: the
  runtime sets the DDI flag when an addition's work-graph subobject names
  an existing program, and passes the whole graph with new nodes and
  entrypoints first. Nodes in the parent's libraries are included
  automatically, so added nodes must come from a new library (repeating
  one fails with "Name conflict while adding node"). Stock handles a
  node-only addition (new identifier, same index, parent unchanged; min 16,
  max 1024 for the child) but crashes the process with an access violation
  inside `AddToStateObject` when the addition adds an entrypoint, with or
  without the debug layer.
- `WorkGraphLimits.hlsl`'s "Limits" graph reports min 512 and max 131072
  on stock; FeMe reports 1128016 for both, mostly the 32 KiB
  group-shared and record space per launch.
- Cross-group sharing races in stock. With `CrossFeed` dispatched, the
  stock twins of `-wg-launch`, `-wg-inputs` and `-wg-bundle` failed
  intermittently: 8 of 30 package lit runs at `-j 8` and 4 of 40 serial
  runs, and 9 of 80 `-wg-launch` runs at `MinSizeInBytes` (3 of 64 and 1
  of 64 at `MaxSizeInBytes`). `Cross`'s counter sum came up short, no group
  or two groups saw `FinishedCrossGroupSharing` true, `Rec`'s later records
  received `Cross`'s atomics, and once every stock scheduler thread waited
  in `Task_DispatchGraph` forever. Without `CrossFeed`, 64 of 64 runs were
  clean, so stock releases the `globallycoherent` shared record while its
  groups still use it. The stock twins skip `CrossFeed` (F2 and F3 are
  owned-only); afterwards 240 stock and 120 owned stress runs, eight at a
  time, and 12 runs of the work-graph lit tests at `-j 8` all passed.
- `WorkGraphCorpus.hlsl`'s "Corpus" graph reports min 4608 and max 387072
  on stock; FeMe reports 84112 for both.

**Close (slice 7).** Rows A1 and H1 to H4.

- **Exposure.** `WorkGraphsTier` 1.0 is reported by default
  (`BootstrapStub.cpp`), and the work-graph DDIs and EXECUTABLE state
  objects are always installed (`WarpTables.cpp`). The development
  variable and the harness code that set it are removed.
- **Caps (H1).** The caps probe no longer accepts an "E6 (after W5)"
  owner. `WorkGraphsTier` is 1.0 in both columns of the DDI caps and W6
  tables. `-graphics-ddi-caps` matches 37 answers with 7 owned deviations,
  all W7; `-graphics-caps` matches 51 options and 118 formats.
- **Corpus (H2).** `WorkGraphCorpus.hlsl` renders a 64 x 48 image and six
  totals. The `Frame` entry is a broadcasting node over a fixed 8 x 6 grid;
  it writes a gradient and sends:
  - disc pixels to the thread-launch `Disc` node and its
    `NodeShareInputOf` twin `Halo`;
  - stripe pixels to a two-slot coalescing node array (`Stripe0` with 16
    threads, `Stripe1` with 4);
  - tiles with disc pixels to `Tile`, a broadcasting node with an
    `SV_DispatchGrid` of 1 to 3 groups.

  `Disc`'s bright pixels count through the `EmptyNodeInput` node `Core`,
  and a recursive thread-launch entry `Spiral` walks a turning path up to
  15 levels. Every write is an add into a field that cannot carry, or an
  OR, so the result does not depend on scheduling. `wg-corpus` renders
  three scenes seven ways, like `rt-corpus`:
  - each scene from CPU records in one multi-node dispatch;
  - the first scene also through single-node CPU dispatches on a compute
    list, through `MULTI_NODE_GPU_INPUT`, and from a bundle;
  - the second scene through `MULTI_NODE_GPU_INPUT` on a compute list.

  Each render must equal a CPU render of the graph, keep every node busy,
  and match the FNV-1a hash captured from stock. The corpus leaves out
  `FinishedCrossGroupSharing` because of the stock race above. The
  reference twin passed 80 of 80 runs and the owned twin 40 of 40, eight
  at a time.
- **Gap reports (H3).** `feme/docs/WARPW6GapReport.json` lists
  `WorkGraphsTier` as `matches-stock` and row E6 as covered;
  `-graphics-gap-report-w6` now fails any W6 row that is not covered. The
  W4 report's G10 row reads "deferred W7 (0102 heap sizes); enhanced
  barriers and work graphs covered (W6)". The W5 report is unchanged.
- **Deliberate breaks** (each failed as expected and was reverted):
  - restoring the previous caps tables (the E6 deviation and owner) failed
    the owned `-graphics-ddi-caps` twin ("got 0xa, expected 0x0"), both
    `-graphics-gap-report-w6` twins and both `-graphics-gap-report` twins
    (the checked-in reports differ);
  - reporting `WorkGraphsTier` NOT_SUPPORTED again in `BootstrapStub.cpp`
    failed the owned `-graphics-ddi-caps`, `-graphics-gap-report-w6`,
    `-wg-launch` and `-wg-corpus` twins ("Work graphs tier 1.0 failed");
    the reference twins passed.

**Results.** `check-feme` passes all 4760 tests with 0 failures; the
gate removal changed `feme-warp-compiler-test --ddi` (`testRefusedListWork`)
to check that the work-graph list entries validate their arguments and
refuse generic programs. The package lit suite (11414 tests) passes except
the known `private-ordinal-interception`, `public-exports-interception`,
`reference-forwarding` and two stride-2048 record-counter timeouts. The
work-graph lit tests passed 12 runs in a row at `-j 8` after the
`CrossFeed` change, and the 29 including `-wg-corpus` passed 10 more.
`graphics-present-queries`, which failed once on both drivers at
`SetFullscreenState` in an earlier full run, passes alone and in this run;
it competes for the display with other tests and is not affected by E6.

### W6 enhanced barriers

W6 slice 1 closes rows B1 to B5 of the
[W6 finite acceptance list](#w6-finite-acceptance-list-from-stock-warp).
Each mode has an owned and a reference probe twin with analytic oracles,
and every case ends with a device-health check.

**Runtime behavior.** Measured on the inbox runtime at DDI 0110:

- Once a driver reports `EnhancedBarriersSupported`, the runtime never
  calls `pfnResourceBarrier`. It translates every legacy
  `ResourceBarrier` into `pfnBarrier`, so every existing package test now
  runs through the enhanced path.
- A legacy texture transition arrives as one texture barrier in index
  form (`NumMipLevels` 0) that keeps its subresource index or the
  all-subresources marker, with the `LEGACY_*` layouts for copy and
  shader-resource states and `SYNC_ALL` on the `COMMON` side. Legacy
  split transitions become `SYNC_SPLIT` pairs, buffer transitions become
  buffer barriers, and UAV barriers become global barriers.
- All resource creation arrives through the 0109 descriptor with an
  initial layout; buffers carry `UNDEFINED`.
- The runtime refuses to close a list whose barrier targets
  `DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE` (E_INVALIDARG on
  both drivers), so cross-queue handoffs use `COMMON`.

**Design.** Stock folds a barrier group into one serialization point and
ignores layouts and `DISCARD`. FeMe:

- reports `EnhancedBarriersSupported` 1 (B1);
- fills `pfnBarrier` on direct, compute and copy lists, recording one
  ordering point per global, texture, buffer or ranged barrier (B2).
  Bundles still refuse it. Predication does not skip barriers, and
  `DISCARD` leaves contents intact, as `DiscardResource` does;
- maps layouts onto the legacy state history, so lists can mix both
  barrier styles (B3). Render-target, UAV, depth-write, copy-dest and
  resolve-dest layouts are tracked per subresource range. The
  `COMMON`-family, read and `UNDEFINED` layouts are permissive, because
  the common layouts allow copies and reads in any order across lists,
  which the sticky legacy promotion of textures would refuse. A global
  barrier returns buffers to the permissive state. `LayoutBefore` is not
  checked: the history is a safety net, not a validator;
- relaxed casting (B4, W4 row G7) needs no driver change beyond B1: the
  runtime reports it once enhanced barriers are.

**Tests.**

- `-graphics-enhanced-barriers` (B2): barriers over subresource ranges,
  single indices and all subresources of a mipped array; buffer, global
  and legacy UAV barriers between dependent dispatches; `DISCARD` from
  `UNDEFINED` before render-target clears; and legacy and enhanced
  barriers mixed in one list.
- `-graphics-enhanced-layouts` (B3): committed textures created in each
  of nine initial layouts and round-tripped; `COMMON` textures copied and
  read across three lists without barriers; direct use of UAV,
  render-target and depth layouts; `CreatePlacedResource2` and
  `CreateReservedResource2` (one mapped tile); `UNDEFINED` buffers; and
  legacy barriers on layout-created resources and the reverse.
- `-graphics-enhanced-queues` (B5): compute-queue layouts, buffers and
  `COMMON`; global and buffer barriers on the copy queue; `SYNC_SPLIT`
  pairs within one list and across two lists of one submission; a
  direct-to-compute handoff after a fence; and the direct-queue layouts.
- `-graphics-castable-formats` (B4): the owned twin now runs stock's
  checks, and `-graphics-ddi-caps` reports stock's values for both caps.
- `testWarpEnhancedBarrierHistory` (heap unit test): layout tracking per
  subresource range, permissive common and read layouts across batches,
  and buffer and global barriers releasing legacy buffer states.
  `testRefusedListWork` (`feme-warp-compiler-test --ddi`) records
  global barriers, refuses null arrays, unknown types, empty ranged
  barriers, unknown ranged flags and unknown handles, and checks that
  bundles keep the refusing `pfnBarrier`.

Deliberate break: mapping `COPY_SOURCE` to the copy-dest state failed all
three owned modes (queue execution E_INVALIDARG at the first copy-out),
and they passed again after the revert.

Results: the five owned/reference twin pairs pass; the package filter
`admission|quota|dispatch|graphics|barrier|castable|enhanced` passes
241/241; the full package lit passes 11304/11309 with only the known
private-ordinal/public-exports/reference-forwarding failures and the two
stride-2048 load timeouts.

### W6 presentation

W6 slice 2 closes rows A1 to A6 of the
[W6 finite acceptance list](#w6-finite-acceptance-list-from-stock-warp):
an ordinary windowed D3D12 program with a DXGI swap chain on the WARP
adapter runs on FeMe's app-local `d3d10warp.dll`.

**Runtime behavior.** Measured on the inbox runtime at DDI 0110, with the
same results on stock WARP and FeMe:

- The runtime never asks for the DXGI table (type 3) and never calls the
  command-list `Blt` on a D3D12 device. This holds for flip-discard and
  flip-sequential chains, `ResizeBuffers`, `Present1` with dirty rects,
  `SetSourceSize`, `SCALING_NONE`, composition chains, frame-latency
  waitable objects and tearing presents. Every present arrives as the
  command-list `Present` (0051) on the direct queue's list, with
  `pfnPresentCb` left for the driver to call.
- Back buffers are ordinary 0109 creations (render target and shader
  resource flags, no primary or shared flag); the runtime then asks for
  SRGB render-target views of the UNORM back buffers.
- The runtime ignores `BroadcastSrcAllocation` in the present arguments:
  zeroing it changed nothing.
- D3D12 refuses the bitblt-model effects (`DISCARD`, `SEQUENTIAL`) with
  `DXGI_ERROR_INVALID_CALL` before reaching the driver. The WARP adapter
  has no outputs, so `SetFullscreenState(TRUE)` returns
  `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE` and `GetContainingOutput` returns
  `DXGI_ERROR_UNSUPPORTED`. `GetFrameStatistics` returns
  `DXGI_ERROR_FRAME_STATISTICS_DISJOINT`. `ResizeBuffers` keeps the
  chain's colour space.

**Design.**

- `pfnPresent` (A2) fills `D3D12DDI_PRESENT_0051` from the back buffer's
  own kernel allocation (`getWarpPresentAllocation` in the heap) and calls
  `pfnPresentCb` on the queue's kernel context. The present is in place
  and adds no list work: `ExecuteCommandLists` already queues a GPU wait
  on the queue's completion fence, so the kernel present follows earlier
  queue work. Redirected presents (a destination resource) refuse with
  E_NOTIMPL, and a flip flag without a blit refuses with E_INVALIDARG.
- `GetPresentPrivateDriverDataSize` returns 0 (A4).
- The DXGI 1.4 table (A1) keeps stock's null entries (the DXGI `Present`,
  multiplane-overlay and duration entries). Gamma caps, resource
  priority, residency queries and residency trim answer as stock does;
  display mode, rotation, the two blits, shared-resource resolve,
  offer/reclaim and `Present1` refuse with E_NOTIMPL.
- The command-list `Blt` (A3) records an unscaled, unrotated copy between
  copy-compatible formats through the texture-copy path. Resolves,
  stretching and rotation refuse with E_NOTIMPL, inverted rectangles with
  E_INVALIDARG, and empty rectangles are no-ops. It is published on
  direct lists only.
- Back buffers (A5) use the ordinary resource path. SRGB render-target
  views of UNORM back buffers are admitted as a view-format
  compatibility, so flip chains render in R8G8B8A8_UNORM (with SRGB
  views), B8G8R8A8_UNORM, R10G10B10A2_UNORM and R16G16B16A16_FLOAT.

**Tests.** The `-graphics-present-*` twins create a real window. Each
frame clears the current back buffer and draws a triangle with a
per-frame palette, copies the back buffer to a readback buffer, presents,
calls `DwmFlush`, captures the window's client area with `PrintWindow`
and checks both images texel by texel against the analytic frame
(triangle or clear colour, skipping texels on the triangle's edges, with
SRGB encoding where the view needs it, and the compositor's SRGB
encoding of linear float back buffers in the window). Lit runs these tests only with the `interactive-desktop`
feature (an interactive session with an input desktop and DWM
composition); without it they report UNSUPPORTED.

- `-graphics-present-flip` (A2, A5, A6): both flip effects in the six
  format and view combinations, four frames each.
- `-graphics-present-resize` (A5): `ResizeBuffers` to new sizes, buffer
  counts and formats, including the keep-current-size form, with frames
  after each resize.
- `-graphics-present-blt` (A5): the bitblt effects refuse on both
  drivers; a flip-sequential chain on the same window then presents.
- `-graphics-present-queries` (A6): an R16G16B16A16_FLOAT chain with a
  frame-latency waitable object and tearing presents, fullscreen and
  output queries, rotation, scRGB colour space, a composition chain, a
  test present and the last present count.
- `warp-table-contract` (`feme-warp-table-tests`, A1): table size, null
  and non-null entries, gamma caps, residency answers and the refusing
  blit.
- `testWarpCompilerDDIs` (`feme-warp-compiler-test --ddi`, A2 and A3):
  `Blt` copies, empty, inverted, stretched, rotated and resolve cases and
  null arguments; `Present` refuses a null queue and reports a back
  buffer multiplicity of 1.

Deliberate breaks:

- `pfnPresent` refusing every present failed all four owned modes
  (`Present` returned `DXGI_ERROR_DEVICE_REMOVED`).
- Refusing the SRGB back-buffer view failed the owned flip and resize
  modes; blt and queries, which use no SRGB view, passed.
- Zeroing `BroadcastSrcAllocation` and dropping the queue's wait on its
  completion fence both still passed. The runtime ignores the first, and
  DWM samples the shared back buffer after the work completes, so the
  window capture cannot see the missing order. The wait stays, as the
  kernel present contract requires.

All breaks were reverted and the owned modes passed again.

Results: the four owned/reference twin pairs pass; the package filter
`admission|quota|dispatch|graphics|barrier|castable|enhanced|present`
passes 249/249; the full package lit passes 11313/11318
with only the known private-ordinal/public-exports/reference-forwarding
failures and the two stride-2048 load timeouts.

### W6 SM 6.6

W6 slice 3 closes rows C1 to C9 of the
[W6 finite acceptance list](#w6-finite-acceptance-list-from-stock-warp),
and with them W4 rows B9 and B10. FeMe reports shader model 6.6
(W6-D1) and the three 64-bit atomic caps and
`DerivativesInMeshAndAmplificationShadersSupported`, as stock does.

**Stock behavior.** Measured through the public API on stock WARP:

- `ddy_fine` gives -0.0, not +0.0, on the bottom row of a quad when the
  function does not depend on y.
- Typed 64-bit atomics work on R32G32_UINT views of R32G32_UINT
  resources, and the float bitwise atomics on R32_FLOAT views.
- The runtime refuses a `WaveSize` outside the reported
  `WaveLaneCountMin` and `WaveLaneCountMax` (4 on both drivers) at
  pipeline creation, before the driver sees the shader.

**Design.**

- C1: DXC emits `CreateHandleFromBinding` and `AnnotateHandle` for every
  6.6 shader. FeMe already raised them; the slice adds the twins that run
  them in every stage.
- C2: a heap-indexed shader reports a binding requirement with count 0
  for each heap class it indexes. The bootstrap then appends one binding
  per slot of the bound heap in the sentinel space
  `FeMeWarpDescriptorHeapSpace`, resolved from the live slot at
  execution, so heap indexing costs one binding per heap slot. Slots that
  are empty or hold another class's view read as null descriptors. The
  runtime gathers these entries into per-class logical heaps that
  `CreateHandleFromHeap` indexes with per-lane bounds checks.
- C3 and C8: the 64-bit atomics raise to `atomicrmw` and `cmpxchg` on i64
  pointers into raw, structured, typed and groupshared memory. The float
  bitwise atomics raise to the same operations on the float's bit
  pattern, so signed zeros and NaNs compare by bits.
- C4: `Pack4x8` and `Unpack4x8` raise to shifts, clamps and sign or zero
  extensions.
- C5: `IsHelperLane` was folded to false. It now lowers to the live
  mask and the entry helper mask: a lane is a helper when it is live and
  either masked off for side effects or a helper at entry. SIMDize
  computes the entry helper mask as the entry mask minus the side-effect
  mask.
- C6: FeMe honors `hlsl.wavesize`; with four-lane waves, the runtime
  only lets `WaveSize(4)` through.
- C7: derivatives and implicit-LOD sampling in compute, mesh and
  amplification shaders are allowed when the entry's shader model, which
  DXIL metadata raising records as `feme.dxil.shader_model`, is 6.6 or
  later. Quads are 2x2 tiles of the group when the X and Y thread counts
  are both even, and four consecutive flattened threads otherwise, as
  D3D specifies. `CalculateLevelOfDetail` now raises too. Mesh pipelines
  without a pixel shader and render targets are admitted.
- C9: `SHADER_MODELS` and `HighestShaderModel` report 6.6. The owned caps
  deviation tables lose their mesh-derivative entry.

**Tests.** Each mode has an owned and a stock-reference twin
(`os-routed-warp-compiler-{owned,reference}-graphics-sm66-*`), compiled
at 6.6 from `GraphicsSM66.hlsl` and checked against an analytic model:

- `sm66-handles` (C1) and `sm66-heap` (C2): raw, structured and typed
  buffer SRVs, a texture `Load`, a constant buffer, point and linear
  `SampleLevel` and `GetDimensions`, in compute and in a vertex and pixel
  draw. The heap mode adds a heap-indexed UAV and a pixel shader that
  picks samplers by a non-uniform heap index.
- `corpus-sm66`, `bindings-sm66`, `topologies-sm66` and
  `cached-pso-sm66` rerun existing modes with their fixtures compiled at
  6.6.
- `sm66-atomic64` (C3): add, min, max, and, or, xor, exchange and
  compare-exchange on raw, structured, groupshared, typed texture and
  buffer and heap-indexed resources, with the originals each lane gets
  back.
- `sm66-pack` (C4): the four pack modes and the 32- and 16-bit unpacks.
- `sm66-helper` (C5): the helper lanes of a one-pixel quad, read through
  `QuadReadAcrossX`, `Y` and `Diagonal`, with their stores discarded;
  vertex and compute lanes are never helpers.
- `sm66-wave-size` (C6): sizes 4 to 128; only 4 is accepted.
- `sm66-derivatives` (C7): fine and coarse derivatives, implicit-LOD
  `Sample`, `SampleBias` and `CalculateLevelOfDetail` on 2x2 quads, and
  derivatives and `Sample` on linear quads in compute, mesh and
  amplification shaders, with the amplification payload.
- `sm66-float-atomics` (C8): compare-store, compare-exchange and
  exchange on raw, structured, groupshared, typed and heap-indexed
  targets, with signed zeros and NaN bit patterns.
- `-graphics-caps`, `-graphics-ddi-caps` and `-graphics-gap-report` (C9).
- feme-opt lit tests: `dxil-raise-sm66-ops.ll` (pack, unpack and
  `CalculateLevelOfDetail` raising), `dxil-raise-metadata-sm66-derivatives.ll`
  (the shader model and quad attributes),
  `dxil-resource-lowering-sm66-derivatives.ll` (implicit derivatives in
  compute and mesh only at 6.6) and `is-helper-entry-helper.ll`.
- `warp-compiler-samplers.hlsl` (`--dxil-native-heaps`): heap entries
  through the compiler ABI, and an empty heap reading null descriptors.

Deliberate breaks:

- C1: skipping the binding's lower-bound subtraction when raising handles
  made every `sm66-handles` read 0.
- C2: numbering heap entries from 1 failed `sm66-heap` with an invalid
  heap entry in compute and graphics.
- C3: making the raw and typed 64-bit adds subtract failed
  `sm66-atomic64` on the raw, texture and typed buffer adds.
- C4: reversing the pack byte order failed `sm66-pack`.
- C5: making the entry helper mask empty failed `sm66-helper` on the
  `QuadReadAcross*` reads.
- C6: reporting eight-lane waves let `WaveSize(8)` through, which failed
  `sm66-wave-size`. Dropping only the compiler's wave-size attribute
  still passed, because the runtime refuses the other sizes first.
- C7: dropping the quad attribute failed `sm66-derivatives` on fine
  derivatives, `CalculateLevelOfDetail` and the implicit-LOD samples.
- C8: refusing float atomic targets failed `sm66-float-atomics` at
  pipeline creation.

All breaks were reverted and the owned modes passed again.

Results: the sixteen new twins, the eight `-sm66` rerun twins and the
caps twins pass; the package filter
`admission|quota|dispatch|graphics|barrier|castable|enhanced|present|sm66`
passes 273/273; the full package lit passes 11337/11342 with only the
known private-ordinal/public-exports/reference-forwarding failures and
the two stride-2048 load timeouts; check-feme passes 4649 tests.

### W6 SM 6.7

W6 slice 4 closes rows D1 to D6 of the
[W6 finite acceptance list](#w6-finite-acceptance-list-from-stock-warp),
and with them the deferred execution half of W4 row A12. FeMe reports
shader model 6.7 (W6-D1), `AdvancedTextureOpsSupported` and
`WriteableMSAATexturesSupported`, as stock does. The OPTIONS13 fields and
the 0102 heap sizes stay in W7 (W6-D3).

**Stock behavior.** Measured through the public API on stock WARP:

- The runtime only creates a multisampled UAV when the resource also
  allows render targets, even when it is never bound as one.
- Dynamic texel offsets wrap: `Load` and the sample operations keep the
  low four bits of each component as a signed value, and `Gather` and
  `GatherRaw` keep the low six bits.
- The runtime refuses device creation when `AdvancedTextureOpsSupported`
  is reported without shader model 6.7.

**Design.**

- D1: `TextureGatherRaw` raises to a gather that returns the raw texel
  bits (16, 32 or 64 bits wide). `SampleCmpLevel` raises to an explicit
  LOD compare sample. Non-constant offsets are allowed; CPU resource
  lowering wraps them with `shl` and `ashr` by 28 (26 for gathers), and
  an undefined component is 0. Implicit 2D samples with a non-zero offset
  take the generic path with synthesized derivatives, and an implicit LOD
  with zero derivatives is -inf. Integer-format views may use `Sample`,
  `SampleBias` and `SampleGrad`, which lower to the integer image samples.
- D2: `TextureStoreSample` raises to a per-sample image store when every
  component is written; a partial mask stays unraised and is refused.
  The bootstrap accepts multisampled UAV descriptors, records their sample
  count, and the runtime stores into and loads from the addressed sample.
- D3: `QuadVote` raises to `QuadAny` and `QuadAll` over the four lanes of
  each quad, using the same quad layout as the quad reads.
- D4: DXIL metadata raising marks every pixel entry without
  `WaveOpsIncludeHelperLanes` with `feme.wave.exclude-helper-lanes`.
  SIMDize removes helper lanes from the wave mask of such entries, and
  keeps them for entries that carry the attribute.
- D5: the bootstrap already translated
  `D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR` and
  `D3D12_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES` into the compiler ABI's
  sampler flags for descriptor and static samplers, but the runtime only
  passes the flags to the driver at shader model 6.7. Reporting 6.7 makes
  them execute; no new code was needed.
- D6: `SHADER_MODELS` and `HighestShaderModel` report 6.7. The owned caps
  deviation tables in `WarpGraphicsCorpusProbe.cpp` and the W4 gap
  report lose their advanced texture ops and writeable MSAA entries.

**Tests.** Each mode has an owned and a stock-reference twin
(`os-routed-warp-compiler-{owned,reference}-graphics-sm67-*`), compiled
at 6.7 from `GraphicsSM67.hlsl` and checked against an analytic model:

- `sm67-texture-ops` (D1): 16-, 32- and 64-bit `GatherRaw`,
  `SampleCmpLevel` with point and linear comparison samplers at explicit
  LODs, dynamic offsets outside [-8, 7] on `Load`, `SampleLevel`,
  `SampleGrad`, `SampleCmpLevel`, `Gather` and `GatherRaw`, and UINT
  `Sample`, `SampleBias`, `SampleLevel` and `SampleGrad`.
- `sm67-msaa-uav` (D2): every sample of 4x `RWTexture2DMS` and
  `RWTexture2DMSArray` UAVs is stored, read back by another thread, and
  read again through multisampled SRVs in a second dispatch.
- `sm67-quad-vote` (D3): `QuadAny` and `QuadAll` over per-lane patterns
  in compute quads, in a pixel shader, and over helper lanes.
- `sm67-helper-lanes` (D4): `WaveActiveCountBits` and `WaveActiveSum`
  in a one-pixel quad with and without `WaveOpsIncludeHelperLanes`.
- `-graphics-sampler-flags` (D5): the owned twin now runs its static and
  descriptor sampler cases instead of the refusal path.
- `-graphics-caps`, `-graphics-ddi-caps` and `-graphics-gap-report` (D6).
- feme-opt lit tests: `dxil-raise-sm67-ops.ll` (quad votes, raw gathers,
  `SampleCmpLevel`, full and partial `TextureStoreSample` and integer
  `SampleBias` raising), `dxil-raise-metadata-helper-lanes.ll` (the
  helper-lane attribute) and `dxil-resource-lowering-sm67.ll` (offset
  wrapping, per-sample stores and integer samples). The existing
  resource-lowering tests that expected dynamic offsets to be refused now
  check the wrapped offsets.

Deliberate breaks:

- D1: dropping the offset wrap failed `sm67-texture-ops` on the
  out-of-range offsets.
- D2: forcing the sample index to 0 failed `sm67-msaa-uav` on the
  multisampled loads.
- D3: swapping `QuadAny` and `QuadAll` failed `sm67-quad-vote`.
- D4: never excluding helper lanes failed `sm67-helper-lanes`
  (`WaveActiveCountBits` gave 4, not 1).
- D5: dropping `NON_NORMALIZED_COORDINATES` failed
  `-graphics-sampler-flags` on the descriptor samplers.
- D6: restoring the slice 3 caps (6.6, no advanced texture ops or
  writeable MSAA) failed `-graphics-caps` and `-graphics-ddi-caps`.
  Removing only 6.7 made device creation fail, as described above.

All breaks were reverted and the owned modes passed again.

Results: the eight new twins and the caps, sampler-flags and corpus
twins pass; the package filter
`admission|quota|dispatch|graphics|barrier|castable|enhanced|present|sm66|sm67|sampler`
passes 4809/4809; the full package lit passes 11345/11350 with only the known private-ordinal/public-exports/reference-forwarding failures and the two stride-2048 load timeouts; warp-compiler lit passes 25/25; check-feme passes 4639 tests with no failures (13 feme-run admission tests that only checked rejection of dynamic texel offsets were removed, the nine bias-LOD runtime unit tests now use unit derivatives because a zero-derivative implicit LOD is -inf, and the UnsupportedOps unit tests now expect dynamic offsets to be admitted).

### W6 SM 6.8

W6 slice 5 closes rows E1 to E5 of the
[W6 finite acceptance list](#w6-finite-acceptance-list-from-stock-warp).
FeMe reports shader model 6.8 (W6-D1), `SampleCmpGradientAndBiasSupported`
and `ExtendedCommandInfoSupported`, as stock does. Work graphs (E6) followed
W5 (W6-D2), so slice 5 reported `WorkGraphsTier` NOT_SUPPORTED; since E6
FeMe reports tier 1.0 like stock ([W6 E6 work graphs](#w6-e6-work-graphs)). The OPTIONS13
fields and the 0102 heap sizes stay in W7 (W6-D3).

**Stock behavior.** Measured through the public API on stock WARP:

- The runtime accepts shader model 6.8 with `WorkGraphsTier`
  NOT_SUPPORTED: device creation succeeds and every 6.8 pipeline other
  than work graphs is created.
- The runtime checks `WaveSize` ranges against the driver's
  `WaveLaneCountMin` and `WaveLaneCountMax` (4 on both drivers) before the
  driver sees the pipeline. Ranges that exclude 4 fail with E_INVALIDARG,
  and ranges that contain 4 run with four-lane waves.
- `SV_StartVertexLocation` is the draw's `BaseVertexLocation` for indexed
  draws and `StartVertexLocation` otherwise; `SV_StartInstanceLocation` is
  `StartInstanceLocation`. `SV_VertexID` and `SV_InstanceID` exclude both.

**Design.**

- E1: `SampleCmpBias` and `SampleCmpGrad` raise to compare samples with a
  bias or explicit gradients, an offset and a MinLOD clamp. CPU resource
  lowering computes the LOD as for `SampleBias` and `SampleGrad`, clamps
  it, and selects the mip for the comparison.
- E2: metadata raising and stage canonicalization map the start-location
  system values (ops 256 and 257) to two extra vertex inputs. The prepared
  draw carries `ShaderBaseVertex` and `ShaderBaseInstance`, which the
  runtime fills from the direct and indirect draw arguments.
- E3: metadata raising reads the ranged wave-size tag (23) as
  `min,max,preferred`. FeMe runs four-lane waves, which is inside every
  range the runtime admits.
- E4: `BarrierByMemoryType` and `BarrierByMemoryHandle` raise to the same
  group, device or all-memory barriers as `Barrier` (op 80), in the
  `_with_group_sync` form when the `GroupSync` flag is set. Scope flags
  only narrow visibility, so the raised barrier is at least as strong as
  requested. The handle form erases its handle when nothing else uses it,
  because an unused `dx.resource.casthandle` result is an aggregate that
  SIMDize cannot widen.
- E5: `SHADER_MODELS` and `HighestShaderModel` report 6.8, and the
  bootstrap answers SHADER_MODEL_6_8_OPTIONS_0110. The owned caps
  deviation tables in `WarpGraphicsCorpusProbe.cpp` and the W4 gap report
  lose their `SampleCmpGradientAndBias`, `ExtendedCommandInfo` and
  `HighestShaderModel` entries; `WorkGraphsTier` stays a documented
  deviation.

**Tests.** Each mode has an owned and a stock-reference twin
(`os-routed-warp-compiler-{owned,reference}-graphics-sm68-*`), compiled
at 6.8 from `GraphicsSM68.hlsl` and checked against an analytic model:

- `sm68-sample-cmp` (E1): `SampleCmpBias` in a pixel shader at biases -1,
  0 and 1, with an offset and with a MinLOD of 2, and `SampleCmpGrad` in a
  compute shader with gradients of one, two and four texels, with an
  offset and with a MinLOD of 1. Each case compares against the texel's
  value and the value plus 0.5.
- `sm68-start-location` (E2): direct, indexed, indirect and indexed
  indirect draws with non-zero start vertices, base vertices and start
  instances.
- `sm68-wave-size-range` (E3): `[WaveSize(4, 16, 8)]` and
  `[WaveSize(4, 64)]` run with four-lane waves; `[WaveSize(8, 16)]` and
  `[WaveSize(16, 128, 32)]` are refused and the device stays usable.
- `sm68-barriers` (E4): values exchanged between waves through
  groupshared memory and the UAV across the group-synchronizing barriers,
  and the non-synchronizing forms.
- `-graphics-caps`, `-graphics-ddi-caps` and `-graphics-gap-report` (E5).
- feme-opt lit tests: `dxil-raise-sm68-ops.ll` (ops 244, 245, 254 and
  255), `dxil-raise-metadata-wave-size-range.ll` (tag 23),
  `dxil-canonicalize-stage-sm68.ll` (ops 256 and 257) and
  `dxil-resource-lowering-sm68.ll` (the bias and gradient compare
  samples).

Deliberate breaks:

- E1: dropping the bias and the gradient clamp failed `sm68-sample-cmp`.
- E2: leaving `ShaderBaseVertex` and `ShaderBaseInstance` at 0 failed
  `sm68-start-location`.
- E3: ignoring tag 23 is not detectable, because the runtime refuses the
  ranges that exclude 4 and FeMe's default is four lanes. Resolving each
  range to its maximum as a required size failed `sm68-wave-size-range`
  (wave size 4 conflicts with the required 16).
- E4: making every barrier non-synchronizing failed `sm68-barriers` on
  the exchanged values.
- E5: reporting 6.7 again failed `-graphics-ddi-caps`
  (`HighestShaderModel` 0x67) and every 6.8 pipeline (E_INVALIDARG).

All breaks were reverted and the owned modes passed again.

Reporting 6.8 makes the runtime query SHADER_MODEL_6_8_OPTIONS, so the
owned bootstrap gate in `WarpPrototypeProbe.cpp` now expects 25 caps
calls rather than 24.

Results: the eight new twins and the caps, ddi-caps and gap-report twins pass; the package filter
`admission|quota|dispatch|graphics|barrier|castable|enhanced|present|sm66|sm67|sm68|sampler`
passes 4817/4817; the full package lit passes 11353/11358 with only the known private-ordinal/public-exports/reference-forwarding failures and the two stride-2048 load timeouts; warp-compiler lit passes 25/25; check-feme passes 4643 tests with no failures.

### W6 caps, corpus, gap report and close

W6 slice 6 closes rows F1 to F3 of the
[W6 finite acceptance list](#w6-finite-acceptance-list-from-stock-warp)
and audits every W6 row. Each row now names its test or its deferral.

**Caps audit (F1).** Every owned deviation in the caps probe now names
the milestone that owns it, and only W5, W7 and "E6 (after W5)" were
accepted; E6's close removed the E6 owner, so only W7 remains. Both `-graphics-caps` and `-graphics-ddi-caps` fail when a
deviation has no owner, and when an entry carries an owner but its answer
matches stock (a stale deferral). The audit found no W6 entries left to
remove. The remaining deviations from stock are:
- `FEATURE_LEVELS.MaxSupportedFeatureLevel`, 11_1 rather than 12_1 (W7);
- `OPTIONS21.WorkGraphsTier`, NOT_SUPPORTED rather than 1.0 (E6, after
  W5). E6's close removed it; the W6 report now lists it as
  `matches-stock`;
- the three OPTIONS13 fields `UnrestrictedBufferTextureCopyPitchSupported`,
  `UnrestrictedVertexElementAlignmentSupported` and
  `InvertedViewportHeightFlipsYSupported`, 0 rather than 1 (W7, W6-D3);
- the three OPTIONS19 heap sizes `MaxSamplerDescriptorHeapSize`,
  `MaxSamplerDescriptorHeapSizeWithStaticSamplers` and
  `MaxViewDescriptorHeapSize`, 4000, 4000 and 1000000 rather than
  0x200000 (W7, W6-D3);
- `OPTIONS5.RaytracingTier`, NOT_SUPPORTED rather than 1.1 (W5). W5's
  close removed it; the W6 report now lists it as `matches-stock`.

`-graphics-caps` matches stock on 50 options and 118 formats, with the
two OPTIONS13 fields it checks deferred. `-graphics-ddi-caps` matches 36
answers and lists 8 owned deviations, each with its owner. Since E6's
close it matches 37 answers with 7 owned deviations, all W7.

**Gap report (F3).** `feme/docs/WARPW6GapReport.json` follows the W4
report. It lists 29 capabilities that W6 depends on, with FeMe's value,
stock's value, a status and the row:
- the Display support bit of the six display formats;
- the enhanced-barrier and relaxed-casting options;
- the 64-bit atomic options;
- the wave lane counts;
- the mesh-derivative option;
- the SM 6.7 and 6.8 options;
- `HighestShaderModel`;
- the deviations above.

Each status is `matches-stock` or `deferred` with the owner. The report
also lists every W6 row. E6 read "deferred after W5 (W6-D2)" until E6's
close; every row now reads covered.

`os-routed-warp-compiler-{owned,reference}-graphics-gap-report-w6`
regenerate the report and require a byte match. They fail on:
- a live answer that differs from the JSON;
- a deviation without an accepted owner;
- a row that is not covered (until E6's close, a row other than E6).

The W4 report's G10 row now reads "deferred W7 (0102 heap sizes); enhanced
barriers and work graphs covered (W6)".

**Corpus (F2).** `--graphics-corpus` gains a `corpus-w6` mode
(`GraphicsCorpusW6.hlsl`, shader model 6.8). It uses a root signature that
indexes both descriptor heaps directly, plus a compute root. Its outputs
are compared exactly with hashes captured from stock. Its scenes are:
- `display-formats`: the four display formats as render targets, with
  an SRGB view, ramps through each encoding and RGBA16F values outside
  [0, 1].
- `layout-deferred`: a G-buffer pass into targets created with initial
  layouts and castable formats, then enhanced barriers.
  - A compute filter reads the albedo through a relaxed-cast R32_UINT
    view.
  - The filter shares a tile through groupshared memory across
    `Barrier` memory-type and handle barriers.
  - It packs with `pack_clamp_u8` and `unpack_u8u32`.
  - It runs at `WaveSize(4, 16)`.
- `heap-materials`: textures and samplers chosen by a non-uniform heap
  index.
  - Raw gathers use dynamic offsets outside [-8, 7].
  - `QuadAny`, `QuadAll` and `IsHelperLane` mark quads.
- `visibility-atomics`: a visibility buffer built with 64-bit
  `InterlockedMin` on an R32G32_UINT UAV.
  - Pixel counts use 64-bit raw adds and maxima.
  - Each triangle is recorded once with
    `InterlockedCompareStoreFloatBitwise`.
- `msaa-uav`: a compute pass rewrites every sample of a 4x target
  through `RWTexture2DMS` before the resolve.
- `shadow-start`: a shadow map is rendered into a depth target created
  with an initial layout. Receivers are placed by
  `SV_StartVertexLocation` and `SV_StartInstanceLocation` and compare
  against it with `SampleCmpBias`, `SampleCmpGrad`, and
  `SampleCmpLevel` with a dynamic offset.
- `mesh-derivatives`: derivatives and implicit-LOD samples of a mipped
  texture in amplification and mesh shaders.

Presentation is not in the corpus: the present twins already check every
frame on screen and in a readback. Each scene requires a minimum number of
distinct output values, so an empty frame cannot pass.

**Findings.**
- **Dead heap handles (FeMe bug, fixed).** The implicit-LOD `Sample`
  lowering left its texture and sampler `handlefromheap` calls behind
  unused. With a non-uniform heap index those calls are divergent, and
  `feme-cpu-simdize` refused the shader. The lowering now erases them, as
  the other image paths already did. Covered by
  `resource-lowering-nonuniform-index.ll` and `heap-materials`.
- **sRGB rounding near a tie (not matched, W7).** Stock encodes linear
  160/255 as sRGB 207. The exact value is 207.515, and FeMe gives 208.
  The scene uses 150/255 (201.64) instead. The ramps in
  `display-formats` match stock exactly.
- **Root table before root signature (stock crash).** Stock WARP takes an
  access violation in `UMContext::SetDescriptorTable` when a list sets a
  graphics root descriptor table before any graphics root signature.
  D3D12 does not allow this, so the probe now sets the root signature
  first.

**Deliberate breaks** (each failed as expected and was reverted):
- removing the lowering fix failed `resource-lowering-nonuniform-index.ll`;
  before the fix, owned `corpus-w6` failed `heap-materials` with the
  divergent-call error;
- changing a `msaa-uav` golden failed both `corpus-w6` twins;
- marking F2 as a gap in the W6 JSON failed both `gap-report-w6` twins;
- removing the owner of `WorkGraphsTier` failed both `ddi-caps` twins (E6's
  close removed the deviation; its deliberate breaks are in
  [W6 E6 work graphs](#w6-e6-work-graphs));
- giving `EnhancedBarriersSupported`, which matches stock, an owner failed
  both `ddi-caps` twins as a stale deferral.

The reference twins of the corpus do not load FeMe; they fail only on
the golden break.

Results:
- the package lit filter `graphics-(caps|ddi-caps|gap-report|corpus)`
  passes 18/18;
- the full package lit passes 11357/11362, with only the known
  private-ordinal, public-exports and reference-forwarding failures and the
  two stride-2048 load timeouts;
- warp-compiler lit passes 25/25;
- check-feme passes 4643 tests with no failures.

Every W6 row is Covered: E6 closed on 2026-12-19
([W6 E6 work graphs](#w6-e6-work-graphs)), and W6 is complete.

Root-signature lifecycle, pipeline admission, indirect signature admission
and compute root binding check the live root registry. Shader creation and
destruction check live registration and device ownership. Pipeline sizing
and creation check each non-null shader handle, and creation pins the
shader through compiled pipeline acquisition. Pipeline destruction and
binding check live pipeline ownership; recording retains compiled compute
state independently. Blend, depth-stencil, and rasterizer state handles
are checked for live registration, device ownership, and object type before
graphics pipeline admission reads them. Command pool, recorder, command-list
and queue callbacks also look up live handles before accessing runtime-supplied
private storage. Fence callbacks retain no private identities or storage;
they validate arguments and paired per-device liveness while
the runtime/KMD owns synchronization. Heap creation and import reject shared
output addresses and attempts to reuse a live heap or resource address
for either output. The runtime still owns that storage and must keep it
alive across valid callbacks.

The Microsoft D3D12 conformance corpus remains blocked: current
binding/indirect/query fixtures require a newer device interface; a
historical pin fails at command-list interface selection on both routes.
`AllocationInfo` passes on stock WARP but requires input layouts and
graphics PSO support on FeMe. The independent vkd3d-proton native D3D12
suite runs on inbox WARP and verifies FeMe fence values, timestamps,
root-signature creation and limits, indirect root constants and
descriptors, whole-buffer cross-queue copies, and scoped buffer/texture
region copies and queue handoffs. Both routes pass the timestamp
resolve-before-rewrite case, general allocation info, strict small-texture
sizing and legacy 4 KiB suballocation. The packaged small-placement control
copies between two mipmapped arrays in one 64 KiB heap and checks the
subresource bytes and transfer padding. This does not enable Tight Alignment.
The native suite's general footprint
method still fails the unsupported 4x MSAA row: inbox D3D12 checks the
advertised quality levels before computing the footprint. Its general
descriptor-heap method hits the unsupported CPU-only RTV heap. Keep
those failures separate from the passing headless cases.

Unbounded shader arrays can use finite descriptor tables. The declaration
starts in one compatible range; recording bounds its extent by the range
and heap. Both routes pass the independent SM5.1 and DXIL sampler-table
tests and the packaged Root Signature 1.0/1.1 all-class tests. This does not
relax coverage of finite declarations or close static-sampler mode validation.
Both routes also pass mixed structured-buffer and image SRV tables in
SM5.1 and DXIL. The SM5.1 route requires lowering the two-result integer
multiplies emitted by inbox conversion before widening divergent code.

Both routes admit stream-output statistics heaps and resolve two zero
64-bit counters per stream for headless direct-list intervals without
stream-output draws. Typed slot validation, partial cross-queue resolves,
guard bytes, replay and held lifetime are covered. Emitting and counting
stream-output primitives was W3 graphics work, now covered by W3 rows C7
and E3.

Direct and compute lists support full and rectangular typed UAV clears across
all 26 admitted formats, including typed buffers and all admitted texture
dimensions. UINT clears copy the low channel bits without numeric conversion;
FLOAT clears convert the eight admitted FLOAT/UNORM formats. Both routes verify
selected mips, layers or W slices, predication, CPU descriptor snapshot
lifetime, replay and guarded readback. Structured UINT clears repeat the first
DWORD across each record, use DWORD-relative rectangles and leave counters
untouched; 4/12/16/32/2048-byte controls cover ordinary and held execution.
Direct and compute lists
also clear whole raw UAV views or view-relative DWORD rectangles with the
first uint DWORD. Both routes verify an aligned nonzero-offset overlay,
disjoint and overlapping rectangles, and unchanged bytes outside them.
The independent SM5.1 and DXIL buffer bounds cases pass on both routes:
raw vector stores write the in-bounds DWORDs even when the tail of the
store falls outside the view. Structured stores retain whole-write checks.
The public SM5.1 raw UAV load controls likewise preserve in-view DWORDs
and return zero for out-of-view DWORDs on direct and compute lists.

Owned and stock packaged fence controls also establish that releasing
the last reference to an unsignaled fence wakes its CPU event and
unblocks a waiting compute queue without device removal, even when a
separately gated producer has a pending signal on that fence. The
producer stays blocked until its own gate opens. Same-device
shared-fence imports also retain the fence after closing the exported
handle and dropping the exporter; CPU and queue signals through one
import are visible to the other. A CPU rewind is visible through both
imports and holds a new consumer wait until a gated producer queue signals
again. The independent shared multi-fence and signal-availability cases,
GPU fence signaling, and legacy texture-barrier smoke case pass on both
routes; this does not close the remaining removal and state-history matrices.

A compute producer can explicitly transition a placed buffer to COPY_DEST
and upload it, then signal a direct consumer. Both routes verify decay
to COMMON and implicit promotion to COPY_SOURCE on the nonaliased
placement, with a split transition across lists on the other placement.

Placed NV12, P010 and P016 copy handoffs now start on a nonresident,
high-priority non-RT/DS heap. The copy queue waits on the
`DENY_OVERBUDGET` residency fence before uploading; the direct queue then
checks copied bytes, padding and shader views. Both routes pass without
establishing eviction behavior under pressure.

### W8 finite acceptance list (from stock WARP)

**W8 closed 2026-12-22; F3 is externally blocked (W8-D3).** W8 brings FeMe to the shader model 6.9 and 6.10
contract of the preview stock WARP (`Microsoft.Direct3D.WARP`
1.65535.20-preview with Agility 1.721.3-preview). The list is derived from
the stock source: the caps in `UMDriver\Adapter.cpp` and the DXIL 1.9 and
1.10 op table in `JIT\ShaderInstructions.cpp` (5666-5761). Citations are
file:line in `src\warp\warp10`. Rows are assigned to phases:

1. **DX-A**: DDI negotiation to 0122, the new caps types, SM 6.9/6.10
   reporting, long vectors and the DXIL 1.9/1.10 ops that need no new
   object model.
2. **DX-B**: linear algebra (ops 322-342, the LinAlg DDI table and its tier).
3. **DX-C**: shader execution reordering (HitObject ops 262-289, 317, 321),
   opacity micromaps, `RaytracingTier` 1.2 and OPTIONS_0118.
4. **DX-D**: work graphs tier 1.1 (mesh nodes).
5. **DX-E**: close. Flip the defaults, reconcile the caps deviations, and run
   the stock twins and public-API execution once the preview runtime can
   load.

Cluster acceleration structures (`RaytracingTier` 2.0) are out of scope.
The preview stock binary is built without them.

**Decisions.**

- **W8-D1: development gate.** Until DX-E, every new answer was reported
  only when `FEME_WARP_EXPERIMENTAL_SM610=1`. These answers include DDI
  versions past 0110, the new caps types and shader models 6.9 and 6.10.
  This followed the W5 precedent. DX-E removed the gate, so a build with the
  preview headers reports them by default.
- **W8-D2: preview DDI headers.** The installed SDK headers (10.0.28000)
  stop at DDI 0119. They lack the 0120 shader model 6.9/6.10 release tokens,
  the 0121 and 0122 types and the linear algebra types. These come from the
  preview WDK NuGet package, through the
  `FEME_WARP_PREVIEW_DDI_INCLUDE_DIR` cache path. Without the
  headers, the 0111-0122 code compiles out (`FEME_WARP_DDI_0122` undefined).
  FeMe then negotiates only 0110 and never reports 6.9 or 6.10.
- **W8-D3: twin blocker.** Running the preview stock WARP through the real
  runtime needs the preview Agility SDK, which needs Developer Mode. This
  machine has Developer Mode off, so the preview runtime fails with
  `D3D12_ERROR_INVALID_REDIST`.
  - The `-reference-graphics-sm610-*` twins run the installed stock. That
    stock reports at most 6.8, so the twins skip with a message saying so.
  - The inbox runtime (D3D12Core 26100) negotiates DDI
    0118 with FeMe. That runtime predates the 6.9/6.10 `RELEASE_0120`
    tokens, so it caps `HighestShaderModel` at 6.8.
  - As a result, the owned execution probes also skip until a 0120 or later
    runtime is available. Execution evidence comes from `feme-run`, from the
    warp-compiler lit tests and from the owned caps probe.
  - The inbox runtime does pass `RaytracingTier` 1.2 and opacity micromap
    acceleration structure calls through at DDI 0118. Opacity micromaps can
    therefore run through the public API with SM 6.3 to 6.8 shaders
    (`-graphics-sm610-rt-omm`). The installed stock reports tier 1.1, so
    its twin skips. The preview stock d3d10warp.dll loaded by the inbox
    runtime reports tier 1.2 and passes the same probe
    (`-preview-reference-graphics-sm610-rt-omm`), so D3 has a stock twin.
    On that runtime it reports at most 6.8, so its other sm610 twins skip.

| ID | Stock WARP behavior (citation) | Phase | Status |
|---|---|---|---|
| A1 | DDI versions 0111 to 0120, then 0122 to 0129 (UMDriver\Adapter.cpp:1534-1551). The device core table and the 3D command-list table are sized per version (Adapter.cpp:385-447, 734-749) | DX-A | Covered for 0111-0122. FeMe advertises 0110-0120 and 0122. Each revised table is published at its version's size. Revised entries adapt to the 0110 entries. Entries for features FeMe does not report refuse: GUID texture layouts and native fences. `testDDIRevisions` (`feme-warp-compiler-test --ddi`) checks the table sizes, that the 0110 table is unchanged, the revised entries, the refusals and the caps. `-graphics-ddi-caps` and `-graphics-sm610-caps` check the negotiated version. Accepted deviation: 0123 to 0129 are not advertised. They add user-mode submission, fence barriers, tile-mapping execution and driver messages, which no 6.9 or 6.10 feature needs |
| A2 | `SHADER_MODELS` lists 6.9 and 6.10 (`D3D12DDI_SHADER_MODEL_6_9_RELEASE_0120`, `_6_10_RELEASE_0120`; Adapter.cpp:4239-4270) | DX-A | Covered at the DDI. `-graphics-sm610-caps` checks `HighestShaderModel` 6.9 or later on a 0120 or later runtime, and 6.8 on the inbox runtime (W8-D3) |
| A3 | Caps types new in 0111-0122: tight alignment, GUID texture layout, native fences, application-specific driver state, dump files, user-mode submission, variable groupshared limits, OPTIONS_0122 and `DEBUG_BREAK` (Adapter.cpp:3549-3590, 5029-5063, 5098-5210) | DX-A | Covered. Every type answers with stock's size checks. DX-E matched stock's 64 KiB variable groupshared limits (`sm610-groupshared-64k.hlsl`), `Max1DDispatchSize` and `Max1DDispatchMeshSize` of `UINT32_MAX`, `TiledResourcesTier` 4 from DDI 0117 (`-graphics-tiled-*`) and byte-offset views. The W8 gap report checks each answer. Accepted deviations: tight alignment (stock tier 1), GUID texture layouts (stock tier 1), dump files (stock tier 2), native fences and `DEBUG_BREAK` modes are not supported, and the MLIR compute-graph caps (0119) of stock's experiment are not answered. FeMe lacks those features, and none is part of the 6.9 or 6.10 shader contract. OPTIONS_0098 and OPTIONS_0101 fail with `E_UNEXPECTED`, as they do on stock |
| A4 | Optional preview-WDK DDI headers (W8-D2) | DX-A | Covered. `FeMePreviewDDI.cmake` provides the cache path and auto-detects the NuGet package. The main build and `windows-warp-interposition` both use it. A build without the path compiles out cleanly |
| B1 | Native long vectors (DXIL 1.9): vectors of up to 1024 elements in loads, stores, elementwise operations and the intrinsics that take vectors | DX-A | Covered. `sm69-long-vectors.hlsl` (`feme-run`) and `dxil-raise-sm610.hlsl` |
| B2 | `RawBufferVectorLoad` and `RawBufferVectorStore` (303, 304; JIT\ShaderInstructions.cpp:5712-5713) | DX-A | Covered. Raised into chunked raw-buffer accesses. Same tests as B1 |
| B3 | `FDot` (311; ShaderInstructions.cpp:5720) | DX-A | Covered. Same tests as B1 |
| B4 | `VectorReduceAnd` and `VectorReduceOr` (309, 310; ShaderInstructions.cpp:5718-5719) | DX-A | Covered. Same tests as B1 |
| B5 | `GetGroupWaveIndex` and `GetGroupWaveCount` (312, 313; ShaderInstructions.cpp:5721-5722) | DX-A | Covered. `sm610-group-wave.hlsl` (`feme-run`) and `dxil-raise-sm610.hlsl` |
| B6 | `DebugBreak` and `IsDebuggingEnabled` (343, 344; ShaderInstructions.cpp:4863-4880, 5759-5760). Stock's default conditional mode breaks only when a debugger is present | DX-A | Covered. With no debugger attached to FeMe shaders, `DebugBreak` is a no-op and `IsDebuggingEnabled` returns false. That matches stock without a debugger. The `DEBUG_BREAK` cap stays not supported (A3) |
| B7 | `AllocateRayQuery2` (258; ShaderInstructions.cpp:5667) | DX-A | Covered. It is raised like `AllocateRayQuery`. DX-C added support for the `ALLOW_OPACITY_MICROMAPS` query flag (D3). The cluster query flag has no effect. `warp-compiler-sm610-raytracing.hlsl` |
| B8 | `ClusterID`, `RayQuery_CandidateClusterID` and `RayQuery_CommittedClusterID` (314-316; ShaderInstructions.cpp:5723-5725) | DX-A | Covered. Each returns `CLUSTER_ID_INVALID`, as on a device without clustered geometry. `warp-compiler-sm610-raytracing.hlsl` |
| B9 | `TriangleObjectPosition` and the two `RayQuery_*TriangleObjectPosition` variants (318-320; ShaderInstructions.cpp:5727-5729) | DX-A | Covered. They reuse the ray engine's position fetch. `warp-compiler-sm610-raytracing.hlsl` |
| B10 | Ops that stock leaves null (305-308) and the ops of later phases | DX-A | Covered. These ops stay unraised, so the CPU target refuses them with a diagnostic that names the op. Ops 305-308 take this path. DX-B raised the linear algebra ops (C1) and DX-C the HitObject ops (D1) |
| C1 | Linear algebra ops 322-342 (ShaderInstructions.cpp:5731-5758) | DX-B | Covered. All 21 ops raise to `feme.linalg.*` and run on the CPU target with stock's storage layout, conversions, f8 rules and bounds behavior, for every scope, use, layout and component type (see "Linear algebra" in FeMeCPUDesign.md). Wave and group scope match stock at wave sizes that divide the matrix dimensions; wider waves store padding elements past the matrix, as stock would. Execution evidence is `feme-run`; public-API execution waits for W8-D3 (F3) |
| C2 | The LinAlg DDI table `D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA` (Adapter.cpp:1358) and its extended feature | DX-B | Covered. The extended feature (versions 0115_1 and 0115_2) and the table are published. `warp-compiler-ddi-linalg-conversion.test` records `ConvertLinearAlgebraMatrix` on a compute command list, executes it on a queue between real buffers and checks the converted matrix. Accepted deviations (FeMeWARPDesign.md): sizes saturate instead of wrapping, ranges are bounds-checked and invalid enums are refused at record time |
| C3 | `LINEAR_ALGEBRA_TIER` 1.0, matrix operation support, query forms and operation enumeration (Adapter.cpp:4736-5028) | DX-B | Covered. Stock's datatype lists and combination tables at wave size 4. Accepted deviation: the thread-scope 0115_3 and 0115_4 structures are missing from the preview headers and are not answered |
| D1 | HitObject ops 262-289, `HitObject_ClusterID` (317) and `HitObject_TriangleObjectPosition` (321) (ShaderInstructions.cpp:5671-5698, 5726, 5730) | DX-C | Covered. A hit object is a 64-dword record; trace, ray-query, invoke, local-root and reorder ops call the ray engine, the rest are inline (see "Hit objects" in FeMeCPUDesign.md). `HitObject_ClusterID` is `CLUSTER_ID_INVALID`. `dxil-raise-sm69-ser.hlsl` and `warp-compiler-sm69-ser.hlsl`, which runs every op with analytic oracles. Public-API execution waits for W8-D3 (F3) |
| D2 | OPTIONS_0118 `ShaderExecutionReorderingActuallyReorders` TRUE (Adapter.cpp:5064-5097) | DX-C | Covered with an accepted deviation: `MaybeReorderThread` does not reorder, so FeMe honestly reports FALSE. The specification allows an implementation to ignore the hint, and the cap lets applications skip sorting that would not pay off. FeMe's CPU ray stages run each invocation to completion in its own lane, so a reorder would add a sort without making traversal more coherent. The W8 gap report records it |
| D3 | `RaytracingTier` 1.2: opacity micromaps in acceleration structure inputs and traversal (Adapter.cpp:3756, 3836, 3880), and the 0118 ray tracing table (Adapter.cpp:1253) | DX-C | Covered. OPTIONS5 reports tier 1.2. The ray engine builds OMM arrays and OMM-linked BLASes, and traverses 2- and 4-state OMMs, special indices, `RAY_FLAG_FORCE_OMM_2_STATE`, the instance flags `FORCE_OMM_2_STATE` and `DISABLE_OMMS`, and the pipeline and ray-query allow flags (see "Opacity micromaps" in FeMeGraphicsDesign.md). The state-object flag 0x800 and the pipeline-state flag 0x80 let pre-6.9 ray queries honor OMMs (`warp-compiler-ray-query-pre-sm69.hlsl`). The driver covers OMM array builds, prebuild and postbuild info, copy, compaction, visualization, and `HEADER_0110` serialization and deserialization through the existing entries. The 0118 ray tracing table is the RAYTRACING2 table, which exists only in stock's cluster build, so FeMe does not publish it (cluster acceleration structures are out of scope). The preview stock passes `-graphics-sm610-rt-omm` on the inbox runtime. Accepted deviations (FeMeWARPDesign.md): the OMM opacity rules apply in spec order, and the pre-6.9 flags apply at dispatch instead of being baked into each collection at compile time |
| E1 | `WorkGraphsTier` 1.1 with mesh nodes (Adapter.cpp:4139-4145, in preview builds): mesh-node library exports, generic programs with graphics state, PROGRAM nodes with mesh-launch properties (UMDriver\DeviceFunctions.cpp:181, 4465), `SetProgram` keeping the pixel stage (Context.cpp:6753), and the 0110 state objects experiment feature and table (Adapter.cpp:1306) | DX-D | Covered at the DDI. OPTIONS1 reports tier 1.1. The state objects experiment (feature 13, version 1) and its table of two no-ops are published. Mesh-node exports raise to mesh stages that read the node input record (`dxil-raise-mesh-node.hlsl`). State objects accept `GENERIC_PROGRAM` subobjects that pair a mesh node with a pixel shader and rasterizer, blend, depth-stencil, render-target-format and topology state, and PROGRAM nodes that name them. `DispatchGraph` on a direct list with the 3D flag draws each mesh launch through the mesh rasterization path into the bound targets (see "Mesh nodes" in FeMeWARPDesign.md). `warp-compiler-mesh-node-graph.hlsl` (harness) and `warp-compiler-mesh-node-graph-ddi.test` (DDIs) render a compute node feeding a mesh node plus a mesh entry node, and check every pixel against analytic rectangles, record passing, grid clamping and dropping, the backing memory size and the refusals. Public-API execution and the twin wait for F3: the inbox runtime keeps tier 1.1 only with the state objects experiment enabled, which needs Developer Mode, so `-graphics-sm610-caps` sees 1.0 (W8-D3). No released dxc compiles mesh nodes; the lit tests use the optional `FEME_DXC_MESH_NODES` preview compiler and are UNSUPPORTED without it |
| F1 | Remove the development gate and report by default (W8-D1) | DX-E | Covered. DX-E removed `FEME_WARP_EXPERIMENTAL_SM610`; a build with the preview headers reports every W8 answer by default. `testDDIRevisions` checks the default answers |
| F2 | Reconcile the A3 deviations with stock, or record them as accepted deviations | DX-E | Covered. DX-E matched stock's groupshared, 1D dispatch, tiled resources and byte-offset view answers (A3). The rest are accepted deviations in `feme/docs/WARPW8GapReport.json`. `warp-compiler-gap-report-w8.test` (`feme-warp-compiler-test --ddi-gap-report-w8`) regenerates the report from the driver's answers and fails on any difference |
| F3 | Stock twins and owned public-API execution on a runtime that knows 6.9 and 6.10 (W8-D3) | DX-E | Blocked on Developer Mode (W8-D3). The owned, reference and preview-reference `graphics-sm610-{caps,long-vectors,group-wave,rt-omm}` probes exist. The owned caps probe and the owned and preview-reference `rt-omm` probes pass; the rest skip cleanly with the blocker named. The `preview-owned-` and `preview-reference-` probes run on the preview Agility runtime once it can load. See "Completing F3" below |

**Completing F3.** The harness and the package build already carry the
plumbing. Once Developer Mode can be enabled:

1. Turn on Developer Mode (Settings > System > For developers).
2. Reconfigure the package build inside a `vcvars64` shell:
   ```text
   cmake -S feme\utils\windows-warp-interposition -B build-rel\warp-w2-service ^
     -DFEME_WARP_PREVIEW_REFERENCE=<packages>\Microsoft.Direct3D.WARP.1.65535.20-preview\build\native\bin\x64\d3d10warp.dll ^
     -DFEME_D3D12_PREVIEW_SDK=<packages>\Microsoft.Direct3D.D3D12.1.721.3-preview\build\native\bin\x64 ^
     -DFEME_D3D12_PREVIEW_SDK_VERSION=721
   ```
   `<packages>` is the linalg-examples `build\packages` directory. After
   reconfiguring, delete stale generated lit files under
   `lit\RelWithDebInfo`.
3. Build `warp-compiler-harness` in that build directory.
4. Run
   `python build-rel\bin\llvm-lit.py -v --filter "preview-" build-rel\warp-w2-service\lit\RelWithDebInfo`.
   The `preview-owned-` and `preview-reference-` sm610 probes set
   `FEME_D3D12_SDK_PATH` and `FEME_D3D12_SDK_VERSION`, which make the
   harness call `ID3D12SDKConfiguration::SetSDKVersion`, and they fail on
   any SKIP. All eight must pass. With Developer Mode off, `SetSDKVersion`
   fails with 0x887A0001 and the probes fail before creating a device. If
   it still fails with Developer Mode on, check that the SDK path names the
   directory holding `D3D12Core.dll` and that the version is 721.
5. If a probe fails, run the linalg-examples samples on the same packages to
   separate runtime problems from FeMe's.
6. Mark F3 Covered: change F3 in `W8Rows` of `WarpCompilerDDITests.cpp` to
   covered, drop the W8-D3 deviation, regenerate `WARPW8GapReport.json` with
   `FEME_GAP_REPORT_WRITE=1`, and update W8-D3 and the milestone tables.

**Tests.** The DX-A tests are:

- `dxil-raise-sm610.hlsl`, `warp-compiler-sm610-raytracing.hlsl`,
  `feme-run/HLSL/sm69-long-vectors.hlsl`, `sm610-group-wave.hlsl` and
  `sm610-linalg-storage-limit.hlsl` (formerly
  `sm610-reject-unsupported.hlsl`) in `check-feme`. They need the
  `dxc-sm610` lit feature (`%dxc_sm610`, set by `FEME_DXC_SM610` or the
  environment) and are UNSUPPORTED without it.
- `testDDIRevisions` in `feme-warp-compiler-test --ddi`.
- The six `-graphics-sm610-*` package probes, registered only when
  `FEME_DXC_SM610` (or `FEME_DXC_EXECUTABLE`) compiles `cs_6_10`. Their
  oracles are analytic. The long-vector probe stores `2A+1` per element,
  and dot, all, any and max-clamped sums per thread. The group-wave probe
  checks index `I/Lanes`, count `ceil(64/Lanes)` and `IsDebuggingEnabled`
  0.
- Negotiating only 0110 fails `-graphics-sm610-caps` ("Negotiated DDI ...
  is not past 0110"). Changing an advertised version or an OPTIONS_0122
  answer fails `testDDIRevisions`.

The DX-B tests are:

- `dxil-raise-sm610-linalg.hlsl`, which raises all 21 ops.
- The `feme-run/HLSL/sm610-linalg-*.hlsl` execution tests, with analytic
  oracles:
  - `-thread`, `-wave-float` and `-wave-int` cover the scopes, uses,
    layouts and component types;
  - `-convert` covers the f16 and f8 conversion edge cases;
  - `-bounds` covers out-of-bounds descriptor and groupshared accesses;
  - `-storage-limit` covers the storage budget;
  - `-xor-network` runs the linalg-examples XOR network at wave and
    threadgroup scope.
- `testLinearAlgebraDDIs`, run from `testDDIRevisions`, checks:
  - the tier and the matrix operation support answers;
  - query forms and the enumeration totals;
  - the extended feature;
  - the table, the destination info and conversion edge cases.

  Answering a threadgroup `MaxThreadGroupSize` of 512 instead of 1024
  fails it ("Linear algebra check at line 2924 failed").

There are no DX-B package probes. Public-API execution would skip for the
same reason as the DX-A probes (W8-D3).

The DX-C tests are:

- `dxil-raise-sm69-ser.hlsl`, which raises every HitObject op.
- `warp-compiler-sm69-ser.hlsl`, which runs every HitObject op through the
  ray dispatch harness against analytic oracles.
- `warp-compiler-sm69-omm.hlsl` (`--dxil-raytracing-omm`). It runs a
  4-state OMM over three instances (no flags, `FORCE_OMM_2_STATE`,
  `DISABLE_OMMS`) with and without the pipeline allow flag. It covers
  `TraceRay`, `HitObject::TraceRay`, `RAY_FLAG_FORCE_OMM_2_STATE`, and
  inline queries with and without `RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS`.
- The 13 `OpacityMicromapTest` unit tests in `FeMeRayTracingTests`, and the
  OMM-array and OMM-linked build modes of `feme-rt-blob-fuzzer`.
- Package probes:
  - `-graphics-sm610-caps` checks tier 1.2 and an OMM array prebuild.
  - `-graphics-sm610-rt-omm` runs on the inbox runtime. It covers GPU OMM
    array and OMM-linked BLAS builds, and the postbuild sizes. It checks
    the `HEADER_0110` `OPACITY_MICROMAPS` block and deserialization round
    trips, and the OMM array visualization header. It also traces every
    OMM state and override with and without the pipeline flag.
- Deliberate breaks:
  - Dropping the 2-state reduction in `Traversal.cpp` fails
    `warp-compiler-sm69-omm.hlsl`.
  - Dropping the pipeline allow-flag mapping in `WarpTables.cpp` fails
    `-graphics-sm610-rt-omm`.

The DX-D tests are:

- `dxil-raise-mesh-node.hlsl`, which raises a mesh-node export to a mesh
  stage with its output topology, maximum counts and record loads.
- `warp-compiler-mesh-node-graph.hlsl` (`--dxil-mesh-node-graph`). A compute
  entry node sends records to a broadcasting mesh node, and a mesh entry node
  draws from its own records. It checks every pixel of the render target
  against the analytic rectangles, the mesh statistics, record passing, grid
  clamping and dropping, and seven create-time refusals.
- `warp-compiler-mesh-node-graph-ddi.test` (`--dxil-ddi-mesh-node-graph`,
  lit feature `feme-warp-preview-ddi`). It runs the same graph through the
  state object, `SetProgram`, backing memory and `DispatchGraph` DDIs into a
  16x16 target, checks every pixel, and checks eight refusals.
- `testLinearAlgebraDDIs` and `testDDIRevisions` check the state objects
  experiment feature, its table and the tier 1.1 answer.
- `-graphics-sm610-caps` prints the work graphs tier the runtime passes on
  and accepts 1.0 or 1.1. The inbox runtime reports 1.0. The W6 `-wg-*`
  probes still pass at tier 1.0.
- Deliberate breaks:
  - Dropping the mesh-node metadata raising fails `dxil-raise-mesh-node.hlsl`.
  - Skipping the grid clamp for mesh launches fails the harness test's
    statistics check.
  - Not passing the snapshotted draw state to the queue fails the DDI test
    with 138 pixel mismatches.
  - Accepting a list without the 3D flag fails the DDI test.
  - Dropping the experiment feature or reporting tier 1.0 fails `--ddi`.

The DX-E tests are:

- `warp-compiler-gap-report-w8.test` (`--ddi-gap-report-w8`). It rebuilds
  the W8 gap report from the driver's answers and compares it with
  `WARPW8GapReport.json`: 18 capabilities, 24 rows and 13 accepted
  deviations. Editing a value in the JSON fails it.
- `warp-compiler-ddi-linalg-conversion.test` (`--ddi-linalg-conversion`),
  which runs a recorded matrix conversion on a queue (C2).
- `warp-compiler-ray-query-pre-sm69.hlsl`, which traces OMMs from a
  pre-6.9 ray query with and without flag 0x800 or 0x80 (D3).
- `feme-run/HLSL/sm610-groupshared-64k.hlsl` and
  `feme-run/HLSL/sm610-linalg-gemm.hlsl`. The second runs the
  linalg-examples GEMM shaders against a scalar reference.
- `testDDIRevisions` checks the default answers, 64 KiB groupshared,
  `UINT32_MAX` 1D dispatch, tier 4 from 0117 and byte-offset views.
  `-graphics-tiled-*` checks tier 4 when the runtime negotiates 0117.
- The `preview-reference-` twins (`FEME_WARP_PREVIEW_REFERENCE`) and the
  `preview-owned-` probes (`FEME_D3D12_PREVIEW_SDK`) of F3.
```text
WS0 -> WS1 --------------------------> W2
WS2 --------------------------------> W1
W0 -> W1 -> W2 -> W3 -> W4 -> W5 -> W7
W0 + W3 ----------------------------> W6 presentation
W2 --------------------------------> W6 enhanced barriers
W5 --------------------------------> W6 later shader/graph profiles
W5 + W6 ---------------------------> W8 shader models 6.9 and 6.10
WS3 applies at every extraction and feature gate
```

W0 gates Windows-facing implementation; portable work may proceed in parallel.
W6 workstreams are independently gated as shown. No Vulkan, CPU-oracle, plan
unit-test, or reference-WARP result substitutes for owned FeMe D3D12 execution.

## Completion gates

- Keep the feature inventory tied to specific normative requirements and
  passing tests; do not report FL 12_2 before W1-W5 are complete.
- Validate the changed compiler and runtime boundaries with focused tests,
  then run the declared `check-feme` dependencies on clean builds.
- Test the owned adapter against reference and scalar oracles, and run the
  applicable Direct3D conformance corpus for the exact advertised profile.
- Record environment identity and limitations. Host, VM, and historical
  container results are not interchangeable; installed-driver HLK and
  certification are separate from headless behavioral conformance.

See [WARPImplementationLog.md](WARPImplementationLog.md) for detailed progress
and evidence, and [W0WindowsIntegrationProbe.md](W0WindowsIntegrationProbe.md)
for the Windows integration audit.
