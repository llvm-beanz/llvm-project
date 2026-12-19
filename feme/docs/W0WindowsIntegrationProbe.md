# W0 Windows user-mode integration probe

**Current status: W0 is complete (2026-11-27).** The compiler-backed prototype
creates a real stock-runtime device and validates application KMD buffer
allocation/map/residency/eviction/teardown with independent build provenance.
See [closure evidence](#w0-closure-compiler-backed-device-and-application-buffer).
Earlier rejection and pointer-only results below are historical controls,
not the current device boundary.

**W0(b) decision: WARP-compatible application-local UMD drop-in.**
Stock D3D12 reaches LLVM-owned `OpenAdapter12`, queries its public adapter
callbacks, and closed it in the historical host and Windows-container
measurements. The owned
cases need neither ordinal 199 nor reference-WARP forwarding. This uses
Microsoft's existing WARP adapter identity, not a distinct FeMe adapter;
the user selected that identity and the unmodified WARP kernel-mode driver
for FeMe's application-local compatibility path on 2026-11-17. This closes
the product-choice gate only; the new compiler-backed continuation separately
proves the selected device/resource feasibility contract, not universal
transparent substitution. See
[Alternative B: application-local WARP DDI routing](#alternative-b-application-local-warp-ddi-routing).
The public general-provider search remains negative, but that is not a
runtime-routing impossibility result. No system WARP binaries or kernel-mode
driver are to be replaced or modified.
The [VM paging-queue follow-up](#w0g-public-kernel-paging-queue-lifecycle-vm)
demonstrates a public kernel-service callback create/destroy round trip.
The separate compiler-backed continuation adds a real device and application buffers.

This report preserves historical host/container evidence summarized in
[WARPRoadmap.md](WARPRoadmap.md) and detailed in
[WARPImplementationLog.md](WARPImplementationLog.md), collected on
2026-11-06. Development and validation now continue in a full-featured
Windows VM, per the
2026-11-17 workflow change. The user selected stock-runtime
user-mode/software-adapter probing first, with no system changes. The LLVM-owned
[standalone probe](../utils/windows-adapter-probe/CMakeLists.txt) uses public
SDK/WDK types and APIs. It does not contain Microsoft implementation code,
install an adapter, or execute FeMe shaders. The separate owned bootstrap
implements the user-approved WARP KMD ABI and invokes the shared FeMe compiler.

## W0 closure: compiler-backed device and application buffer

Code baseline: `3ce0fc58b2b1`. Native ARM64 Windows VM, OS `10.0.26300`
(build 26300), selected SDK/DDI headers `10.0.26100.0`, inbox `D3D12.dll`,
`D3D12Core.dll` and reference `d3d10warp.dll` all `10.0.26100.9818`.
The WARP kernel services are used unchanged through runtime callbacks; no
system binary, driver, registry setting or signing configuration was modified.

The `warp-compiler` variant links the owned main-build compiler DLL through a
small C ABI. Runtime shaders are public raw tokenized DXBC (word 1 gives the
token count): observed vertex SM 4.0 / 15 tokens and compute SM 5.0 / 8 tokens.
No runtime shader or Microsoft implementation was copied into test fixtures.
DXSA import/translation, DXIL raising and `CompiledStage::create` produce real
native JIT entries. Bridge-owned shared stage references keep compute and
vertex-only shared graphics pipelines alive after a DDI shader handle dies.

| Gate | Measured result |
|---|---|
| Identity | WARP vendor `0x1414`, device `0x008c`, software flag; device LUID matches the selected adapter |
| Independent ownership | Executable-local owned `d3d10warp.dll` and `feme_warp_compiler.dll`; compiler source revision exported and checked |
| DDI | 0072, interface `0x000c0046`, build `0x00020000`; core 1, queue 1, command lists 2, extended table 1 |
| Caps | 16 successful queries; prior 14 plus GPUVA extent (32 bits per buffer) and unsupported batched markers (`FALSE`) |
| Device | `D3D12CreateDevice(11_0)` returns `S_OK` |
| Application resource | `CreateCommittedResource(upload)` returns `S_OK` for a 4097-byte buffer |
| Data | Two map/unmap rounds retain all written bytes and a nonzero VA |
| Kernel residency | `Evict` and `MakeResident` return `S_OK`; two real application residency callbacks (initial plus explicit) and a genuine runtime paging queue |
| Lifetimes | One application HRTRESOURCE-backed KMD heap created/destroyed; maps 2/2; shaders 2/2; shared pipelines 2/2; all device objects and KMD services cleaned up |
| Removal | `GetDeviceRemovedReason` returns `S_OK` |
| Regressions | 64/64 callback tests, 37/37 OS-routing tests, generated compute/vertex native compiler and DDI ownership tests |

**W4 update (DDI migration).** The table above records the W0 measurement at
DDI 0072. W4 slice 1 deliberately moved every FeMe WARP package shim to DDI
0110, the version stock WARP negotiates ([W4 DDI migration](WARPRoadmap.md#w4-ddi-migration)).
The runtime now creates the device at interface `0x000c0050`, build
`0x006e0000`, and fills the 0109 core table. The W0 probes assert the new
values: the bootstrap core-table fill size is `D3D12DDI_DEVICE_FUNCS_CORE_0109`,
the prototype probe requires DDI 0110 and the six options the runtime adds
(OPTIONS_0090, _0091, _0093, _0102, _0109 and _0110), and the boundary caps
count rises from 14 to 22 (rejection) and from 16 to 24 (owned).

The full assertions-enabled, cached, PCH-disabled `check-feme` also passes:
4397 passed, 15 skipped and 10 unsupported. `vulkaninfo --summary` identifies
the selected ICD as FeMe CPU Vulkan Device before that gate. The final positive
runner reports compiler revision `3ce0fc58b2b14c433ed1b109d7bc3a282ed38234`;
main-build and packaged compiler DLL SHA256 hashes match.

The runtime's allocation query combines shader-resource, UAV and deterministic
optimization flags. The buffer-only row-major footprint already meets the
deterministic requirement; accepting that flag fixes the measured application
resource rejection without broadening format/resource support.

Build `feme_warp_compiler` in the assertions-enabled, cached, PCH-disabled main
FeMe build. Configure the existing standalone interposition build with
`FEME_WARP_COMPILER_DLL` pointing to its `bin\feme_warp_compiler.dll` and
`FEME_WARP_COMPILER_LIBRARY` pointing to `lib\feme_warp_compiler.lib`.
The opt-in variant copies the DLL beside its UMD, including after DLL rebuilds.
It also copies any non-System32 DLL the packaged images import (for example a
shared zlib, zstd or libxml2 that LLVM was configured against) from the input
DLL's directory, because the driver loads its runtime with a restricted DLL
search; `os-routed-warp-compiler-package-runtime-closure` verifies the result.
Run this PowerShell block in an ARM64 developer environment for SDK 26100.
For automation, launch that shell from the same `cmd.exe` invocation that
calls `vcvarsall.bat arm64 10.0.26100.0`; a separate invocation loses its
environment:

```powershell
cmake --build build-rel --target feme-warp-compiler-test
cmake -S feme\utils\windows-warp-interposition -B C:\Users\cbieneman\dev\warp-w0-current `
  -DFEME_WARP_COMPILER_DLL="$PWD\build-rel\bin\feme_warp_compiler.dll" `
  -DFEME_WARP_COMPILER_LIBRARY="$PWD\build-rel\lib\feme_warp_compiler.lib"
cmake --build C:\Users\cbieneman\dev\warp-w0-current --target check-feme-windows-probes
C:\Users\cbieneman\dev\warp-w0-current\warp-compiler\warp-compiler-harness.exe
C:\Users\cbieneman\dev\warp-w0-current\warp-compiler\warp-compiler-harness.exe --reference
```

The owned gate fails on missing provenance, wrong counters, absent runtime
paging queues, unsupported operations, or cleanup mismatches. The independent
system-WARP control and prior shader-rejection variant remain separate tests.

**Scope:** W0 feasibility is closed, not complete Direct3D behavior. The
initialization PSOs are compute and vertex-only/no-attachment shapes.
Descriptor stride is metadata only; descriptor heaps/views, queues/command
recording/execution, fences, general resources/bindings, textures, rendering,
DXR and presentation remain fail-closed. Neither FL 11_0 device creation nor
diagnostic SM 5.1 enumeration proves compliance. This native VM result does
not establish successful device creation on historical container, x64 or
Agility configurations, and is not HLK/certification evidence.

## W2(a)/W2(b) floating-point dimension coverage (VM, 2026-11-25)

[`native-float-texture-dimensions.test`](../test/Tools/feme-run/HLSL/native-float-texture-dimensions.test)
executes SDK 26100 DXC SM6.6 float-output plain 2D base/explicit-mip,
cube-array mip/cube/level and MS-array extent/layer/sample queries.
Waves 4/8, reference and ARM64 AOT each repeat twice. Every input/output
word, divergent unbound zeros, skipped stores and guards pass: 436 image
bytes plus a guarded 268-byte output, exactly 704 compared bytes per case.
DXC emits signed `sitofp` after integer dimension extracts; native raising
preserves it. Small native extents alone cannot distinguish signed from
unsigned conversion.

Portable scalar/vector conversion and repeated-lowering checks accompany
a metadata-only JIT case checking raw width and signed/unsigned FP32 bits
at seven values spanning precision/sign boundaries. Synthetic widths
around 2^24 and through `0xffffffff` are conversion evidence, not native
D3D texture-size limits. No texels are read; unbound and out-of-range
metadata queries also return zero.

The assertions-enabled, PCH-disabled, sccache ARM64 build passes.
Filtered `check-feme` builds its declared dependencies and passes 69 LIT
in 38.07 seconds; the separate LLVM forward-lowering fixture passes in
0.98 seconds. Nineteen dimension runtime units pass in 4.974 seconds.
This test-only increment changes no production code, ABI or advertisements.
The host `vulkaninfo --summary` reports missing ICD registry manifests,
DZN initialization failure and exits `-1073741819`; no FeMe device is
confirmed and no Vulkan execution or system changes are attempted.
Full-suite, external CTS, bound/static images, general formats/resolve
and owned D3D12 execution remain open. `CreateDevice` stays `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native 2DMS/array dimensions (VM, 2026-11-25)

The native reproduction confirmed DXIL field 3 is sample count for both
2DMS shapes; array field 2 is fixed layers. New samples.xy/xyz intrinsic
forms and symmetric LLVM forward lowering/FeMe raising preserve
width/height, optional layers and sample count without a mip operand.
Count-unused queries use x/xy/xyz. Shared CPU admission/lowering accepts
heap-backed sampled FP32/i32 2DMS/array queries, reusing existing size/
sample-count metadata helpers without sampler/derivatives in any stage.
Writable/non-heap/non-32-bit, wrong result forms, samples-on-non-MS and
levels-on-MS queries reject early. Nonzero native mips and unsupported
field/aggregate uses remain unraised.

[`native-texturems-dimensions.test`](../test/Tools/feme-run/HLSL/native-texturems-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 3x2 with four samples and SINT
2x1/layers three with two samples distinguish extents, fixed layers and
sample counts from single-mip metadata. Query-derived last-X/Y/layer and
sample indices load exact FP32/high-bit SINT values. Divergence/unbound
zeros, skipped stores, every word, guards and repeats pass: 144 image
bytes plus a guarded 188-byte output, exactly 332 compared bytes.

The intrinsic-triggered ARM64 rebuild passes; the final build reports no
work. Sixty-eight focused LLVM/FeMe LIT pass in 34.58 seconds and
eighteen dimension runtime units in 3.114 seconds, zero failures. Four
LIT fixtures and one runtime case are added; the LLVM forward fixture is
extended. Portable checks cover scalar/pair narrowing, fragment layer-/
sample-only queries, exact field mappings, round trips, idempotence and
nonzero native mip/invalid field preservation. An unreadable-data metadata
unit varies sample counts 1/2/4/8 independently of extents/layers/mips and
checks inactive/unbound/bounds zeros.

Runtime/SPIR-V code, existing load/store/status/atomic policy,
advertisements, descriptor materialization, ABI 8 and layouts remain
unchanged. Bound/static images, non-32-bit/general format and resolve
behavior, full-suite, external CTS, adapter-matrix and owned D3D12/
conformance closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native cube-array dimensions (VM, 2026-11-25)

FeMe raising and shared CPU dimension admission/lowering now accept
heap-backed sampled FP32/i32 cube-array base scalar/pair/triple and
explicit-mip/count queries with defined i32 mips. Existing xyz/levels.xyz
forms and LLVM forward lowering preserve face width/height, cube element
count and total mip count. Existing cube-array size-at-LOD and total-level
metadata helpers need no sampler/derivatives in any stage. Cube count is
fixed `ArrayLayers / 6`, not face count. Writable cube arrays, undefined
mips and wrong result forms reject early in normal/reference/AOT paths.

[`native-texturecube-array-dimensions.test`](../test/Tools/feme-run/HLSL/native-texturecube-array-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice in query-only and sampling variants.
Eighteen FP32 faces report three cubes, two mips and extents 2x2/1x1;
twelve SINT faces report two cubes, one mip and extent 1x1. Query-only
uses no sampler heap. Sampling uses queried counts to select the last
cube's +X face and reverse two real mips, returning exact FP32 values.
Divergence/unbound zeros, skipped stores, every word, guards and repeats
pass: 408 image bytes plus a guarded 248-byte output, exactly 656
compared bytes. Sampling includes all 80 sampler bytes, totaling 736.

The 34-step ARM64 rebuild passes; sixty-three focused LLVM/FeMe LIT
pass in 36.30 seconds and seventeen dimension runtime units in 6.502
seconds, zero failures. Three LIT fixtures and one runtime case are added;
two existing LIT fixtures are extended or updated. Portable checks cover
scalar/pair narrowing, fragment cube-/count-only projections, live mip
wiring, round trips, count normalization, idempotence and unsupported
writable-function preservation. An unreadable-data metadata unit checks
fixed cube count versus faces and total mips, shrinking face extents and
inactive/unbound/zero-mip/bounds zeros.

Only valid native mips are measured; helper clamping remains unchanged,
not D3D out-of-range-mip evidence. LLVM intrinsic definitions/forward
lowering, runtime/SPIR-V code, load/store/status/atomic policy,
advertisements, descriptor materialization, ABI 8 and layouts remain
unchanged. MS dimensions, bound/static images, full-suite, external CTS,
adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native 3D dimensions (VM, 2026-11-25)

FeMe raising and shared CPU dimension admission/lowering now accept
heap-backed FP32/i32 3D base scalar/pair/triple SRV/UAV queries and sampled
explicit-mip/count queries with defined i32 mips. Existing xyz/levels.xyz
intrinsics and LLVM forward lowering preserve width/height/depth and a
separate total mip count. Existing 3D size-at-LOD and total-level metadata
helpers need no sampler/derivatives in any stage. All three extents shrink
with mip, unlike fixed 2D-array layers. Writable explicit, undefined-mip,
wrong result-form, cube-array and buffer triple queries reject early.

[`native-texture3d-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture3d-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 extents 7x3x5/3x1x2/1x1x1 with
three mips, SINT 5x2x3/2x1x1 with two mips and a base UINT UAV 2x1x4
distinguish depth from total count. Query-derived last-X/Y/Z exact SINT
loads, divergence/unbound zeros, skipped stores, every word, guards and
repeats pass: 608 image bytes plus a guarded 308-byte output, exactly
916 compared bytes per case. The UAV stays bound when both SRVs are unbound.

The 34-step ARM64 rebuild passes. Sixty focused LLVM/FeMe LIT pass in
37.15 seconds; sixteen dimension runtime units pass in 2.927 seconds,
zero failures. Three LIT fixtures and one runtime case are added; three
existing LIT fixtures are extended or updated. Portable checks cover
scalar/pair narrowing, fragment depth-/count-only queries, live mip wiring,
round trips, count normalization, idempotence and unsupported preservation.
The unreadable-data metadata unit distinguishes shrinking depth from
array-layer metadata and checks storage base and inactive/unbound/
zero-mip/bounds zeros.

Only valid native mips are measured; helper clamping is unchanged, not
D3D out-of-range-mip evidence. LLVM intrinsic definitions/forward lowering,
runtime/SPIR-V code, load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and layouts remain unchanged.
MS/cube-array dimensions, bound/static images, full-suite, external CTS,
adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native 2D-array dimensions (VM, 2026-11-25)

The native reproduction left full 2D-array queries unraised. New
`getdimensions.xyz`/`getdimensions.levels.xyz` intrinsic forms now have
symmetric LLVM forward lowering and FeMe raising: DXIL fields 0/1/2
are width/height/layers, field 3 is total mip count. Field-2 raising is
limited to 2D arrays; other shapes and aggregate uses remain outside this
slice. The shared CPU predicate admits heap-backed FP32/i32 base scalar/
pair/triple SRV/UAV queries and sampled explicit queries with defined
i32 mips. Existing array size-at-LOD and total-level metadata helpers
keep layers fixed as width/height shrink, without sampler/derivatives in
any stage. Writable explicit, undefined-mip, mismatched-shape and buffer
triple forms reject in normal/reference/AOT paths.

[`native-texture2d-array-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture2d-array-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. Base 7x3/layers 2, valid 7x3/3x1/1x1
with three mips, SINT 5x2/2x1 with three layers/two mips and UINT UAV
2x1/layers 4 distinguish extents, fixed layers and total counts. Query-
derived last-X/Y/layer exact SINT loads, divergent/unbound indices,
skipped-store sentinels, every word, guards and repeats pass: 376 image
bytes plus a guarded 308-byte output, exactly 684 compared bytes.

The intrinsic-triggered ARM64 rebuild passes, including `opt`, `llvm-as`,
FeMe tools and runtime tests. Fifty-one focused LLVM/FeMe LIT pass in
40.68 seconds; fifteen dimension runtime units pass in 3.135 seconds,
zero failures. Three LIT fixtures and one runtime case are added; four
existing LIT fixtures are extended or updated. Portable checks cover
scalar/pair narrowing, fragment layer-/count-only queries, count
normalization, helper wiring, idempotence and unsupported preservation.
The metadata-only unit verifies fixed layers, sampled/storage queries
and inactive/unbound/bounds zeros with unreadable texel data.

Only valid native mips are measured; helper clamping remains unchanged,
not D3D out-of-range-mip evidence. Runtime/SPIR-V code, existing load/
store/status/atomic policy, advertisements, descriptor materialization,
ABI 8 and layouts remain unchanged. 3D/MS/cube-array dimensions,
bound/static images, full-suite, external CTS, adapter-matrix and owned
D3D12/conformance closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native plain-cube dimensions (VM, 2026-11-25)

The reproduction raised cube base queries but left explicit-mip/count
queries unraised. Raising and the shared CPU dimension predicate now
admit heap-backed sampled FP32/i32 plain cubes. Base scalar/pair queries
use the existing 2D size-at-LOD metadata helper with mip zero; explicit
`getdimensions.levels.xy` queries preserve the live mip and DXIL count
field 3, using that size helper plus the shared total-level helper.
Width/height describe a face, not six layers. Existing LLVM forward
lowering is reused; queries need no sampler or derivatives in any stage.
Writable cubes, cube arrays and undefined-mip canonical forms reject
early in normal/reference/AOT paths.

[`native-texturecube-dimensions.test`](../test/Tools/feme-run/HLSL/native-texturecube-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT.
The query-only variant has no sampler heap; the sampling variant uses
queried width/count to select +X and reverse three real mips. Each has
four cases, repeated twice. Base 4x4, valid 4x4/2x2/1x1, a SINT cube
with 2x2/1x1 and two mips, divergence/unbound zeros, skipped-store
sentinels, every word, guards and repeats pass. Query-only checks 624
image bytes plus a guarded 168-byte output, exactly 792 compared bytes.
Sampling additionally checks all 80 sampler bytes, exactly 872 bytes
per case, including both repeated sampler dumps.

The affected 34-step ARM64 build passes, including `opt` and `llvm-as`;
the runtime test fix adds a two-step rebuild. Forty-eight focused LLVM/
FeMe LIT pass in 43.25 seconds; fourteen dimension runtime units pass
in 3.675 seconds, zero failures. Three LIT fixtures and one runtime case
are added; the existing forward/reverse round-trip fixture is extended.
Portable tests cover projections, helper wiring, fragment queries,
idempotence and writable-cube preservation. The metadata-only cube unit
registers both JIT entries before resolution and uses unreadable texel
data to verify face extents/mip count rather than six layers.

Only valid-mip native results are measured; unchanged helper clamping
is not D3D out-of-range-mip evidence. LLVM intrinsic definitions, runtime/
SPIR-V code, existing load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and layouts remain unchanged. Other
shapes/fields, bound/static images, full-suite, external CTS, adapter-matrix
and owned D3D12/conformance closure remain open. `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native plain-1D explicit-mip dimensions (VM, 2026-11-25)

The native reproduction left sampled plain-1D explicit-mip/count queries
unraised. The new `getdimensions.levels.x` intrinsic returns width/count
as two i32 elements, with symmetric LLVM forward lowering and FeMe
raising mapping DXIL fields 0/3 to elements 0/1. Live mips survive;
an unused native mip in a count query becomes zero. A consumed field 1
is not treated as a count. CPU admission/lowering share the dimension
predicate for heap-backed sampled FP32/i32 plain 1D declarations with
defined i32 mips, reusing existing size/level metadata helpers in any
stage without sampler/derivatives. Writable, undefined-mip, mismatched-
shape and buffer count forms reject in normal/reference/AOT paths.
Base plain-1D pair queries remain unsupported.

[`native-texture1d-mip-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture1d-mip-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 widths 7/3/1 with three mips and
SINT widths 5/2 with two mips distinguish the descriptors and components.
Query-derived last-X loads preserve exact high-bit/non-FP32-exact integer
values. Divergent/unbound indices, skipped-store sentinels, every word,
guards and repeats pass: 72 input bytes plus a guarded 108-byte output,
exactly 180 compared bytes. The prior count-unused plain-1D explicit
variant also executes four modes, repeated twice, checking 304 bytes each.

The intrinsic-triggered ARM64 rebuild passes, including `opt`, `llvm-as`,
FeMe tools and runtime tests; a second invocation reports no work.
Forty-three focused LLVM forward, FeMe round-trip/raising, dimension,
image, namespace, typed-load and CPU/SPIR-V LIT pass in 24.10 seconds.
Thirteen dimension runtime units pass in 2.361 seconds, zero failures.
Three LIT fixtures are added; four existing LIT fixtures and one runtime
case are extended. Portable checks verify width-/count-only projections,
field-3 mapping, unused-mip normalization, invalid-field rejection,
fragment helper wiring, idempotence and unsupported-function preservation.
The plain-1D metadata unit now checks mip one yields width two from five.

Only valid-mip native results are measured; helper clamping is unchanged,
not D3D out-of-range-mip evidence. Runtime/SPIR-V code, existing load/
store/status/atomic policy, advertisements, descriptor materialization,
ABI 8 and layouts remain unchanged. Other shapes/fields, bound/static
images, full-suite, external CTS, adapter-matrix and owned D3D12/
conformance closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native 1D-array explicit-mip dimensions (VM, 2026-11-25)

The native reproduction left sampled 1D-array explicit-mip/count queries
unraised. Raising and the shared CPU dimension admission/lowering predicate
now extend the existing `getdimensions.levels.xy` form to heap-backed
sampled FP32/i32 1D arrays with defined i32 mips. Existing LLVM forward
lowering is reused. DXIL fields 0/1/3 map to width/layers/total mip count,
vector elements 0/1/2. CPU lowering selects the existing 1D-array
size-at-LOD helper and shared level helper in any stage, without
samplers or derivatives. Writable arrays and plain 1D explicit queries
remain unsupported; base queries retain their existing scope.

[`native-texture1d-array-mip-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture1d-array-mip-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 widths 7/3/1, two layers/three
mips and SINT widths 5/2, three layers/two mips distinguish the
components. Query-derived last-X/last-layer loads preserve exact high-bit/
non-FP32-exact integer values. Divergent/unbound indices, skipped-store
sentinels, every word, guards and repeats pass: 172 input bytes plus a
guarded 148-byte output, exactly 320 compared bytes. The prior
count-unused 1D-array explicit-mip variant now also executes four cases,
repeated twice, checking exactly 304 bytes each.

The affected 15-step ARM64 build passes (`opt` was also requested and
already up to date). Forty focused LLVM forward, FeMe round-trip/raising,
dimension, image, namespace, typed-load and CPU/SPIR-V LIT pass in
28.36 seconds; thirteen dimension runtime units pass in 2.771 seconds,
zero failures. Two LIT fixtures are added; three existing LIT fixtures
and one runtime case are extended. Portable checks cover live mip/helper
wiring, fragment layer-only queries, idempotence and unchanged writable
array lowering. Normal/reference/AOT controls reject writable arrays and
native plain 1D explicit queries. The existing array metadata unit checks
mip one shrinks width to three without shrinking its two layers.

Only valid-mip native results are measured; unchanged helper clamping
is not D3D out-of-range-mip evidence. Runtime/SPIR-V code, existing load/
store/status/atomic policy, advertisements, descriptor materialization,
ABI 8 and layouts remain unchanged. Other shapes/fields, bound/static
images, full-suite, external CTS, adapter-matrix and owned D3D12/
conformance closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native plain-2D explicit-mip dimensions (VM, 2026-11-25)

The native reproduction left explicit-mip/count queries unraised. The
existing `getdimensions.levels.xy` intrinsic now has LLVM forward and
FeMe reverse lowering, preserving live i32 mips and mapping DXIL count
field 3 to vector element 2. CPU admission/lowering share the existing
dimension predicate for heap-backed sampled plain 2D FP32/i32 textures,
using existing size/level metadata helpers in any stage, without sampler/
derivatives. Width-/height-/count-only projections survive; depth fields
and aggregate uses remain unraised. Canonical writable/other-shape/
undefined-mip forms retain early normal/reference/AOT rejection.

[`native-texture2d-mip-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture2d-mip-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 7x3/3x1/1x1 and SINT 5x2/2x1/
1x1 extents distinguish three valid dynamic mips while total counts
stay three. Divergent/unbound indices, skipped-store sentinels, query-
derived exact integer loads from three real mips, every word, guards and
repeats pass: 152 input bytes plus a guarded 128-byte output, exactly
280 bytes. The prior count-unused explicit-mip variant now also executes
four cases, repeated twice, checking exactly 236 bytes each.

The affected 35-step ARM64 build including `opt` passes. Thirty-eight
focused LLVM forward, FeMe round-trip/raising, dimension, image, namespace,
typed-load and CPU/SPIR-V LIT pass in 26.63 seconds, zero failures.
Thirteen dimension runtime units pass in 3.345 seconds. Three LIT
fixtures and two runtime cases are added; four LIT fixtures are extended.
The new units use unreadable data pointers to check mip extents/counts,
inactive size queries, unbound/zero-mip descriptors and invalid heaps/
indices. Portable tests also verify idempotence, fragment count-only
queries and unchanged unsupported functions.

Only valid-mip native results are measured; existing shared helper
clamping is unchanged and is not D3D out-of-range-mip evidence.
Runtime/SPIR-V code, existing load/store/status/atomic policy,
advertisements, descriptor materialization, ABI 8 and layouts remain
unchanged. Other shapes/fields, bound/static images, full-suite, external
CTS, adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native 1D/array texture dimensions (VM, 2026-11-25)

The native reproduction raised 1D/array dimensions but failed CPU admission.
Heap-backed FP32/i32 scalar/vector SRV/UAV queries now share the dimension
admission/lowering predicate. Plain 1D accepts scalar width only; array
1D accepts width or width/layer count. Existing 1D/array metadata helpers
receive literal mip zero in any stage without sampler or derivatives.
Portable tests check indices, writable arrays, fragment layer-derived
loads, cleanup, unsupported plain-1D pairs and idempotence.

[`native-texture1d-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture1d-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. Three-mip plain/array SRVs report base
widths 5/7 and array layers 2; UAVs report width 3 and width 2/layers 3.
Divergent/unbound indices, skipped-store sentinels, exact high-bit integer
loads from alternating layers through a queried handle, all words, guards
and repeats pass: 156 input bytes plus a guarded 148-byte output,
exactly 304 bytes per case. Native dynamic-mip array queries and canonical
plain-1D pair queries reject in normal/reference/AOT paths.

The affected 30-step ARM64 build passes. Thirty-four focused dimension,
1D/2D loading/sampling, raising, namespace, typed-load and CPU/SPIR-V
LIT pass with zero failures in 22.53 seconds; eleven dimension runtime
units pass in 2.659 seconds. Three LIT fixtures and two runtime cases
are added; the existing 2D admission diagnostic expectation is updated.
Runtime cases use unreadable pointers and check sampled/storage extents,
inactive/unbound/zero-mip/invalid-index zeros and invalid heaps. Helper
LOD controls preserve fixed layer counts as width shrinks, without
claiming native explicit-mip support.

Raising, runtime/SPIR-V code, existing load/store/status/atomic policy,
advertisements, descriptor materialization, ABI 8 and layouts remain
unchanged. Other shapes/mips/fields, bound/static images, full-suite,
external CTS, adapter-matrix and owned D3D12/conformance closure remain
open. `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native plain-2D texture dimensions (VM, 2026-11-25)

The native reproduction raised scalar/pair texture dimensions but left
them without CPU lowering, failing SIMDization for a divergent pair.
Plain heap-backed FP32/i32 `Texture2D`/`RWTexture2D` queries now lower
to the existing metadata width/height helper in any stage, without a
sampler or derivatives. Width-only, height-only and paired queries share
one admission/lowering predicate. Nonzero/dynamic texture mips now stay
unraised rather than losing an operand the scalar/pair intrinsics cannot
represent; other result fields/aggregate uses remain unraised. Non-heap,
array/MS/other shapes and non-32-bit declarations retain explicit early
normal/reference/AOT rejection.

[`native-texture2d-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture2d-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT.
Four cases each repeat twice. Extents 5x3, 3x2 and 2x4 distinguish paired
FP32, width-only UINT UAV and height-only SINT SRV queries. The full image
has three mips but reports its base extent, and the same handle loads an
exact FP32 texel. Divergent/unbound indices, skipped-store sentinels,
all words, guards and repeats pass: 128 input bytes plus a guarded
108-byte output, exactly 236 bytes per case. A native dynamic-mip
shader rejects in all three paths instead of executing at mip zero.

The affected 31-step ARM64 build and two-step unit rebuild pass.
Twenty-five focused dimension, texture loading/sampling, raising,
namespace, typed-load and CPU/SPIR-V LIT pass with zero failures in
21.97 seconds; nine dimension runtime units pass in 1.651 seconds.
Three LIT fixtures and one metadata-only runtime case are added, and
one texture-raising fixture gains rejection/idempotence coverage.
The runtime case uses an unreadable pointer and checks sampled/storage
extents, inactive/unbound zeros and invalid heaps/indices. Portable CPU
tests also verify fragment query/load dependence, unsupported controls
and idempotence; the existing AMDGPU dimension test still passes.

Runtime/SPIR-V code, existing load/store/status/atomic policy,
advertisements, descriptor materialization, ABI 8 and argument layouts
remain unchanged. Bound/static images, broader shapes/mips/fields,
full-suite, external CTS, adapter-matrix and owned D3D12/conformance
closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native structured-buffer dimensions (VM, 2026-11-25)

Structured opcode-72 field-zero element counts now raise to the scalar
dimension intrinsic and lower to the existing raw metadata helper with
the handle's declared structure size as stride, prefix zero. DXC supplies
the HLSL stride result as a constant; it is preserved, not treated as a
second DXIL dimension field. Portable SRV/UAV, descriptor-index,
query/load, zero-size rejection and idempotence controls pass. Buffer
xy/mixed fields, aggregate uses and meaningful mips remain unsupported.

[`native-structured-buffer-dimensions.test`](../test/Tools/feme-run/HLSL/native-structured-buffer-dimensions.test)
executes SDK DXC SM6.6 heap and SM6.0 bound SRV/UAV queries in
waves 4/8, reference and ARM64 AOT. Eight execution cases each repeat
twice. Ranges 32/64/8 bytes with declared strides 12/20/12 return
counts 2/3/0, excluding partial final elements and preserving stride
results 12/20/12 even for the too-short bound view. Counts/strides at
overlapping registers prove namespace separation; legacy AOT supplies
space/register/namespace-ordered physical heaps. Divergence, every
input/output word, guards, sentinels and repeats pass: 104 input bytes
plus a guarded 128-byte output, exactly 232 bytes per case.

The affected 32-step ARM64 build passes. Twenty-nine focused buffer-
resource, namespace, raising/lowering, texture-dimension and SPIR-V
array-length LIT pass with zero failures in 14.08 seconds; eight dimension
runtime units pass in 1.557 seconds. A new runtime case checks metadata-
only counts with an unreadable pointer and a deliberately different
descriptor stride, plus partial/too-short/inactive/unbound behavior.
One native LIT fixture and one runtime case are added; two portable
fixtures are extended.

Runtime/SPIR-V code, load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
This is native HLSL count/stride CPU evidence, not full-suite, broader
format, external CTS, adapter-matrix or owned D3D12/conformance closure.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native byte-address buffer dimensions (VM, 2026-11-24)

Opcode-72 field-zero `ByteAddressBuffer`/`RWByteAddressBuffer` queries
now raise to the scalar dimension intrinsic and lower to the existing raw
metadata helper with stride one/prefix zero. The result is bytes, not
DWORDs or structured elements. Canonical i8 handles and unused/zero mip
operands are supported; structured handles, buffer xy fields, mixed/
aggregate uses and meaningful mips remain unsupported. Existing portable
dimension fixtures cover raw SRV/UAV handles, helper arguments, descriptor
indices, rejection and idempotence.

[`native-raw-buffer-dimensions.test`](../test/Tools/feme-run/HLSL/native-raw-buffer-dimensions.test)
executes SDK DXC SM6.6 heap and SM6.0 bound queries in waves 4/8,
reference and ARM64 AOT. Eight cases each repeat twice. Byte sizes
20/28/4/88 produce exactly those counts, not 5/7/1/22 DWORDs.
Different counts at overlapping registers prove SRV/UAV namespace
separation; legacy AOT uses space/register/namespace-ordered physical
heaps. Query/store use of the output handle, divergence, every input/output
word, guards, sentinels and repeats pass: 52 input bytes plus a guarded
88-byte output, exactly 140 bytes per case.

Two new runtime cases verify odd-byte metadata counts without reading
an unreadable data pointer, inactive/unbound zeros, invalid-index bounds
without touching the heap and preserved prefix/stride behavior.
The affected ARM64 build passes 32 steps; 28 focused raw/typed-resource,
namespace, raising/lowering, texture-dimension and SPIR-V array-length
LIT pass in 7.07 seconds, with zero failures. Seven dimension runtime
units pass in 1.329 seconds. One native fixture adds one LIT test; two
portable fixtures are extended and two runtime cases added.

Runtime/SPIR-V code, load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
Structured DXIL count/stride queries and broader format/full-suite,
external CTS, adapter-matrix or owned D3D12/conformance closure remain
open. `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native typed-buffer dimensions (VM, 2026-11-24)

Typed-buffer opcode-72 field-zero queries now raise to
`llvm.dx.resource.getdimensions.x` with unused/zero mip operands, then
lower to the existing CPU typed element-count helper. Portable tests
reproduced both missing links and now check scalar/three/four-component
handles, descriptor indices, query/load coexistence and idempotence.
Unsupported fields, mixed extracts, aggregate uses, meaningful mips and
raw/structured DXIL queries remain unraised; raw/xy CPU controls retain
their original ABI. Texture and SPIR-V dimension behavior is unchanged.

[`native-typed-buffer-dimensions.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-dimensions.test)
executes SDK DXC SM6.6 heap and SM6.0 bound SINT/UINT/FP32 SRV/UAV
queries in normal waves 4/8, reference and ARM64 AOT. Sixteen execution
cases each repeat twice. RGB32 views sized 32/40/56/20/8/68 bytes
return 2/3/4/1/0/5 complete 12-byte texels, including zero for a bound
view too short for one texel. Mixed R32/RG32/RGBA32 controls return
8/5/3/5/1/4 from the same bytes and four-component shader handles.
Distinct counts at overlapping registers prove SRV/UAV namespace
separation; legacy AOT uses space/register/namespace-ordered physical
heaps. Divergence, every input/output word, guards, sentinels and repeats
pass: 224 input bytes plus a guarded 128-byte output, exactly 352 bytes.

The affected ARM64 build passes 31 steps. Twenty-five focused native
typed-resource, namespace, raising/round-trip, CPU/SPIR-V lowering and
texture-dimension LIT pass with zero failures in 7.43 seconds. Five existing
typed-dimension runtime units pass in 1.264 seconds, including complete-
element, inactive/unbound and unreadable-pointer metadata/bounds cases.
Three new fixtures add three tests.

This adds dimension raising/CPU lowering only: runtime/SPIR-V code,
load/store/status/atomic policy, format advertisements, descriptor
materialization, ABI 8 and argument layouts remain unchanged. Raw/
structured DXIL dimensions and broader format, full-suite, external CTS,
adapter-matrix or owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native narrow RGB32 typed loads (VM, 2026-11-24)

[`native-narrow-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-narrow-typed-buffer-loads.test)
adds SDK DXC SM6.6 heap and SM6.0 bound scalar/vector-two SINT/UINT/
FP32 SRV/UAV loads on wider RGB32 descriptors alongside matched R32/
RG32 controls. Sixteen execution cases cover both widths and encodings
in normal waves 4/8, reference and ARM64 AOT, each repeated twice.
Modern properties/legacy uses retain narrow handles, signedness and access
class; legacy AOT uses space/register/namespace-ordered physical heaps.

Both widths use physical 12-byte RGB32 texels, select R/RG without
copying distinct Z, and reject a final texel missing Z even when R/G fit.
Upper/negative-bit-pattern indices return zero. Exact signed/high/
non-FP32-exact integers, negative zero, subnormal, infinities and signed
quiet-NaN payloads survive without arithmetic. Namespace separation,
valid-end loads, divergence, all input/output words, guards, inactive-store
sentinels and repeats pass. Shared layouts compare six 56-byte inputs
plus a guarded 296-byte raw output: exactly 632 bytes at either width.
The scalar's entire 37-word trailing sentinel region remains 42.

Nineteen focused native typed-resource, namespace, raising/round-trip and
lowering LIT pass with zero failures in 8.12 seconds. The existing fixture
is extended without a new LIT test, implementation changes or rebuild.
This is narrow native CPU read/bounds evidence, not new stores or Vulkan
advertisements, general/non-32-bit formats, a broader/full-suite, external
CTS, adapter-matrix or owned D3D12/conformance closure. Raising/lowering
policy, runtime/SPIR-V code, status, atomics, raw/structured behavior,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
Bound/static descriptors remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native RGB32 four-component load defaults (VM, 2026-11-24)

[`native-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-loads.test)
now runs SDK DXC SM6.6 heap and SM6.0 bound `int4`/`uint4`/`float4`
SRV/UAV loads on RGB32 SINT/UINT/FP32, alongside the existing R32/
RGBA32 controls. Eight added execution cases cover normal waves 4/8,
reference and ARM64 AOT, each repeated twice. Existing modern/legacy
raising retains four-component handles and signedness/access class.

Physical RGB32 texels remain 12 bytes despite four-component shader
results. Valid loads preserve RGB and supply integer alpha 1 or FP32
alpha bits 1065353216. Missing-Z, upper-index and negative-bit-pattern
index 0xffffffff loads return all zero, including alpha. Exact signed/
high/non-FP32-exact integers, negative zero, subnormal, infinities and
signed quiet-NaN payloads survive without arithmetic. Distinct SRV/UAV
inputs at identical registers prove namespace separation; legacy AOT
uses space/register/namespace-ordered physical heaps. Valid-end loads,
divergence, every input/output word, guards, inactive-store sentinels and
both repeats pass: six 56-byte inputs plus a guarded 584-byte output,
exactly 920 compared bytes per case.

Nineteen focused native typed-resource, namespace, raising/round-trip and
lowering LIT pass with zero failures in 6.36 seconds. The existing fixture
is extended without a new LIT test, implementation changes or rebuild.
This is native CPU default-channel/bounds evidence, not new RGB32 stores,
Vulkan advertisements, general/non-32-bit format closure, a broader/
full-suite, external CTS, adapter-matrix or owned D3D12/conformance result.
Raising/lowering policy, runtime/SPIR-V code, status, atomics, raw/structured
behavior, descriptor materialization, ABI 8 and argument layouts remain
unchanged. Bound/static descriptors remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) RGB32 integer read decoding (VM, 2026-11-24)

The shared CPU runtime now gives `R32G32B32_UINT` and
`R32G32B32_SINT` their physical 12-byte size, copies exactly three integer
words and supplies alpha one. Typed scalar/vector-two/vector-four and
integer image loads reuse this decoder. Dimensions count complete texels
without dereferencing data, but still treat null data as unbound. The RGB
integer component mask also fixes transparent-black border alpha at one.

[`native-int3-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-int3-typed-buffer-loads.test)
is extended with RGB32 layouts alongside RGBA32. SDK DXC SM6.6 heap and
SM6.0 bound `int3`/`uint3` SRV/UAV loads execute in normal waves 4/8,
reference and ARM64 AOT. Existing vector-four helpers/XYZ selection
preserve exact signed/high/non-FP32-exact bits. RGB uses a real 12-byte
stride; RGBA discards distinct W. Missing RGB Z/RGBA W and upper/negative
indices read all zero. Namespace separation, valid-end loads, divergence,
every input/output word, guards and two repeats pass: 520 RGB or 600 RGBA
bytes per case, including a guarded 296-byte output. Legacy AOT uses
space/register/namespace-ordered physical heaps.

Five new runtime cases cover both formats' narrow/wide typed reads,
masked/partial/invalid accesses using an unreadable pointer, complete-
element/inactive/unbound dimensions, integer image loads, fixed-alpha
borders and unsupported typed-store no-ops. The affected ARM64 build
passes 24 steps, followed by a two-step corrected-unit rebuild. All 76
selected typed/dimensions/border/integer-image-load units pass in 16.89
seconds. Nineteen focused native typed-resource, namespace, raising/
round-trip and lowering LIT pass in 12.67 seconds, with zero failures;
the native fixture adds execution cases, not a new LIT test.

RGB32 integer read support is not store support or a format advertisement.
Vulkan advertisements, raising/lowering policy, SPIR-V code, status,
atomics, raw/structured behavior, descriptor materialization, ABI 8 and
argument layouts remain unchanged. This is CPU-only evidence, not a
broader/full-suite, external CTS, adapter-matrix or owned D3D12/conformance
result. Bound/static descriptors remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native three-component integer typed loads (VM, 2026-11-24)

[`native-int3-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-int3-typed-buffer-loads.test)
executes SDK DXC SM6.6 heap and SM6.0 bound `int3`/`uint3` SRV/UAV
loads on RGBA32_SINT/RGBA32_UINT in normal waves 4/8, reference and
ARM64 AOT modes. Modern properties/legacy uses preserve three-component
handles, signedness and access class; existing vector-four integer helpers
and XYZ selection execute without implementation changes.

Distinct inputs at identical SRV/UAV registers prove namespace separation;
legacy AOT supplies space/register/namespace-ordered physical heaps.
Five lanes read three complete elements after a prefix texel, then
partial/upper indices. Complete texels discard distinct W while preserving
XYZ; missing W returns all zero even when XYZ fits. Index 0xffffffff
also returns zero from all four views. Exact signed/high bits, extrema
and adjacent non-FP32-exact integers survive without floating conversion.
Divergent signed UAV copies retain sentinels. Every word of four 76-byte
inputs and a guarded 296-byte output passes twice: 600 compared bytes
per mode, including all texel/output guards.

Focused native typed resources, Clang typed-buffer execution, namespace/
kind, DXIL raising/round-trip and CPU typed/scalar/vector-two lowering/
normalization LIT pass nineteen tests with zero failures in 6.19 seconds;
one fixture adds one test without implementation changes or a rebuild.
This establishes native RGBA32 integer-three CPU evidence, not RGB32-
integer decoding, other-format/non-32-bit closure, a broader/full-suite,
external CTS, adapter-matrix or owned D3D12 view/conformance result.
Raising/lowering policy, stores, status, atomics, raw/structured behavior,
descriptor materialization, runtime/SPIR-V code, ABI 8 and argument
layouts remain unchanged. Bound/static D3D12 descriptors and broader
conformance remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) three-component typed-load lowering (VM, 2026-11-24)

CPU lowering now sends three-component i32/FP32 typed loads through
existing vector-four helpers, then selects XYZ with the shared texel-
result narrowing helper. This replaces calls to nonexistent typed `v3`
helpers without changing runtime code or ABI. The physical descriptor
format controls stride/bounds; a vector-four result is not a forced
16-byte memory access. Raw/non-32-bit paths retain existing behavior.

[`resource-lowering-v3-typed-loads.ll`](../test/Transforms/CPU/resource-lowering-v3-typed-loads.ll)
reproduced the old path and now checks FP32/signed/unsigned i32 helper
selection, XYZ order, zero-extended indices, cleanup and idempotence,
with raw/half-vector-three controls. Native
[`native-float3-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-float3-typed-buffer-loads.test)
executes SDK DXC SM6.6 heap and SM6.0 bound FP32 SRV/UAV loads on
RGB32/RGBA32 in normal waves 4/8, reference and ARM64 AOT modes.
Three-component handles/access classes survive raising. Distinct inputs
at register zero prove namespace separation; AOT supplies physical heaps.
RGB32's stride is 12 bytes; complete RGBA32 texels discard distinct W,
but missing W makes the whole CPU texel invalid even when XYZ would fit.
Missing RGB32 Z and upper/negative indices also read all zero. Exact
special FP32 bits, valid-end loads, divergence, every input/output word,
guards, inactive sentinels and two repeats pass: 264 RGB-layout bytes or
304 RGBA-layout bytes, including a guarded 152-byte output.

The affected ARM64 build passes 25 steps. Nine focused tests pass in
7.91 seconds; resource-lowering/CPU-unit regressions including those tests
pass 244 with zero failures in 31.12 seconds. Two fixtures add two tests.
This is portable i32/FP32 lowering and native FP32 CPU evidence, not native
three-component integer, RGB32-integer/other-format/non-32-bit closure,
a broader/full-suite, external CTS, adapter-matrix or owned D3D12 view/
conformance result. Raising, stores, status, descriptor materialization,
runtime/SPIR-V code, ABI 8 and argument layouts are unchanged. Bound/
static D3D12 descriptors and broader conformance remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native scalar/two-component typed-buffer loads (VM, 2026-11-24)

[`native-narrow-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-narrow-typed-buffer-loads.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound scalar R32 and
two-component RG32 SINT/UINT/FP32 SRV/UAV loads in normal waves 4/8,
reference and ARM64 AOT modes. Shader widths match physical formats.
Modern properties and legacy result uses recover the narrow handle
widths, preserving signedness and access class; existing scalar/vector-two
CPU helpers execute without vector-four fallback.

Distinct inputs at identical SRV/UAV registers prove namespace separation;
legacy AOT supplies space/register/namespace-ordered physical heaps.
Five lanes cover three complete elements after a prefix guard, then
partial/upper indices. RG32's final element lacks Y and returns both
components zero; upper/negative-bit-pattern indices return zero at both
widths. Exact signed/high/non-FP32-exact integers and negative-zero/
subnormal/infinity/quiet-NaN FP32 bits survive without arithmetic.
Divergent signed UAV copies retain sentinels. Every input/output word,
prefix/suffix guard and both repeats pass: 248 scalar-layout bytes or
512 two-component-layout bytes per mode.

Focused native typed resources, Clang typed-buffer execution, namespace/
kind, DXIL raising/round-trip, CPU typed lowering/normalization and
scalar/vector-two SPIR-V texel-buffer lowering LIT pass sixteen tests
with zero failures in 5.02 seconds; one fixture adds one test without
implementation changes or a rebuild. This is narrow CPU load/bounds
evidence, not three-component/other-format/non-32-bit closure, a broader/
full-suite, external CTS, adapter-matrix or owned D3D12 view construction/
conformance result. Store admission, status, atomics, raw/structured
behavior, descriptor materialization, runtime/SPIR-V code, ABI 8 and
argument layouts are unchanged. Bound/static D3D12 descriptors and broader
conformance remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native four-component typed-buffer loads (VM, 2026-11-24)

[`native-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-loads.test)
executes SDK DXC SM6.6 heap and SM6.0 bound SINT/UINT/FP32 `Buffer`/
`RWBuffer` loads on six R32/RGBA32 formats, each as SRV and UAV views,
in normal waves 4/8, reference and ARM64 AOT modes. Existing opcode-68
raising preserves four-component handles, signedness and access class;
existing vector helpers use physical descriptor formats and element indices.

Distinct inputs at identical logical SRV/UAV registers prove namespace
separation. Legacy AOT uses physical heaps ordered by space/register/
namespace, not SRVs followed by UAVs. Wide inputs contain a prefix texel,
three complete texels and a fourth missing W; incomplete/upper/negative-
bit-pattern accesses read all zero. Valid R32 vector loads return zero
G/B and numeric alpha one, not the invalid-load alpha zero. Exact integer
high/non-FP32-exact bits and negative-zero/subnormal/infinity/quiet-NaN
FP32 bits survive without arithmetic. Five lanes cover valid-end accesses
and divergence. Every input word and the guarded 584-byte output pass
twice per mode: 1,040 bytes in each wide layout, 680 in each narrow layout.

Focused native typed loads/stores/atomics, Clang typed-buffer execution,
namespace/kind, DXIL resource raising/round-trip and CPU typed lowering/
normalization LIT pass thirteen tests with zero failures in 4.81 seconds.
One fixture adds one test without implementation changes or a rebuild.
This is bounded CPU load/bounds evidence, not owned D3D12 view construction,
scalar/shorter-vector/other-format/non-32-bit closure, a broader/full-suite,
external CTS or adapter-matrix result. Store admission, status, atomics,
raw/structured behavior, descriptor materialization, runtime/SPIR-V code,
ABI 8 and argument layouts remain unchanged. Bound/static D3D12
descriptors and broader conformance remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) full-mask typed-buffer stores (VM, 2026-11-24)

Opcode 69 mask-15 i32/FP32 stores through narrower one/two/three-component
typed handles now preserve all four payload channels in a canonical vector
store. Handle width/signedness stay intact; existing vector helpers honor
the bound format. Narrowing to a scalar helper would incorrectly replace
other channels with 0/0/1 on RGBA32 descriptors. This closes the scalar
store gap found by the preceding typed-atomic probe, not all masked stores.

Active types are validated before IR construction. Empty/sparse/dynamic/
oversized masks, nonmatching partial masks, mixed types and non-32-bit
promotion remain unraised without partial mutation. Portable raising/CPU
tests check shorter handles, nonbroadcast component order, four-channel
helper selection, element indices, cleanup and idempotence. The real
DirectX forward/raise round-trip preserves a scalar handle with four
FP32 payload channels.

[`native-scalar-typed-stores.test`](../test/Tools/feme-run/HLSL/native-scalar-typed-stores.test)
executes SDK DXC SM6.6 heap and SM6.0 bound scalar SINT/UINT/FP32 stores
against R32 and RGBA32 descriptors in normal waves 4/8, reference and
ARM64 AOT modes. Six format cases check every broadcast channel,
exact signed/high/non-FP32-exact integer and special FP32 bits, divergent
stores, upper/negative-bit-pattern indices, full texel guards and two
repeats. Legacy AOT supplies physical heaps, not object binding YAML.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes 25 steps; changed-line clang-format is clean.
Relevant DXIL/CPU transforms, CPU units, runner and runtime LIT pass
1,720 with 4 unsupported and zero failures in 87.34 seconds; three
fixtures add three tests. No full-suite, external CTS, adapter-matrix,
general partial-mask/other-format/non-32-bit typed closure or owned-device
result is claimed. Loads/status, atomics, raw/structured behavior,
runtime/SPIR-V code, ABI 8 and argument layouts are unchanged. Bound/
static D3D12 descriptors and broader conformance remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native R32_SINT/R32_UINT typed-buffer atomics (VM, 2026-11-24)

The new [`native-typed-buffer-atomics.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-atomics.test)
executes SDK DXC SM6.6 heap and SM6.0 bound typed atomics in normal
waves 4/8, reference and ARM64 AOT modes. All nine opcode-78 operations
are checked across R32_SINT/R32_UINT descriptors, plus opcode-79
successful/failed compare-exchange. Signedness survives modern scalar
and legacy atomic-only four-component fallback handles. Existing typed
CPU helpers use descriptor formats and element indices. Legacy AOT uses
a physical heap, not object binding YAML.

Five lanes initialize their own signed/unsigned elements with atomic
exchange on every repeat. Exact old values, high-bit/adjacent non-FP32-
exact integers, signed/unsigned extrema, UINT_MAX + 1 wraparound and
divergent increments are scheduling-independent. Upper index 7 and
negative-bit-pattern index 0xffffffff return zero for add/compare-exchange
on both formats without modifying valid state or guards. All words of
two 28-byte state buffers and a guarded 464-byte output pass twice per
mode.

Ordinary scalar typed-store initialization exposed an open SM6.6 gap:
DXC emits mask-15 broadcast stores but the raiser requires mask width
to match the scalar handle width. Those calls remain unraised. Atomic
exchange initialization establishes atomic evidence only, not new
ordinary typed-load/store admission or legacy width inference.

Focused native/Clang resource-atomic, DXIL raising and CPU atomic LIT
passes sixteen tests with zero failures in 2.98 seconds; one fixture
adds one test without implementation changes or a rebuild. No broader/
full-suite, contention, memory-order/barrier, other-format/image/int64
atomic, external CTS, adapter-matrix or owned-device result is claimed.
Descriptor materialization, raw/structured behavior, status, images/
sampling, runtime/SPIR-V code, ABI 8 and argument layouts are unchanged.
Bound/static D3D12 descriptors and broader conformance remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W2(b) native raw/structured i32 buffer atomics (VM, 2026-11-24)

The new [`native-buffer-atomics.test`](../test/Tools/feme-run/HLSL/native-buffer-atomics.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound i32 resource atomics in
normal waves 4/8, reference and ARM64 AOT-object modes. Native opcode 78
raising checks add/and/or/xor, signed/unsigned min/max and exchange;
opcode 79 checks compare-exchange. Existing getpointer plus monotonic
atomicrmw/cmpxchg and CPU helpers are reused. Modern layouts, legacy
placeholders, stride 12 and field sub-offsets 4/8 are checked.
Legacy AOT supplies a physical heap, not object binding YAML.

Five lanes each initialize and own two state words on each repeat.
Exact old values, high-bit/adjacent non-FP32-exact integers, signed/
unsigned extrema, UINT_MAX + 1 wraparound, successful/failed comparisons
and even-lane increments pass without depending on lane scheduling.
Inactive lanes retain the old-value sentinel and leave state unchanged.
Upper/negative-bit-pattern raw addresses and structured indices return
zero for add/compare-exchange without changing valid state or guards.
Every word of two 64-byte state buffers and a 744-byte old-value output
is checked twice per mode.

Focused native, retained Clang resource-atomic, DXIL raising and CPU
atomic LIT passes fourteen tests with zero failures in 2.55 seconds;
one fixture adds one test. No implementation change required a rebuild
or broader/full-suite run. This is bounded i32 buffer execution, not
contention, memory-order/barrier conformance, new typed/image/int64
atomic breadth, external CTS, an adapter-matrix or owned D3D12.
Descriptor materialization, legacy partial/coalesced-load limits, status,
images/sampling, runtime/SPIR-V code, ABI 8 and argument layouts remain
unchanged. Bound/static D3D12 descriptors and broader conformance remain
open; `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) native packed FP32 structured-buffer breadth (VM, 2026-11-24)

The new [`packed-structured-float.test`](../test/Tools/feme-run/HLSL/packed-structured-float.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound float2/float3/float4
field loads and stores through normal waves 4/8, reference and ARM64
AOT-object paths. Import/raising checks all three FP32 widths, modern
field layouts, legacy stride placeholders, 12/16/20-byte strides and
field offset 4. Legacy loads use complete leading-component runs; AOT
uses an explicit physical heap, not object binding YAML.

Four complete input records precede a fifth missing its last component.
Last-complete reads succeed; partially present vectors, upper index 5
and negative-bit-pattern index 0xffffffff read all zero. Writes to those
partial/invalid records leave every input word unchanged. Valid copies
retain each record/trailing guard, including the 12-byte float3 write.
Five lanes, divergent copies and fifteen output records per width are
checked twice in every mode, comparing all 732 output bytes and input
words exactly. No FP32 arithmetic intervenes: negative zero, positive/
negative subnormals, infinities, signed quiet-NaN payloads, adjacent values
near one and negative/fractional values preserve their bits.

Focused native/raising/CPU packed-buffer LIT passes eight tests with zero
failures in 3.56 seconds; one fixture adds one test. No implementation
change required a rebuild or broader/full-suite run. Raw-load admission,
legacy partial/coalesced-width limits, status handling, images/sampling,
runtime/SPIR-V code, artifact ABI 8 and argument layouts are unchanged.
This is bounded native CPU copy/bounds evidence, not general FP32
arithmetic conformance, external CTS, an adapter-matrix or owned D3D12.
Bound/static D3D12 descriptors and broader conformance remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) packed raw/structured DXIL loads (VM, 2026-11-24)

Opcode 139 now raises contiguous masks 1/3/7/15; legacy opcode 68 infers
width only from a complete leading run of consumed components. Packed
two/three/four-component i32/FP32 loads use the existing CPU vector helpers;
scalar type support is preserved. Modern explicit widths survive partial
result uses. Invalid masks, sparse/isolated-later legacy uses, packed
non-32-bit/mixed types, insufficient return fields, status/aggregate uses
and unused results stay unraised without partial mutation or duplicate
reads. Raw unused coordinates become poison; structured indices/sub-
offsets and vector bounds are preserved.

Portable raising/CPU tests check widths, both encodings, reordered/
duplicate extracts, modern partial uses, scalar i64, rejected calls,
coordinate/stride arithmetic and repeated-pass idempotence. Actual SDK
DXC SM6.6 heap and SM6.0 bound compute shaders execute `Load2`/`Load3`/
`Load4` and structured uint4/float3 fields in normal waves 4/8, reference
and ARM64 AOT-object paths. Exact integer/FP32 bits, five lanes, divergent
uses, guards, every word of a 784-byte output and two checked repeats pass.
Last-valid vector reads succeed; partly out-of-bounds vectors and large
unsigned byte addresses return all zero. A separate tail descriptor avoids
legacy source-width coalescing at one address; general legacy partial/
coalesced-width semantics remain outside this evidence. Legacy AOT takes
an explicit physical heap; object binding YAML stays unsupported.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes 25 steps; changed-line clang-format is clean.
Relevant DXIL/CPU transforms, CPU units, runner and runtime LIT pass
1,714 with 4 unsupported and zero failures in 74.71 seconds; three new
fixtures add three tests. Stores, status handling, images/sampling,
runtime/SPIR-V implementation, artifact ABI 8 and argument layouts are
unchanged. No full-suite, external CTS, adapter-matrix or owned D3D12
result is claimed. Bound/static D3D12 descriptors, broader conformance
and owned-device execution remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) packed raw/structured DXIL stores (VM, 2026-11-24)

Native opcode 140 and legacy opcode 69 raw/structured stores now raise
contiguous i32/FP32 masks 3/7/15 into two/three/four-component canonical
stores. Scalar behavior is preserved. Empty/sparse/dynamic/oversized
masks, packed non-32-bit types and mismatched active fields remain
unraised without partial vector construction or duplicate writes.
Raw unused coordinates become poison; structured indices/sub-offsets
remain separate. Existing CPU vector helpers receive a packed write,
not scalar stores that could partially commit an out-of-bounds vector.

Portable raising/CPU tests verify component order, both encodings,
coordinate/stride arithmetic, cleanup and idempotence. Actual SDK DXC
SM6.6 heap-backed and SM6.0 bound compute shaders execute `Store2`,
`Store3`, `Store4` and structured uint4/float3 fields through normal
waves 4/8, reference and ARM64 AOT-object paths. Five lanes, divergent
masks, exact integer/negative-fractional FP32 bits, per-width/per-record
guards and two explicitly checked repeats pass. Three-component stores
write exactly 12 bytes; partly out-of-bounds packed writes and large
byte addresses leave all words unchanged. Legacy AOT uses an explicit
physical heap; object-mode binding YAML remains unsupported.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes; changed-line clang-format is clean. Relevant
DXIL/CPU transforms, CPU units, runner and runtime LIT pass 1,711 with
4 unsupported and zero failures in 70.85 seconds; three new fixtures
add three tests. No full-suite, external CTS, adapter-matrix or owned
D3D12 result is claimed. Loads/status handling, images/sampling,
runtime/SPIR-V implementation, artifact ABI 8 and argument layouts
are unchanged. Bound/static D3D12 descriptors, broader conformance and
owned-device execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) native FP32/SINT/UINT 2D/array three-mip texel loads (VM, 2026-11-24)

The existing SDK DXC SM6.6 heap-backed 2D/plain-array `Load` fixtures now
also execute three rectangular non-power-of-two mips with extents 5x3,
2x1 and 1x1. Two array layers remain fixed. Signed XY offsets select
first/last texels and distinct RGBA components; omitted offsets remain
zero. Five lanes select mips -1/0/1/2/3.

Twelve output words per lane check valid plain/array texels, lower/upper
mips and every independent lower/upper X/Y/layer bound. Invalid accesses
read zero without aliasing adjacent rows/layers/subresources. Negative
quarter-valued FP32 components use exact `asuint` bits; SINT/UINT data
checks high-bit/negative and adjacent non-FP32-exact integers without
float conversions. Output retains the existing scalar raw-store path;
no wider raw-store admission is added.

FP32/SINT/UINT variants pass native import/raising, normal waves 4/8,
reference and ARM64 AOT-object execution with 248-byte guarded output,
five lanes and repeat 2. Original one- and two-mip execution regressions
remain; the two-mip variants also gain import/raising checks.
Focused LIT passes both expanded fixtures with zero failures in 5.74
seconds. No new discovered tests or compiler/runtime implementation
change required a rebuild or broader/full-suite run.

Implicit sampling, artifact ABI 8 and argument layouts are unchanged.
This is bounded native CPU execution evidence, not D3D12 mip/format
support, owned-device execution, an adapter-matrix or external Vulkan
CTS result. Bound/static D3D12 descriptors, broader conformance and
owned-device execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) native FP32 1D/array and cube/array explicit-gradient sampling (VM, 2026-11-24)

Actual SDK DXC SM6.6 heap-backed 1D/plain-array and cube/plain-array
shaders execute plain/shader-clamped `SampleGrad` against three real
mips. 1D widths 4/2/1 retain two fixed layers; scalar U/dX and negative
U/dY distinguish mips 0/1/2 with signed/omitted scalar offsets and
distinct RGBA components. Scalar FP32 cube texels use square face
extents 4x4, 2x2 and 1x1 with six/twelve physical faces.

Cube face-local tangent gradients distinguish mips 0/1/2 on both
screen axes across all six faces and both array elements. Directions
and gradients scale together by one/two, preserving the projected
footprint and checking raw-major-axis handling. Shader MinLod floors
0.5/1.5 produce exact FP32-bit half-mip blends; independent plain-
gradient samples check sampler MinLod=MaxLod=1.

Native import/raising checks scalar/shape-matched gradients/results
and clamp/offset forwarding, retaining unused scalar cube offsets.
Normal waves 4/8, reference and ARM64 AOT-object execution pass with
five/thirteen lanes, output guards and repeat 2. Together with the
prior spatial fixtures, native gradient execution evidence spans all
seven ordinary raised texture shapes.

Focused gradient LIT passes twelve tests with zero failures in 21.35
seconds; two new fixtures add two tests. Retained native spatial,
import, canonical and transform regressions pass. No compiler/runtime
implementation changed, so no rebuild or broader/full-suite run was
needed. Implicit sampling, artifact ABI 8 and argument layouts are
unchanged. This is bounded native CPU execution evidence, not owned
D3D12 execution, an adapter-matrix or external Vulkan CTS result.
Broader conformance, MS sampling, bound/static D3D12 descriptors and
owned-device execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) native FP32 2D/array and 3D explicit-gradient sampling (VM, 2026-11-24)

Actual SDK DXC SM6.6 heap-backed 2D/plain-array and 3D shaders now execute
plain/shader-clamped `SampleGrad` against three real mips. Rectangular
2D extents 4x2, 2x1 and 1x1 retain two fixed array layers; rectangular
3D extents 4x2x2, 2x1x1 and 1x1x1 shrink depth. Live U/dX, negative
V/dY and 3D W/dX gradients distinguish mips 0/1/2 on both screen axes.
Signed/omitted XY/XYZ offsets and distinct texels/components/layers
are preserved.

Shader MinLod floors 0.5/1.5 produce exact FP32-bit half-mip blends;
independent plain-gradient samples check sampler MinLod=MaxLod=1.
Native import/raising verifies plain/clamped calls and offset/clamp
forwarding. Normal waves 4/8, reference and ARM64 AOT-object execution
all pass with five lanes, output guards and repeat 2.

Focused gradient LIT passes six tests with zero failures in 19.23 seconds.
Two new fixtures add two tests; existing import/canonical regressions
remain. No compiler/runtime implementation changed, so no new build or
broader/full-suite run was needed. Implicit sampling, artifact ABI 8
and argument layouts are unchanged. This is native CPU execution evidence,
not owned D3D12 execution, an adapter-matrix or external Vulkan CTS result.
Native 1D/cube gradient execution is not added. Broader conformance, MS
sampling, bound/static D3D12 descriptors and owned-device execution remain
open; `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) FP32 cube/array explicit-LOD sampling (VM, 2026-11-24)

Heap-backed FP32 `TextureCube::SampleLevel`/`TextureCubeArray::SampleLevel`
now share checked admission/lowering in any stage. Default samplers,
three-component directions or four-component direction/array-element
coordinates, FP32 LOD and result widths one through four up to the
declared texel width are supported. The unused scalar i32 offset may be
zero, undef or poison; no spatial cube offset is introduced. Helpers
receive live explicit LOD, six zero derivatives, zero bias, separate
elements and no shader MinLod clamp. Sampler LOD behavior is unchanged.

All `SampleLevel` calls now use checked matching; the legacy fallback
retains only implicit 2D/cube sampling. Transforms verify narrowing,
reflection, cleanup, idempotence and malformed fallback exclusion.
Every-stage admission checks placeholders and invalid offsets. Compiled
fragments distinguish all six faces, two cubes, three mips, spatial/
component values and all result widths, with helper-only lanes, one/
three quads, waves 4/8, masks, guards and repeats. Actual SDK DXC SM6.6
cube/plain-array shaders execute two real mips through normal waves 4/8,
reference and ARM64 AOT-object paths, checking exact FP32-bit half-mip
blends, negative/upper LOD, sampler clamps at mip 1, all faces/elements,
thirteen lanes, guards and repeat 2. Padded canonical offsets explicitly
fail all three compilation paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes. Relevant CPU transforms/units, runner and runtime
LIT passes 1,635 with 4 unsupported and zero failures in 76.36 seconds.
Three fixtures and two units add five passes. This is targeted native
CPU execution evidence, not a new full-suite, adapter-matrix or external
Vulkan CTS result. Other sampling, runtime/SPIR-V lowering, artifact ABI 8
and argument layouts are unchanged. Broader conformance, MS sampling,
bound/static D3D12 descriptors and owned-device execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) native 1D/array and 3D multi-mip explicit-LOD sampling (VM, 2026-11-24)

The existing SDK DXC SM6.6 FP32 `SampleLevel` fixtures now also execute
three real mips. 1D/plain-array widths 5/2/1 preserve two fixed array
layers; rectangular 3D extents 4x2x2, 2x1x1 and 1x1x1 shrink depth.
Signed scalar/XYZ offsets and omitted offsets, distinct texels/components
and alternating array layers distinguish the mip-major storage.

Five lanes use LOD -1, 0.5, 1, 1.5 and 3, checking image LOD clamps,
half-mip blends and sampler MinLod=MaxLod=1. New outputs store exact FP32
bits with `asuint`, rather than truncating sampled values to integers.
Import/raising, normal waves 4/8, reference and ARM64 AOT-object execution
all pass with guards and repeat 2. Original one-mip regressions remain
and gain import/raising checks.

Focused LIT passes both expanded fixtures with zero failures in
11.91 seconds; no new discovered tests are claimed. No compiler/runtime
implementation changed, so no new build or broader suite was needed.
This is native CPU execution evidence, not owned D3D12 execution,
D3D12 mip/format support, an adapter-matrix or external Vulkan CTS result.
Broader sampling conformance, MS sampling, bound/static descriptors and
owned-device execution remain open. Artifact ABI 8 and argument layouts
are unchanged; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) FP32 2D/array explicit-LOD sampling (VM, 2026-11-24)

Heap-backed FP32 `Texture2D::SampleLevel`/`Texture2DArray::SampleLevel`
now use shared checked admission/lowering in any stage. Default samplers,
shape-matched U/V or U/V/layer coordinates, FP32 LOD, constant signed XY
offsets and scalar/vector results no wider than the declared texel
(one through four) are supported. The old zero-offset fallback no longer
admits malformed 2D explicit sampling. Helpers receive live explicit LOD,
zero derivatives/bias, separate layers and no shader MinLod clamp;
sampler LOD limits remain in the runtime.

Transforms and every-stage admission verify offsets/shapes, zero
derivatives, narrowing, reflection and idempotence. Compiled fragment
arrays vary mips/layers/coordinates with all result widths, helpers,
partial waves, masks, guards and repeats. Native SDK DXC SM6.6 plain/
array shaders execute three rectangular mips through normal/reference/
ARM64 AOT-object paths, including signed/omitted offsets, rows/layers/
components, half-mip blends, negative/upper LOD and sampler min/max
clamps, waves 4/8, five lanes, guards and repeat 2. Invalid canonical
offsets fail normal/reference/AOT admission explicitly.

The assertions-enabled ARM64 affected-tool/CPU-unit build passes with
the existing runner switch warning. Focused CPU transforms/units,
runner and runtime LIT passes 1,630 with 4 unsupported and zero failures
in 77.38 seconds. Three fixtures and two units add five passes. No new
full-suite, adapter-matrix or external Vulkan CTS result is claimed.
Implicit 2D/cube sampling, runtime/SPIR-V lowering, artifact ABI 8 and
argument layouts are unchanged. Broader conformance, bound/static
D3D12 descriptors and owned-device execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) native 1D/array and 3D multi-mip loads (VM, 2026-11-24)

The existing SDK DXC SM6.6 FP32/SINT/UINT load fixtures now also execute
three real mips through normal/reference/AOT-object paths. The 1D/plain
array fixture uses widths 5/2/1 with two fixed array layers, signed
offsets, first/last texels, distinct components and invalid X/layer/mips.
The 3D fixture uses extents 4x2x2, 2x1x1 and 1x1x1 with shrinking depth,
signed XYZ offsets, first/last texels, distinct components and upper
X/Y/Z plus lower/upper mip bounds. Integer outputs preserve high-bit/
negative and non-FP32-exact values.

All six added native variants pass import/raising checks, normal waves
4/8, reference and ARM64 AOT-object execution with five lanes, guards
and repeat 2. Original one-mip checks remain. Focused LIT passes all four
expanded fixtures with zero failures in 4.01 seconds; no new discovered
test count is claimed. No compiler/runtime implementation changed, so
no new build or broader suite run was needed.

This extends native CPU execution evidence, not owned D3D12 execution.
No full-suite, adapter-matrix, external Vulkan CTS or D3D12 mip/format
support claim is added. Non-32-bit DXIL texels, MS sampling, broader
conformance, bound/static descriptors and W2(a)/W2(b)/W3(b) remain open.
Artifact ABI 8 and argument layouts are unchanged;
`CreateDevice` remains `E_NOTIMPL`.

## W2(a)/W3(b) runner mip-chain preparation and native loads (VM, 2026-11-24)

`feme-run` now accepts `mip-levels` in [1, 32], default 1, for
`images`/`image-bindings`; MS images still require one mip. Chains require
nonzero extents. Checked mip-major layouts halve/clamp spatial extents
and 3D depth, retaining fixed physical array/cube layers. Checked
cumulative offsets reject overflow before allocation, alongside existing
row/slice/layer and host limits. Single-mip defaults, zero-fill and
repeated-dispatch storage ownership are unchanged.

Canonical normal/reference/AOT-object tests distinguish non-power-of-two
1D/2D plain/array and 3D mips, shrinking depth, fixed layers, mip-31
bounds and trailing zero-fill. Cube/array gradients test mip-major faces,
the second cube and a linear half-mip blend. Native SDK DXC SM6.6
FP32/SINT/UINT 2D/plain-array shaders execute two mips in all three paths,
with signed offsets, layers/components, invalid mips, exact integer
bits, waves 4/8, five lanes, guards and repeats. Invalid YAML and
image-binding preparation are checked separately; no bound-image
execution or new native 1D/3D multi-mip execution is claimed.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2 feme-run` build
passes with the existing `X8_D24_UNORM` switch warning. Focused runner
plus CPU runtime LIT passes 417 with 4 unsupported and zero failures
in 53.06 seconds. Three new fixtures add three passes. No new full-suite,
adapter-matrix or external Vulkan CTS result is claimed.

Counts/layouts describe CPU storage, not D3D12 mip/format support.
Non-32-bit DXIL texels, MS sampling, broader conformance, bound/static
D3D12 descriptors and owned-device execution remain open. Artifact ABI 8
and argument layouts are unchanged; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) runner multisample preparation and native execution (VM, 2026-11-24)

`feme-run` YAML now accepts `2d-ms`/`2d-ms-array` images with a positive
`sample-count`, default 1. Non-MS dimensions require count 1; MS extents
require nonzero X/Y with no depth component and MS arrays require
positive layers. The same schema applies to `images`/`image-bindings`.
The checked one-mip layout stores each texel's samples contiguously,
with sample-aware row/slice pitches and separate physical layers.
Invalid counts/extents/layers, row/slice/layer overflow and host
allocation limits are explicitly diagnosed. Single-sample defaults,
zero-fill, data copying and repeated-dispatch ownership are unchanged.

Actual SDK DXC SM6.6 plain/array `float4`/`int4`/`uint4` MS shaders now
execute through normal/reference/AOT-object paths. The four-sample
fixture distinguishes all samples, rows/layers/components, signed/
omitted offsets, negative/upper samples and layers, waves 4/8, seven
lanes, guards and repeats. Integer outputs preserve high-bit/negative
and non-FP32-exact values. Separate canonical tests cover counts 1/2/8,
zero-filled unspecified samples, last-row/layer addressing, ten lanes,
guards and repeats in all three paths. Invalid YAML tests include
image bindings and object mode.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2 feme-run` build
passes with the existing `X8_D24_UNORM` switch warning. Focused all
runner plus CPU runtime LIT passes 414 with 4 unsupported and zero
failures in 38.03 seconds. Two new fixtures add two passes.
No new full-suite, adapter-matrix or external Vulkan CTS run is claimed.

Counts are CPU descriptor inputs, not an MSAA-quality/support claim.
Mip-chain YAML, MS sampling, broader conformance, bound/static D3D12
descriptors and owned D3D12 execution remain open. Artifact ABI 8 and
argument layouts are unchanged; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

## W2(a)/W3(b) integer multisample texel-load CPU execution (VM, 2026-11-24)

Heap-backed signed/unsigned i32 `Texture2DMS::Load`/
`Texture2DMSArray::Load` now execute in any stage with paired/three-component
i32 coordinates, an i32 sample and constant signed XY offsets. Matching
scalar types and result/texel widths one through four use existing integer
helpers and shared narrowing without FP32 conversions. Mip zero, the
live sample and separate layers need no sampler or derivatives. Native
opcode 66 raising and omitted-offset normalization are unchanged.

Integer runtime sample bounds now match FP32, preventing negative/upper
samples from aliasing another texel/row/layer. SPIR-V integer users share
the correction without lowering changes. Runtime tests cover exact
signed/unsigned components, counts 1/2/4, rectangular spatial/layer
bounds, invalid samples/mips and masks. Compiled normal/reference
compute tests distinguish four samples, X/Y/layers/components, all
result widths, signed offsets, bounds, waves 4/8, five lanes, guards and
repeats. High-bit/negative and adjacent non-FP32-exact values verify exact
bits. Fragment array tests add integer outputs, divergent samples/layers,
all lower/upper bounds, helper masks, one/three quads, guards and repeats.
SDK DXC SM6.6 plain/array `int4`/`uint4` shaders pass native import/raising
and AOT compilation only; runner YAML still rejects MS image preparation.
Mixed scalar types, non-32-bit texels, too-wide results, non-heap handles
and dynamic/undefined/poison or partial offsets remain rejected.
Every-stage admission covers FP32/i32 and each undefined/poison XY
component; dynamic integer offsets fail normal/reference/AOT admission.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused LIT passes 1,335 in 44.00 seconds; full LIT passes 4,238 with
15 skipped, 10 unsupported and zero failures among 4,263 discovered
tests in 85.76 seconds. Five new tests add five passes.

MS sampling, runner MS preparation, bound/static descriptors and owned
D3D12 execution remain open. Existing FP32 MS/single-sample loads,
sampling, artifact ABI 8 and argument layouts are unchanged;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) FP32 multisample texel-load CPU execution (VM, 2026-11-24)

Heap-backed `Texture2DMS::Load`/`Texture2DMSArray::Load` now execute in
any stage with FP32 results of widths one through four, shape-matched
i32 coordinates, an i32 sample and constant signed XY offsets. Native
opcode 66 raises to `llvm.dx.resource.load.ms` for `dx.MSTexture`,
preserving the sample index instead of interpreting it as a mip.
Existing 2D/array helpers receive mip zero and the live sample index.
Offsets affect only X/Y; layers remain separate. Loads need no sampler
or derivatives; MS sampling is still unsupported.

FP32 runtime sample bounds now prevent invalid samples from aliasing
another texel/row/layer, including negative indices. Existing mip,
spatial/layer bounds and masks remain enforced. SPIR-V FP32 users share
the correction without lowering changes. Runtime tests cover rectangular
extents, components, sample counts 1/2/4, invalid samples/mips and masks.
Compiled normal/reference compute tests distinguish four samples,
X/Y/layers/components, all result widths, signed offsets, bounds,
waves 4/8, five lanes, guards and repeats. Fragment array tests cover
divergent samples/layers, all lower/upper bounds, helper masks,
one/three quads, partial waves, guards and repeats.
Native SDK DXC SM6.6 plain/array FP32 shaders pass import/raising and
AOT compilation; integer shaders raise but explicitly fail CPU admission.
Runner YAML still rejects MS image preparation: native MS execution is
not claimed. Dynamic/undefined/poison or partial offsets remain rejected.
Status/aggregate result uses remain raw without duplicate raised loads.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused LIT passes 1,330 in 36.64 seconds; full LIT passes 4,233 with
15 skipped, 10 unsupported and zero failures among 4,258 discovered
tests in 78.46 seconds. Eight new tests add eight passes.

Integer MS CPU loads, runner MS preparation, bound/static descriptors
and owned D3D12 execution remain open. Artifact ABI 8 and argument
layouts are unchanged; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed. No new adapter-matrix or external
Vulkan CTS result is claimed.

## W2(a)/W3(b) integer 2D/array texel-load CPU execution (VM, 2026-11-24)

Heap-backed signed/unsigned i32 `Texture2D::Load`/`Texture2DArray::Load`
now execute in any stage with paired `(X,Y)` or three-component
`(X,Y,layer)` i32 coordinates, an i32 mip, constant signed XY offsets and
matching result/texel scalar types. Scalar/vector widths one through
four use the existing integer helpers and shared narrowing without FP32
conversions. Wrapping adds offset only X/Y; layers remain separate.
Sample zero needs no sampler/derivatives. Native omitted-offset raising
is unchanged.

Integer runtime checks now match FP32: both per-mip spatial extents,
invalid mips and independent layer bounds return zero on invalid
accesses instead of aliasing another row/subresource. Existing SPIR-V
integer users share this bounds correction; lowering is unchanged.
Transforms verify offsets, narrowing, reflection, image-only signature
growth, cleanup and idempotence. Mixed scalar types, non-32-bit texels,
too-wide results, non-heap handles and dynamic/undefined/poison or
partial offsets remain rejected. Every-stage admission now covers both
scalar types and each undefined/poison XY component. Runtime tests cover
exact signed/unsigned components, rectangular extents, layers, invalid
mips and false masks.

Compiled normal/reference compute tests distinguish rectangular mips
0/1/2, X/Y, layers/components, all result widths, signed offsets, bounds,
invalid mips, waves 4/8, five lanes, guards and repeats. High-bit/negative
and adjacent non-FP32-exact values verify exact bits. Fragment array
tests add integer outputs, divergent mips/layers, each lower/upper
XY/layer/mip bound, helper masks, partial waves, guards and repeats.
Actual SDK DXC SM6.6 plain/array `int4`/`uint4` bindless shaders execute
through normal/reference/AOT paths with signed/omitted offsets, exact
components, invalid mips, five lanes, guards and repeats on one mip;
runner YAML still prepares one mip. Dynamic-offset admission rejects
in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,322 in 40.45 seconds;
full FeMe LIT passes 4,225, skips 15 and marks 10 unsupported, with zero
failures among 4,250 discovered tests in 87.71 seconds. Six new tests add
six passes; timings are not controlled speedups.

Existing FP32 loads, 1D/3D loads, sampling, artifact ABI 8 and argument
layouts are unchanged. Non-32-bit texels and multisampled DXIL loads
remain outside this milestone. Native import plus canonical CPU execution
is not owned D3D12 execution. Broader conformance, bound/static descriptors
and owned D3D12 execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) FP32 2D/array texel-load CPU execution (VM, 2026-11-24)

The existing heap-backed `Texture2D::Load`/`Texture2DArray::Load` CPU path
now supports constant signed XY offsets and scalar/vector FP32 results
up to the declared texel width (one through four) in any stage. Shared
admission/lowering requires paired `(X,Y)` or three-component
`(X,Y,layer)` i32 coordinates and an i32 mip. Wrapping adds offset only
X/Y; layers stay separate. Existing helpers receive sample zero,
explicit mip and true mask without samplers or derivatives.

The old zero-offset-only fallback is removed from lowering and the
image-access scan. Malformed coordinates, padded three-component array
offsets, integer/non-FP32 texels, too-wide results, non-heap handles and
dynamic/undefined/poison or partially undefined offsets remain rejected.
The legacy array unit now uses two spatial offset components.
Native omitted undefined/poison XY offsets raise to zero; partial
offsets remain preserved and unsupported by CPU admission. Canonical
undefined/poison offsets are not normalized.

The shared FP32 runtime now checks both per-mip spatial extents and
invalid mips. Layers are independently bounded, not mip-scaled; invalid
accesses read zero instead of aliasing another row/subresource. Existing
SPIR-V FP32 users share this runtime bounds correction; lowering is
unchanged. Transforms verify offsets, narrowing, reflection, image-only
signature growth, cleanup and idempotence. Every-stage admission tests
check valid/dynamic/undefined/poison offsets and each XY component.
Runtime tests cover rectangular extents, layers, invalid mips and masks.

Compiled normal/reference compute tests distinguish rectangular mips
0/1/2, X/Y, layers and components with all result widths, signed offsets,
bounds, invalid mips, waves 4/8, five lanes, guards and repeats. Fragment
tests add divergent mips/layers, both bounds axes, invalid layers/mips,
helpers, partial waves, masks, guards and repeats. Actual SDK DXC SM6.6
plain/array bindless shaders execute through normal/reference/AOT paths
with signed/omitted offsets, components, invalid mips, five lanes, guards
and repeats on one mip; runner YAML still prepares one mip.
Dynamic-offset admission rejects in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,316 in 46.95 seconds;
full FeMe LIT passes 4,219, skips 15 and marks 10 unsupported, with zero
failures among 4,244 discovered tests in 85.88 seconds. Eight new tests
add eight passes; timings are not controlled speedups.

Integer 2D/array and multisampled DXIL loads remain outside this milestone.
Existing 1D/3D loads, sampling, artifact ABI 8 and argument layouts are
unchanged. Native SDK import plus canonical CPU execution is not owned
D3D12 execution. Broader conformance, bound/static descriptors and owned
D3D12 execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) integer 1D/array texel-load CPU execution (VM, 2026-11-24)

Heap-backed signed/unsigned i32 `Texture1D::Load` and
`Texture1DArray::Load` now execute in any stage. Shared admission/lowering
requires scalar i32 X or paired `(X,layer)` coordinates, an i32 mip,
constant signed scalar spatial offsets and scalar/vector results up to
the declared texel width (one through four), with matching scalar types.
Wrapping adds offset only X; layers stay separate. Existing integer
helpers and shared result narrowing preserve exact bits without FP32
conversions, samplers or derivatives. Native omitted-offset raising is
unchanged.

The integer runtime now checks per-mip width and invalid mips, matching
the FP32 helpers. Array layers are independently bounded, not mip-scaled;
invalid accesses read zero instead of aliasing another subresource.
Existing SPIR-V integer users share this runtime bounds correction;
SPIR-V lowering is unchanged.

Transforms verify forwarding, integer offsets, narrowing, reflection,
image-only signature growth, cleanup and idempotence. Mixed scalar types,
non-32-bit texels, too-wide results, non-heap handles and dynamic/undefined/
poison offsets remain rejected. The existing admission unit now covers
FP32/i32 in fragment, vertex, compute and unannotated functions. Runtime
tests check signed/unsigned component bits, per-mip X/layer bounds,
invalid mips and false masks.

Compiled normal/reference compute tests distinguish mips 0/1/2, layers,
X and components with all result widths, signed offsets, bounds, invalid
mips, wave sizes 4/8, five lanes, guards and repeated prepared dispatches.
High-bit/negative values and adjacent non-FP32-exact integers verify
exact-bit preservation. Fragment tests add integer outputs, divergent
mips/layers, invalid accesses, helper masks, partial waves, guards and
repeats. Actual SDK DXC SM6.6 plain/array `int4`/`uint4` bindless shaders
execute through normal/reference/AOT paths with signed/omitted offsets,
exact components, invalid mips, five lanes, guards and repeats on one
mip; runner YAML still prepares one mip. Dynamic-offset admission rejects
in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,308 in 50.32 seconds;
full FeMe LIT passes 4,211, skips 15 and marks 10 unsupported, with zero
failures among 4,236 discovered tests in 83.02 seconds. Six new tests add
six passes; timings are not controlled speedups.

Existing FP32 loads, 3D loads, sampling, artifact ABI 8 and argument
layouts are unchanged. Non-32-bit 1D/array/3D loads, non-fragment implicit
1D/3D sampling and real shader MinLod clamps on ordinary `Sample` remain
unsupported. Native SDK import plus canonical CPU execution is not
owned D3D12 execution. Broader conformance, bound/static descriptors and
owned D3D12 execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) FP32 1D/array texel-load CPU execution (VM, 2026-11-24)

Heap-backed FP32 `Texture1D::Load` and `Texture1DArray::Load` now execute
in any stage. Shared admission/lowering requires scalar i32 X or paired
`(X,layer)` coordinates, an i32 mip, constant signed scalar spatial offsets
and scalar/vector results up to the declared FP32 texel width (one through
four). Wrapping integer adds offset only X; layers stay separate. The
existing FP32 helpers receive explicit mip and sample zero, without
samplers or stage derivatives. Native omitted undefined/poison spatial
offsets normalize to zero; canonical undefined/poison offsets still reject.

The shared FP32 1D/array runtime now checks per-mip width and invalid mips
before fetching. Array layers remain independently bounded, not mip-scaled;
invalid accesses read zero instead of aliasing another subresource.
Existing SPIR-V FP32 users share this runtime bounds correction;
SPIR-V lowering is unchanged.

Transforms check coordinate/offset forwarding, separate layers, narrowing,
reflection, image-only signature growth, handle cleanup and idempotence.
Malformed shapes, integer texels, too-wide results, non-heap handles and
dynamic/undefined/poison offsets remain rejected. Admission tests cover
fragment, vertex, compute and unannotated functions; runtime tests check
per-mip widths, layer bounds, invalid mips and false masks.

Compiled normal/reference compute tests distinguish mips 0/1/2, layers,
X and components with all four result widths, signed offsets, bounds,
invalid mips, wave sizes 4/8, five lanes, guards and repeated prepared
dispatches. Fragment tests add divergent mips/layers, invalid accesses,
helpers, one/three quads, partial waves, masks, guards and repeats.
Actual SDK DXC SM6.6 bindless plain/array shaders execute through normal/
reference/AOT paths with signed/omitted offsets, components, invalid mips,
five lanes, guards and repeats on one mip; runner YAML still prepares one
mip. Dynamic-offset admission rejects in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 994 in 23.51 seconds; full FeMe LIT
passes 4,205, skips 15 and marks 10 unsupported, with zero failures among
4,230 discovered tests in 77.10 seconds. Eight new tests add eight passes;
timings are not controlled speedups.

Integer 1D/array loads, non-32-bit 3D loads, non-fragment implicit sampling
and real shader MinLod clamps on ordinary `Sample` remain unsupported.
Existing 3D loads, sampling, artifact ABI 8 and argument layouts are
unchanged. Native SDK import plus canonical CPU execution is not owned
D3D12 execution. Broader conformance, bound/static descriptors and owned
D3D12 execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) integer 3D texel-load CPU execution (VM, 2026-11-24)

Heap-backed signed/unsigned i32 `Texture3D::Load` now executes in any stage.
Shared admission/lowering requires three-component i32 XYZ coordinates,
an i32 mip, constant signed XYZ offsets and scalar/vector results up to
the declared texel width (one through four), with matching scalar types.
The existing integer volume-load helper, shared wrapping coordinate adds
and result narrowing preserve exact bits without FP32 conversions,
samplers or stage derivatives. Native omitted-offset raising is unchanged.

Integer runtime loads now check all three per-mip extents and invalid mips
before fetching, like FP32 loads. Negative/out-of-range coordinates and
invalid mips read zero instead of aliasing another row/slice at smaller
mips. Existing SPIR-V integer users share this bounds correction;
SPIR-V lowering is unchanged.

Transforms check integer offset arithmetic, explicit mip/mask, narrowing,
reflection, image-only signature growth, handle cleanup and idempotence.
Mixed float/integer results, too-wide results, non-32-bit texels, non-heap
handles and dynamic/undefined/poison offsets stay unsupported. The old
FP32 fixture retains i64 texel rejection instead of rejecting valid i32
loads. Admission checks every undefined/poison XYZ offset component in
fragment, vertex, compute and unannotated functions for both scalar types.
Runtime tests check exact signed/unsigned component bits, all lower/upper
per-mip bounds, invalid mips and a false mask.

Compiled normal/reference compute tests distinguish mips 0/1/2, XYZ and
components with all four result widths, signed offsets, bounds, invalid
mips, wave sizes 4/8, five lanes, guards and repeated prepared dispatches.
High-bit/negative values and adjacent non-FP32-exact integers verify
exact-bit preservation. Fragment tests add divergent mips, integer
outputs, helpers, partial waves, masks, guards and repeats. Actual SDK
DXC SM6.6 `Texture3D<int4>`/`Texture3D<uint4>` bindless shaders execute
through normal/reference/AOT paths with offsets, exact components,
divergent coordinates, invalid mips, five lanes, guards and repeats on one
mip; runner YAML still prepares one mip. Dynamic-offset admission rejects
in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 987 in 34.39 seconds; full FeMe LIT
passes 4,197, skips 15 and marks 10 unsupported, with zero failures among
4,222 discovered tests in 105.68 seconds. Six new tests add six passes;
timings are not controlled speedups.

Existing FP32 loads, sampling, other dimensions, artifact ABI 8 and argument
layouts are unchanged. Non-32-bit 3D loads, non-fragment implicit 3D sampling
and real shader MinLod clamps on ordinary `Sample` remain unsupported.
Native SDK import plus canonical CPU execution is not owned D3D12
execution. Broader conformance, bound/static descriptors and owned D3D12
execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) 3D texel-load CPU execution (VM, 2026-11-24)

Heap-backed FP32 `Texture3D::Load` now executes in any stage with
three-component i32 XYZ coordinates, an i32 mip, constant signed XYZ
offsets and scalar/vector results up to the declared texel width (at most
four). Lowering uses wrapping integer coordinate adds and the existing
volume-load helper, preserving explicit mip with sample zero and no
sampler or stage derivatives. Raising normalizes native DXIL's
all-undefined omitted 3D offset to zero; partially undefined offsets and
whole undefined/poison offsets in canonical calls stay rejected.

The runtime now checks all three per-mip extents before fetching, rather
than base X/Y extents. Negative/out-of-range coordinates and invalid mips
read zero, preventing higher-mip coordinates from aliasing adjacent
rows/slices. Existing SPIR-V users share this runtime bounds correction;
SPIR-V lowering is unchanged.

Transform tests check XYZ offset arithmetic, explicit mip, sample/mask,
narrowing, reflection, image-only signature growth, handle cleanup and
idempotence without derivatives. Malformed coordinates/offset widths,
non-i32 mips, integer texels, non-heap handles and out-of-texel-width
results stay unlowered. Admission tests reject dynamic, whole undefined/
poison and every individually undefined/poison XYZ offset component in
fragment, vertex, compute and unannotated functions. Runtime tests check
all lower/upper per-mip XYZ bounds, invalid mips and a false mask.

Compiled normal/reference compute tests distinguish mips 0/1/2, XYZ and
components, all four result widths, signed offsets, bounds, invalid mips,
wave sizes 4/8, five lanes, guards and repeated prepared dispatches.
Fragment tests cover divergent mips, each bounds axis, helpers, partial
waves, masks, guards and repeats. Actual SDK DXC SM6.6 bindless shaders
execute through normal/reference/AOT paths with signed offsets, components,
divergent coordinates, invalid mips, five lanes, guards and repeats on one
mip; runner YAML still prepares one mip. Dynamic-offset admission rejects
in all three paths. This is native import plus CPU execution, not
bound/static descriptor materialization or owned-device execution.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 982 in 46.12 seconds; full FeMe LIT
passes 4,191, skips 15 and marks 10 unsupported, with zero failures among
4,216 discovered tests in 136.87 seconds. Eight new tests add eight passes;
timings are not controlled speedups.

Integer 3D loads, non-fragment implicit 3D sampling and real shader MinLod
clamps on ordinary `Sample` remain unsupported. Other loading/sampling,
artifact ABI 8 and argument layouts are unchanged. Broader conformance,
bound/static descriptors and owned D3D12 execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) implicit 3D sampling CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture3D::Sample` now executes in fragment stages with
default samplers, three-component U/V/W coordinates, constant signed XYZ
offsets and scalar/vector results up to the declared texel width (at most
four). All six real coarse spatial derivatives drive existing volume LOD
selection with zero shader bias and no shader MinLod clamp, not an
LOD-zero approximation. Sampler-owned LOD behavior remains unchanged.

Transform tests check exact derivative/offset forwarding, narrowing,
reflection, image-only signature growth, handle cleanup and idempotence.
Missing W, short/dynamic/partially poison offsets, comparison samplers,
non-heap handles and out-of-texel-width results stay untouched. Admission
rejects dynamic, whole undefined/poison and every individually undefined/
poison XYZ component, plus compute, vertex and unannotated calls.
Earlier 3D bias/level fixtures retain non-fragment implicit rejection.

Compiled fragment tests independently vary signed U/V/W derivatives on
both screen axes to select mips 0/1/2, with signed XYZ offsets, all four
result widths, helper-only lanes, wave sizes 4/8, one/three quads, partial
final waves, output guards, masks and repeated prepared batches. Native
SDK DXC pixel shaders pass import/raising; real shader-clamped variants
remain unraised. This import evidence is distinct from canonical CPU
execution and does not materialize bound/static descriptors.
Normal/reference/AOT compute admission rejects even valid constant-offset
implicit 3D calls.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 975 in 67.96 seconds; full FeMe LIT
passes 4,183, skips 15 and marks 10 unsupported, with zero failures among
4,208 discovered tests in 297.78 seconds. Five new tests add five passes;
timings are not controlled speedups.

Non-fragment implicit 3D sampling, real shader MinLod clamps and 3D loading
remain unsupported. Existing 1D execution, explicit LOD, other ordinary
shapes, biased/comparison/gradient execution, SPIR-V behavior, artifact
ABI 8 and argument layouts remain unchanged. Broader sampling conformance,
bound/static descriptors and owned D3D12 execution remain open;
`CreateDevice` remains `E_NOTIMPL`. W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) explicit 3D LOD CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture3D::SampleLevel` now executes with default
samplers, three-component U/V/W coordinates, FP32 LOD, constant signed XYZ
offsets and scalar/vector results up to the declared texel width (at most
four). Explicit LOD reaches the existing volume sampler in any stage
with six zero derivatives, zero shader bias and no shader MinLod clamp;
sampler-owned LOD behavior is unchanged. Implicit DXIL 3D sampling/loading
is not promoted.

Transform tests check LOD/XYZ offset forwarding, six zero derivatives,
narrowing, reflection, image-only signature growth, handle cleanup and
idempotence. Missing W, short/dynamic/partially poison offsets, comparison
samplers, non-heap handles and out-of-texel-width results stay untouched.
Admission tests reject dynamic, whole undefined/poison and every
individually undefined/poison XYZ component in every stage. The previous
3D bias fixture now retains implicit `Sample` rejection instead of rejecting
`SampleLevel`. Compiled fragment tests select mips 0/1/2 despite lane-uniform
coordinates, with signed offsets, all four result widths, helpers, partial
waves, guards and repeats. Normal/reference compute tests select divergent
mips with sampler minimum/maximum LOD clamps.

Actual SDK DXC SM6.6 bindless 3D shaders execute through normal/reference/
AOT paths with signed XYZ offsets, components, divergent coordinates/LODs,
five lanes, guards and repeats on one mip. This adds native import plus
CPU execution evidence, not owned-device execution; runner image YAML
still prepares only one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 970 in 34.64 seconds; full FeMe LIT
passes 4,178, skips 15 and marks 10 unsupported, with zero failures among
4,203 discovered tests in 261.65 seconds. Six new tests add six passes;
timings are not controlled speedups. Existing 1D execution, other ordinary
shapes, biased/comparison/gradient execution, SPIR-V behavior, artifact
ABI 8 and argument layouts remain unchanged.

Broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open; owned `CreateDevice` remains `E_NOTIMPL`.
W2(a)/W2(b)/W3(b) remain open. No new adapter-matrix or external Vulkan CTS
result is claimed.

## W2(a)/W3(b) implicit 1D sampling CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture1D::Sample` and `Texture1DArray::Sample` now
execute in fragment stages with default samplers, scalar U or `(U,layer)`,
constant signed scalar offsets and scalar/vector results up to the declared
texel width (at most four). Real coarse dU/dX and dU/dY drive existing 1D
LOD/sampling helpers with zero shader bias and no shader MinLod clamp,
not an LOD-zero approximation. Array layers remain undifferentiated.

Transform tests check exact derivative/offset forwarding, layers, narrowing,
reflection, image-only signature growth, handle cleanup and idempotence.
Missing layers, dynamic/poison offsets, out-of-texel-width results and
compute calls stay untouched; admission tests reject dynamic/undefined/
poison offsets and non-fragment calls. Compiled fragment tests independently
vary positive/negative U derivatives on both screen axes to select mips
0/1/2, with signed offsets, independent layers, all four result widths,
helpers, partial waves, guards and repeats. Native SDK DXC plain/array
pixel shaders pass import/raising; real shader-clamped variants remain raw.
Native import is distinct from canonical CPU execution and owned D3D12
execution. Normal/reference/AOT compute admission rejects even valid
constant-offset implicit 1D calls.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 964 in 41.53 seconds; full FeMe LIT
passes 4,172, skips 15 and marks 10 unsupported, with zero failures among
4,197 discovered tests in 157.87 seconds. Five new tests add five passes;
timings are not controlled speedups. DXIL 1D loading, other ordinary shapes,
explicit LOD, biased/comparison/gradient execution, SPIR-V behavior,
artifact ABI 8 and argument layouts remain unchanged.

Broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open; owned `CreateDevice` remains `E_NOTIMPL`.
W2(a)/W2(b)/W3(b) remain open. No new adapter-matrix or external Vulkan CTS
result is claimed.

## W2(a)/W3(b) explicit 1D LOD CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture1D::SampleLevel` and `Texture1DArray::SampleLevel`
now execute with default samplers, scalar U or `(U,layer)` coordinates,
FP32 LOD, constant signed scalar offsets and scalar/vector results up to
the declared texel width (at most four). Explicit LOD is preserved in any
stage with zero derivatives/bias and no shader MinLod clamp. Array layers
remain separate; existing sampler-owned LOD behavior is unchanged.
Implicit DXIL 1D sampling/loading is not promoted.

Transform tests check LOD/offset forwarding, layers, narrowing, reflection,
image-only signature growth, handle cleanup and idempotence. Missing
layers, vector/dynamic/poison offsets, comparison samplers, non-heap handles
and out-of-texel-width results stay untouched; admission tests reject
dynamic/undefined/poison offsets in every stage. The earlier comparison
fixture now retains implicit `Sample` rejection rather than rejecting
`SampleLevel`. Compiled fragment tests select mips 0/1/2 despite lane-uniform
U, with layers, signed offsets, all four result widths, helpers, partial
waves, guards and repeats. Normal/reference compute tests select divergent
mips, independent layers and sampler minimum/maximum LOD clamps.

Actual SDK DXC SM6.6 bindless plain/array 1D shaders execute through normal/
reference/AOT paths with signed offsets, components, divergent layers/LODs,
five lanes, guards and repeats on one mip. This adds native import plus
CPU execution evidence, not owned-device execution; runner image YAML
still prepares only one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Expanded focused CPU/DXIL/sampling LIT passes 959 in 18.88 seconds, including
existing ordinary image-sampling regressions. Full FeMe LIT passes 4,167,
skips 15 and marks 10 unsupported, with zero failures among 4,192 discovered
tests in 89.51 seconds. Six new tests add six passes; timings are not
controlled speedups. Other ordinary sampling/loading shapes, biased/
comparison/gradient execution, SPIR-V behavior, artifact ABI 8 and argument
layouts remain unchanged.

Broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open; owned `CreateDevice` remains `E_NOTIMPL`.
W2(a)/W2(b)/W3(b) remain open. No new adapter-matrix or external Vulkan CTS
result is claimed.

## W2(a)/W3(b) explicit 3D gradient CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture3D::SampleGrad` now executes with default samplers,
three-component U/V/W coordinates and supplied dP/dX/dP/dY, constant signed
XYZ offsets and optional shader MinLod clamps. Scalar/vector results may
use up to the declared texel width (at most four). All six spatial
derivatives drive the existing volume LOD/sampling helpers with zero shader
bias in any stage, without synthesized derivatives or an LOD-zero
approximation. All seven raised FP32 gradient shapes have bounded CPU
execution.

Transform tests check exact derivative order, offsets, clamps, narrowing,
reflection, handle cleanup and idempotence. Malformed coordinate/gradient/
offset widths and dynamic offsets stay untouched; admission tests reject
dynamic, undefined, poison and partially undefined XYZ offsets in every
stage. Compiled fragment tests independently vary each U/V/W derivative
on both screen axes to select mips 0/1/2 despite lane-uniform coordinates,
with clamps, signed offsets, components, helpers, partial waves, guards
and repeats. Normal/reference compute tests select divergent mips 0/2
using only negative dW/dY and independently clamp them. A five-lane
normal/reference/AOT runner fixture covers plain/clamped forms, XYZ offsets,
scalar/vector components, divergent gradients/clamps, partial waves,
guards and repeats on one mip; runner image YAML still prepares one mip.
Negative runner tests reject dynamic W and partially poison XYZ offsets,
not the now-supported 3D shape.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 940 in 26.11 seconds; full FeMe LIT
passes 4,161, skips 15 and marks 10 unsupported, with zero failures among
4,186 discovered tests in 83.68 seconds. Five new tests add five passes;
timings are not controlled speedups. Existing biased/comparison execution,
ordinary DXIL sampling/loading eligibility, SPIR-V gradient handling,
artifact ABI 8 and argument layouts remain unchanged.

This is canonical CPU execution, separate from native SDK DXC import and
owned D3D12 execution. Broader sampling conformance and bound/static
descriptor materialization remain open; owned `CreateDevice` remains
`E_NOTIMPL`. W2(a)/W2(b)/W3(b) remain open. No new adapter-matrix or external
Vulkan CTS result is claimed.

## W2(a)/W3(b) explicit 1D gradient CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture1D::SampleGrad` and `Texture1DArray::SampleGrad`
now execute with default samplers, scalar dU/dX and dU/dY, constant signed
scalar offsets and optional shader MinLod clamps. Plain coordinates are
scalar U; array coordinates are `(U,layer)` with a separate, undifferentiated
layer. Scalar/vector results may use up to the declared texel width (at
most four). Supplied gradients drive existing 1D LOD helpers with zero
shader bias in any stage, without synthesized derivatives or an LOD-zero
approximation. Ordinary DXIL 1D sampling/loading eligibility is unchanged.

Transform tests check scalar derivatives/offsets, layers, clamps, narrowing,
reflection, handle cleanup and idempotence. Vector gradients/offsets and
missing layers stay untouched; admission tests reject dynamic/undefined/
poison offsets in every stage. Compiled fragment tests independently use
positive dU/dX or negative dU/dY to select mips 0/1/2 despite lane-uniform U,
with divergent layers/clamps, both signed offsets, scalar/vector components,
helper lanes, partial waves, guards and repeats. Normal/reference compute
tests verify divergent mips and independent layers/clamps. A five-lane
normal/reference/AOT runner fixture covers plain/clamped 1D/array forms,
signed scalar gradients/offsets, components, divergent layers/clamps, partial
waves, guards and repeats on one mip; runner image YAML still prepares one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 935 in 62.70 seconds; full FeMe LIT
passes 4,156, skips 15 and marks 10 unsupported, with zero failures among
4,181 discovered tests in 149.03 seconds. Five new tests add five passes;
timings are not controlled speedups. Existing biased/comparison execution,
ordinary DXIL sampling/loading eligibility, SPIR-V gradient handling,
artifact ABI 8 and argument layouts remain unchanged. 3D gradient calls
remain explicitly rejected, including normal/reference/AOT paths.

This is canonical CPU execution, separate from native SDK DXC import and
owned D3D12 execution. Bound/static descriptor materialization remains
open; owned `CreateDevice` remains `E_NOTIMPL`. W2(a)/W2(b)/W3(b) remain
open. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) explicit cube gradient CPU execution (VM, 2026-11-23)

Heap-backed FP32 `TextureCube::SampleGrad` and `TextureCubeArray::SampleGrad`
now execute with default samplers, shape-matched coordinates/gradients,
scalar/vector results up to the declared texel width (at most four) and
optional shader MinLod clamps. Three-component dP/dX and dP/dY feed six raw
direction derivatives to the existing cube projection/LOD runtime with zero
shader bias. Array elements remain coordinate-only. Unused zero/undef/poison
scalar offsets are accepted; nonzero/dynamic offsets remain rejected.
Supplied gradients select LOD in any stage without synthesized derivatives
or an LOD-zero approximation. Existing tangent-plane projection is unchanged.

Transform tests check derivative order, separate elements, clamps, narrowing,
reflection, handle cleanup and idempotence, retaining malformed coordinates/
gradients and nonzero offsets. Admission tests cover every stage and supported/
unsupported offsets. Compiled fragment tests independently vary all six
signed gradient components on all faces, selecting mips 0/1/2 despite
lane-uniform directions while preserving major-axis projection behavior.
Divergent clamps/elements, scalar/vector components, helpers, partial waves,
guards and repeats are checked. Normal/reference compute tests select
divergent mips on all faces and both array elements. A 13-lane normal/
reference/AOT runner fixture covers plain/clamped cube/array forms,
scalar/vector results, faces/elements, divergent gradients/clamps, partial
waves, guards and repeats on one mip; runner image YAML still prepares one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 930; full FeMe LIT passes 4,151, skips
15 and marks 10 unsupported, with zero failures among 4,176 discovered tests.
Five new tests add five passes. Existing biased/comparison execution, ordinary
DXIL sampling/loading eligibility, SPIR-V gradient handling, artifact ABI 8
and argument layouts are unchanged. 1D/array and 3D gradient CPU calls remain
explicitly rejected.

This is canonical CPU execution, separate from native SDK DXC import and
owned D3D12 execution. Bound/static descriptor materialization remains
open; owned `CreateDevice` remains `E_NOTIMPL`. W2(a)/W2(b)/W3(b) remain
open. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) explicit 2D-array gradient CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture2DArray::SampleGrad` now executes through the existing
shared array runtime. The shared admission/lowering predicate requires
three-component `(U,V,layer)` coordinates and two-component spatial gradients;
layers are never differentiated. Default samplers, scalar/vector results up
to the declared texel width (at most four), constant signed offsets and
optional shader MinLod clamps retain the plain-2D contract. Supplied gradients
drive LOD in any stage, without synthesized derivatives or an LOD-zero
approximation. Other gradient shapes remain explicitly rejected.

Transform tests check derivative ordering, separate layer forwarding,
offsets/clamps, result shaping, reflection, handle cleanup and idempotence.
Missing layers, layer-width gradients, dynamic/undefined/poison/partially
undefined offsets remain unsupported. Compiled fragment tests independently
vary all four signed gradient components to select mips 0/1/2 despite
lane-uniform U/V, with divergent layers/clamps, offsets, components, helper
lanes, partial waves, guards and repeats. Normal/reference compute tests
independently vary layer and mip. A five-lane normal/reference/AOT runner
fixture covers divergent layers, gradients/clamps, scalar/vector results,
offsets, partial waves, guards and repeats on one mip; runner image YAML
still prepares only one mip. Normal/reference/AOT rejection now uses 3D.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 925 tests in 18.93 seconds; full FeMe
LIT passes 4,146, skips 15 and marks 10 unsupported, with zero failures
among 4,171 discovered tests in 76.97 seconds. Five new tests add five
passes; timings are not controlled speedups. Existing biased/comparison
execution, ordinary DXIL sampling/loading eligibility, SPIR-V gradient
handling, artifact ABI 8 and argument layouts are unchanged.

This is canonical CPU execution, separate from native SDK DXC import and
owned D3D12 execution. Bound/static descriptor materialization remains
open; owned `CreateDevice` remains `E_NOTIMPL`. W2(a)/W2(b)/W3(b) remain
open. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) explicit 2D gradient CPU execution (VM, 2026-11-23)

Heap-backed FP32 plain `Texture2D::SampleGrad` now executes with default
samplers, shape-matched coordinates/gradients, constant signed offsets and
optional shader MinLod clamps. Scalar/vector results may use up to the
declared texel width (at most four). Supplied gradients select LOD in any
stage, without synthesized derivatives or an LOD-zero approximation.
Admission and lowering share the same predicate. Other gradient shapes,
non-heap handles and malformed coordinates/gradients/offsets remain rejected.

Compiled fragment tests independently vary all four gradient components to
select mips 0/1/2 despite lane-uniform coordinates, including divergent
clamps, signed offsets, result components, helpers, partial waves, guards
and repeats. Normal/reference compute tests verify divergent multi-mip
selection and clamps. A five-lane normal/reference/AOT runner fixture checks
offsets, scalar/vector components, partial waves, guards and repeats on one
mip; image YAML still prepares only one mip. Normal/reference/AOT rejection
now uses unsupported array gradients.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 920 tests in 18.21 seconds; full FeMe
LIT passes 4,141, skips 15 and marks 10 unsupported, with zero failures
among 4,166 discovered tests in 77.26 seconds. Five new tests add five
passes; timings are not controlled speedups. Artifact ABI 8, argument
layouts, ordinary DXIL sampling/loading eligibility, biased/comparison
execution and SPIR-V gradient handling remain unchanged.

This is canonical CPU execution, separate from native SDK DXC import and
owned D3D12 execution. Bound/static descriptor materialization remains
open; owned `CreateDevice` remains `E_NOTIMPL`. W2(a)/W2(b)/W3(b) remain
open. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) gradient-sampling compiler mapping (VM, 2026-11-23)

FP32 DXIL `SampleGrad` now raises opcode 63 against LLVM's existing forward
lowering for 1D/array, 2D/array, 3D and cube/array textures. Scalar/vector
FP32 texels up to four components use default samplers. Coordinates/layers,
dP/dX, dP/dY, signed/dynamic spatial offsets and optional real MinLod clamps
survive. Gradient width excludes array layers; cubes retain three raw-
direction components. Undefined/poison clamps select the plain intrinsic;
zero and dynamic real clamps remain clamped. Unused gradient/offset wire
slots must be undef/poison or zero.

Bias and gradient raising share complete operand/result/use validation
before adding a sample. Status/aggregate/out-of-width uses, malformed calls,
comparison samplers, half/integer texels and unsupported shapes stay unraised
without another read. Four LIT fixtures and one unit test cover seven-shape
LLVM forward/reverse roundtrips, exact operand values, scalar and two-/
three-/four-component FP32 results, idempotence, four accepted raw clamp/
dynamic cases, eighteen rejected raw cases and native SDK DXC plain/clamped
pixel-shader import for all seven shapes. Both gradient intrinsics still
fail explicit CPU admission in every stage; normal/reference/AOT compute
rejection is tested. This is compiler mapping, not gradient CPU or native
DXC execution through an owned D3D12 device.

Expanded CPU/DXIL/comparison/gradient LIT passes **915** in **14.55 seconds**.
Full FeMe LIT passes **4,136**, with **15 Skipped, 10 Unsupported and zero
failures**, from **4,161** discovered tests in **70.58 seconds**. Five added
tests add five passes. Assertions, disabled PCH, sccache and the two-worker
build limit remain; timings are not controlled speedups.

Existing biased/comparison execution, ordinary DXIL sampling, SPIR-V gradient
handling, artifact ABI 8 and argument layouts are unchanged. Gradient CPU
execution, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) 3D biased-sampling CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture3D::SampleBias` now executes in compiled fragment
stages through the existing 3D sampler helper. FP32 (U, V, W), six coarse
spatial derivatives, bias, three constant signed i32 offsets and optional
shader MinLod clamps survive. Scalar/vector result shaping, sampler
reflection and post-traversal dead-handle cleanup are retained. The shared
matcher gates admission, signature growth and lowering without broadening
ordinary DXIL 3D sampling/loading. Malformed coordinates/offset widths,
dynamic/poison/undefined or partially undefined offsets and compute/
unannotated stages still reject explicitly.

One new LIT fixture and two unit tests cover exact operands/result shaping,
idempotence/reflection, admission and compiled execution. Distinct mip/
XYZ-texel/component values isolate U-, V- and W-driven LOD on both screen
derivative axes, baseline mip 1, biased mips 0/2 and shader-clamped mip 2.
Positive/negative offsets on all three axes, divergent -1/0/+1 bias and
dynamic zero/two clamps, scalar/vector widths one through four, helper-only
lanes, wave sizes 4/8, one/three quads, partial final waves, output guards,
result masks and repeated invocation pass. Expanded fixtures verify native
SDK DXC plain/clamped 3D import and normal/reference/AOT compute rejection
for both forms. Native import is not native DXC execution through an owned
D3D12 device.

Expanded CPU/DXIL/comparison LIT passes **910** in **21.49 seconds**. Full
FeMe LIT passes **4,131**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,156** discovered tests in **145.31 seconds**. Three added tests add
three passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

This completes bounded fragment FP32 biased execution for all seven raised
texture shapes, not broader sampling conformance. Existing 1D/2D/cube biased
sampling (including arrays), comparison execution, ordinary DXIL sampling,
SPIR-V bias handling, artifact ABI 8 and argument layouts are unchanged.
Other stages, gradient mapping/execution, broader sampling conformance,
bound/static descriptor materialization and owned D3D12 execution remain
open. `CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) 1D biased-sampling CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture1D`/`Texture1DArray::SampleBias` now executes in
compiled fragment stages through the existing 1D sampler helpers. Plain
1D uses scalar FP32 U and one constant signed scalar i32 offset. Arrays
add a separate second layer coordinate; only U is differentiated and the
offset remains spatial. Bias, optional shader MinLod clamps, scalar/vector
result shaping, sampler reflection and post-traversal dead-handle cleanup
are retained. The shared matcher gates admission, signature growth and
lowering without broadening ordinary DXIL 1D sampling/loading. Malformed
coordinates, dynamic/poison/undefined offsets and compute/unannotated
stages still reject explicitly.

One new LIT fixture and two unit tests cover exact operands/result shaping,
idempotence/reflection, admission and compiled execution. Distinct layer/
mip/texel/component values, mip-0/mip-1 footprints, both screen derivative
axes, divergent layers and -1/0/+1 bias, dynamic zero/two clamps, scalar/
vector widths one through four, helper-only lanes, wave sizes 4/8, one/
three quads, partial final waves, output guards, result masks and repeated
invocation pass. Expanded fixtures verify native SDK DXC plain/clamped
1D/array import and shape-specific normal/reference/AOT compute rejection.
Native import is not native DXC execution through an owned D3D12 device.

Expanded CPU/DXIL/comparison LIT passes **907** in **10.19 seconds**. Full
FeMe LIT passes **4,128**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,153** discovered tests in **66.09 seconds**. Three added tests add
three passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

Existing 2D/cube biased sampling (including arrays), comparison execution,
ordinary DXIL sampling, SPIR-V bias handling, artifact ABI 8 and argument
layouts are unchanged. 3D biased execution, other stages, gradient mapping/
execution, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) cube biased-sampling CPU execution (VM, 2026-11-23)

Heap-backed FP32 `TextureCube`/`TextureCubeArray::SampleBias` now executes
in compiled fragment stages through the existing cube sampler helpers.
Six coarse raw-XYZ derivatives feed shared face-projection/implicit-LOD
logic; the fourth cube-array element coordinate is passed separately and
never differentiated. Bias, optional shader MinLod clamps, scalar/vector
result shaping, sampler reflection and post-traversal dead-handle cleanup
are retained. Admission, signature growth and lowering share the matcher.
Unused scalar offsets accept poison/undef or zero only; nonzero/dynamic
offsets, malformed coordinates and compute/unannotated stages still reject.

One new LIT fixture and two unit tests cover exact operands/result shaping,
idempotence/reflection, admission and compiled execution. Distinct face/
element/mip/component values distinguish all six faces, both elements,
derivative-selected mip 1, biased mips 0/2 and shader-clamped mip 2. Both
screen derivative axes, divergent elements and -1/0/+1 bias, dynamic zero/
two clamps, helper-only lanes, wave sizes 4/8, one/three quads, partial final
waves, output guards, result masks and repeated invocation pass. Expanded
fixtures verify native SDK DXC plain/clamped cube/array import and
shape-specific normal/reference/AOT compute rejection. Native import is
not native DXC execution through an owned D3D12 device.

Expanded CPU/DXIL/comparison LIT passes **904** in **10.30 seconds**. Full
FeMe LIT passes **4,125**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,150** discovered tests in **73.22 seconds**. Three added tests add
three passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

Existing 2D/array biased sampling, comparison execution, ordinary DXIL
sampling, SPIR-V bias handling, artifact ABI 8 and argument layouts are
unchanged. 1D/3D biased execution, other stages, gradient mapping/execution,
broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) array biased-sampling CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture2DArray::SampleBias` now executes in compiled
fragment stages through the shared array sampler helper. The third FP32
coordinate selects the layer separately; only U/V are differentiated and
the two signed constant offsets remain spatial. Bias, optional shader
MinLod clamps, scalar/vector result shaping, sampler reflection and
post-traversal dead-handle cleanup are retained. The shared matcher gates
admission, signature growth and lowering. Compute/unannotated stages,
other biased shapes, malformed layer coordinates and dynamic/undefined
offsets still reject explicitly.

One new LIT fixture and two unit tests cover exact lowering operands,
result shaping, idempotence/reflection, admission and compiled execution.
Distinct layer/mip/texel/component values, both screen derivative axes,
divergent layers and -1/0/+1 bias, dynamic zero/two clamps, helper-only
lanes, wave sizes 4/8, one/three quads, partial final waves, output guards,
result masks and repeated invocation pass. Expanded fixtures verify native
SDK DXC plain/clamped array pixel-shader import and array-specific normal/
reference/AOT compute rejection. Native import is not native DXC execution
through an owned D3D12 device.

Expanded CPU/DXIL/comparison LIT passes **901** in **16.27 seconds**. Full
FeMe LIT passes **4,122**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,147** discovered tests in **95.68 seconds**. Three added tests add
three passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

Existing plain 2D sampling/comparison, SPIR-V bias handling, artifact ABI 8
and argument layouts are unchanged. Other biased shapes/stages, gradient
mapping/execution, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) fragment biased-sampling CPU execution (VM, 2026-11-23)

Heap-backed FP32 `Texture2D::SampleBias` now executes in compiled fragment
stages through the shared 2D sampler helper. Real coarse U/V derivatives
select implicit LOD; bias, constant signed offsets and optional shader
MinLod clamps survive. Scalar/vector results up to the declared FP32
texel width (at most four) narrow the runtime's four-component result.
Shared admission/signature growth/lowering, sampler reflection and
post-traversal dead-handle cleanup are retained. Compute/unannotated stages,
other shapes, non-heap handles, comparison samplers and dynamic/undefined
offsets still reject explicitly.

One new LIT fixture and two unit tests cover exact lowering operands,
result shaping, idempotence/reflection, admission and compiled execution.
A combined test distinguishes derivative-selected mip 1, biased mips 0/2
and shader-clamped mip 2, using distinct mip/texel/component values. Both
screen derivative axes, divergent -1/0/+1 bias and zero/two clamps,
helper-only lanes, wave sizes 4/8, one/three quads, partial final waves,
output guards, result masks and repeated invocation pass. Existing
seven-shape LLVM roundtrips, actual SDK DXC import and normal/reference/AOT
compute rejection still pass. This is canonical execution, not native DXC
execution through an owned D3D12 device.

Expanded CPU/DXIL/comparison LIT passes **898** in **9.42 seconds**. Full
FeMe LIT passes **4,119**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,144** discovered tests in **65.33 seconds**. Three added tests add
three passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

Existing comparison execution, ordinary DXIL sampling, SPIR-V bias handling,
artifact ABI 8 and argument layouts are unchanged. Other biased shapes/
stages, gradient mapping/execution, broader sampling conformance,
bound/static descriptor materialization and owned D3D12 execution remain
open. `CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) biased-sampling compiler mapping (VM, 2026-11-23)

FP32 DXIL `SampleBias` now raises opcode 61 against LLVM's existing forward
lowering for 1D/array, 2D/array, 3D and cube/array textures. Scalar and
two-/three-/four-component FP32 texels use default samplers. Coordinates/
layers, bias, spatial offsets and optional real MinLod clamps survive.
Undefined/poison clamps select the plain intrinsic; real zero/nonzero/
dynamic clamps remain clamped. Operand/result shapes and every result use
are checked before adding a sample. Unsupported status/aggregate uses,
comparison samplers, half/integer texels and malformed calls stay unraised,
without introducing an extra read.

Four new LIT fixtures and one unit test cover seven-shape LLVM forward/
reverse roundtrips, exact operand values, raw guards, idempotence, actual
SDK DXC plain/zero-clamped/dynamic-clamped pixel-shader import and normal/
reference/AOT CPU rejection. Both biased intrinsics still fail explicit
CPU admission in fragment, compute and unannotated stages. Dead declarations
remain harmless. This is import mapping, not biased CPU execution or native
DXC execution through an owned D3D12 device.

Expanded CPU/DXIL/comparison LIT passes **895** in **7.43 seconds**. Full
FeMe LIT passes **4,116**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,141** discovered tests in **65.41 seconds**. Five added tests add
five passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

Existing comparison execution, SPIR-V bias handling, artifact ABI 8 and
argument layouts are unchanged. Biased CPU execution, gradient mapping/
execution, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) cube fragment comparison CPU execution (VM, 2026-11-23)

Heap-backed scalar FP32 `TextureCube`/`TextureCubeArray::SampleCmp` now
executes in compiled fragment stages through shared cube comparison helpers.
Six coarse raw-direction derivatives feed the existing face-projection/LOD
runtime; the fourth cube-array element coordinate is never differentiated.
References and optional shader MinLod clamps survive. Unused scalar offsets
accept poison/undef or zero only; nonzero/dynamic offsets and malformed
layers reject. Admission, signature growth and lowering share the matcher
for all six comparison shapes. Compute/unannotated stages still reject
explicitly; no implicit LOD is replaced with zero.

Two new LIT fixtures and two unit tests cover exact lowering operands,
idempotence/reflection, admission, native SDK DXC plain/clamped cube/array
pixel-shader import and compiled execution. All six faces, both cube
elements and both screen derivative axes distinguish implicit mip 1,
explicit mip 0 and clamped mip 2. Distinct face/layer/mip depths, divergent
references/layers, dynamic zero/two clamps, helper-only lanes, wave sizes
4/8, one/three quads, partial final waves, output guards, result masks and
repeated invocation pass. Native import is not native DXC execution
through an owned D3D12 device.

Selected CPU/comparison LIT passes **832** in **14.99 seconds**. Full FeMe
LIT passes **4,111**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,136** discovered tests in **137.56 seconds**. Four added tests add
four passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

Artifact ABI 8 and argument layouts are unchanged. Other stages/shapes,
broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed. No new adapter-matrix
or external Vulkan CTS result is claimed.

## W2(a)/W3(b) 1D fragment comparison CPU execution (VM, 2026-11-23)

Heap-backed scalar FP32 `Texture1D`/`Texture1DArray::SampleCmp` now executes
in compiled fragment stages through shared 1D comparison helpers. Plain
U/offset are scalar; arrays add a separate FP32 layer coordinate. Two
coarse U derivatives select implicit LOD; the layer is never differentiated.
Signed constant offsets, references and optional shader MinLod clamps
survive. Shared admission, signature growth, sampler reflection and
dead-handle cleanup remain unchanged. Compute/unannotated stages,
unsupported implicit shapes, missing-layer coordinates and dynamic/
undefined offsets reject explicitly. Ordinary DXIL 1D sampling/loading
eligibility is unchanged.

Two new LIT fixtures and two unit tests cover exact lowering operands,
idempotence/reflection, admission, native SDK DXC plain/clamped 1D/array
pixel-shader import and compiled execution. Both X- and Y-derived
footprints distinguish implicit mip 1, explicit mip 0 and clamped mip 2.
Complementary array-layer depths, divergent references/layers, dynamic
zero/two clamps, helper-only lanes, wave sizes 4/8, one/three quads, partial
final waves, output guards, result masks and repeated invocation pass.
Native import is not native DXC execution through an owned D3D12 device.

Selected CPU/comparison LIT passes **828** in **8.59 seconds**. Full FeMe
LIT passes **4,107**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,132** discovered tests in **69.41 seconds**. Four added tests add
four passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain; timings are not controlled speedups.

Artifact ABI 8 and argument layouts are unchanged. Implicit cube/array,
other stages, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) array fragment comparison CPU execution (VM, 2026-11-23)

Heap-backed scalar FP32 `Texture2DArray::SampleCmp`, including the optional
shader MinLod clamp, now executes in compiled fragment stages through the
shared array comparison helper. The third FP32 coordinate selects the
layer independently; only U/V are differentiated and signed constant
offsets remain spatial. Admission, signature growth and lowering share
the existing read-only predicate. Sampler reflection, dead-handle cleanup,
plain 2D and six-shape level-zero behavior remain unchanged. Compute/
unannotated stages, other implicit shapes, missing-layer coordinates and
dynamic/undefined offsets reject explicitly.

One new LIT fixture and two unit tests cover exact helper/derivative
operands, idempotence/reflection, admission and compiled array execution.
Complementary layer depths across three mips distinguish wrong layer and
mip selection. Divergent layers/references, per-lane dynamic zero/two
MinLod clamps, helper-only horizontal lanes, wave sizes 4/8, one/three
quads, partial final waves, output guards, result masks and repeated
invocation pass. Expanded fixtures verify plain array lowering and native
SDK DXC plain/dynamic-clamp array pixel-shader import. Native import is
not native DXC execution through an owned D3D12 device.

Selected CPU/comparison LIT passes **824** in **16.22 seconds**. Full FeMe
LIT passes **4,103**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,128** discovered tests in **129.34 seconds**. Three added tests add
three passes. Assertions, disabled PCH, sccache and the two-worker build
limit remain enabled; timings are not controlled speedups.

Artifact ABI 8 and argument layouts are unchanged. Other implicit shapes/
stages, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W3(b) fragment comparison CPU execution (VM, 2026-11-22)

Heap-backed scalar FP32 `Texture2D::SampleCmp`, including the optional
shader MinLod clamp, now executes in the compiled fragment-stage path.
Shared comparison helpers receive real coarse quad derivatives, implicit
LOD, comparison references and constant signed offsets. Sampler reflection
and dead-handle cleanup are retained. One read-only predicate gates early
admission, signature growth and lowering. Compute/unannotated stages,
other implicit shapes and dynamic/undefined offsets reject explicitly;
implicit LOD is never substituted with zero.

One LIT fixture and two unit tests cover exact derivative/reference/offset/
clamp operands, idempotence, reflection, admission and compiled execution.
Distinct mip depths distinguish derivative-selected mip 1, explicit mip 0
and shader-clamped mip 2. Helper-only horizontal lanes supply derivatives
without writing outputs. Wave sizes 4/8, one/three quads, partial final
waves, guards, result masks and repeated invocation pass. Existing normal/
reference/AOT compute admission remains rejected. This is canonical
compiled fragment evidence, not native DXC execution on an owned device.

Selected CPU/comparison LIT passes **821** in **5.48 seconds**. Full FeMe LIT
passes **4,100**, with **15 Skipped, 10 Unsupported and zero failures**,
from **4,125** discovered tests in **78.78 seconds**. Three added tests
add three passes. Assertions, disabled PCH, sccache and the two-worker build
limit are retained; timings are not controlled speedups.

Artifact ABI 8 and argument layouts are unchanged. Other implicit shapes/
stages, broader comparison conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a) implicit comparison compiler mapping (VM, 2026-11-22)

Scalar FP32 `SampleCmp` now has matching numbered opcode-64 LLVM lowering
and checked FeMe raising. Coordinates, signed spatial offsets, comparison
references and optional FP32 MinLod clamps survive. Undefined/poison clamps
select the plain canonical intrinsic; real zero/nonzero/dynamic clamps
select `samplecmp.clamp`. Malformed clamps, unsupported result uses,
default samplers and 3D textures remain unraised without an extra read.

Six new fixtures verify LLVM positive/invalid lowering, raw raising guards,
real forward/reverse roundtrips across all six comparison shapes, native
SDK DXC plain/dynamic-clamp pixel-shader import and CPU admission.
Normal/reference/AOT admission rejects both implicit forms with an explicit
derivative-aware DXIL implicit comparison sampling lowering diagnostic.
This is import/raising evidence, not implicit sampling execution; no
implicit LOD is replaced with zero.

Focused combined LIT passes **35** in **16.89 seconds**. Full FeMe LIT passes
**4,097**, with **15 Skipped, 10 Unsupported and zero failures**, from
**4,122** discovered tests in **78.90 seconds**. Serial DirectX LIT passes
**632**, with **one expected failure and one Unsupported**, from **634**
discovered tests in **105.11 seconds**. Four FeMe fixtures add four passes;
two LLVM fixtures add two passes. Assertions, disabled PCH, sccache and the
two-worker build limit are retained; timings are not controlled speedups.

Artifact ABI 8 and argument layouts are unchanged. Implicit comparison CPU
execution, shader clamps, broader sampling conformance, bound/static
descriptor materialization and owned D3D12 execution remain open.
`CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b) are
not closed. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a) cube comparison CPU execution (VM, 2026-11-22)

Heap-backed scalar FP32 `TextureCube`/`TextureCubeArray::SampleCmpLevelZero`
now executes through existing shared cube comparison helpers. Three FP32
direction components select a face; the array adds a fourth FP32 element
coordinate. Helpers receive explicit LOD zero and six zero direction
derivatives. Unused scalar i32 offsets accept poison/undef or zero, never
flow to sampling helpers, and reject nonzero/dynamic values. Admission and
lowering retain the shared predicate, sampler reflection and dead-handle
cleanup.

The runner's YAML cube preparation now supplies all six physical face
layers. Cube-array `array-layers` counts physical faces and requires an
explicit positive multiple of six (12 means two cubes). Faces must have
nonzero square extents; checked subresource-size multiplication rejects
overflow before allocation; sizes exceeding host vector allocation limits
are also rejected explicitly. Invalid cube-array counts now produce errors,
rather than describing incomplete cubes that sampling returned as zero.

Five new fixtures cover helper operands, idempotence/reflection, offset
admission, malformed cube geometry/overflow, canonical execution and actual
SDK DXC execution. Thirteen-thread partial waves and complete output guards
are checked over repeated normal/reference/AOT dispatches. Every face of
both array elements is sampled. Five comparison thresholds encode distinct
face depths as 0..5, making wrong face/element selection observable.
The LLVM forward/reverse fixture also now covers plain cubes alongside
its existing cube-array case.

Focused LIT passes **19** in **7.04 seconds**. Full FeMe LIT passes **4,093**,
with **15 Skipped, 10 Unsupported and zero failures**, from **4,118**
discovered tests in **78.58 seconds**. The added plain-cube roundtrip and
host allocation-limit case pass subsequent targeted reruns. Five new
fixtures add five passes. Assertions,
disabled PCH and the two-worker build limit are retained; timings are not
a controlled speedup comparison.

Artifact ABI remains 8 and argument layouts are unchanged. Implicit
comparison, clamps, half/vector results, broader sampling conformance,
bound image/sampler normalization and static descriptor materialization
remain open. This is bounded runner evidence, not an owned D3D12 device.
`CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b) are
not closed. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a) 1D comparison CPU execution (VM, 2026-11-22)

Heap-backed scalar FP32 `Texture1D`/`Texture1DArray::SampleCmpLevelZero`
now executes through the existing shared 1D comparison helpers. Plain
1D uses scalar FP32 U and a constant scalar i32 offset. An array adds
a second FP32 coordinate for the layer but retains one scalar spatial
offset. Admission and lowering share shape-aware eligibility, while
ordinary 2D/cube handle classification stays unchanged. This intentionally
does not enable ordinary DXIL 1D sampling/loading.

Four new fixtures check plain/array helper operands, signed scalar
offsets, sampler reflection, repeat-pass idempotence, malformed coordinate/
offset preservation, unchanged ordinary 1D `SampleLevel` and dynamic scalar
offset rejection in normal/reference/AOT. Canonical point/linear comparison
and actual SDK DXC fixtures exercise distinct layer contents, divergent
coordinates/layers, positive/negative offsets, five-thread partial waves,
complete guards and repeated normal/reference/AOT dispatches. LLVM's real
forward/reverse fixture now also covers 1D-array coordinates and a signed
scalar offset.

Focused LIT passes **14** in **8.07 seconds**. Full FeMe LIT passes **4,088**,
with **15 Skipped, 10 Unsupported and zero failures**, from **4,113**
discovered tests in **91.24 seconds**. Four new fixtures add four passes.
Assertions, disabled PCH and the two-worker build limit are retained;
timings are not a controlled speedup comparison.

Artifact ABI remains 8 and argument layouts are unchanged. Cube comparison
CPU execution, implicit comparison, clamps, half/vector results,
dynamic/undefined offsets, bound image/sampler normalization and static
descriptor materialization remain open. This is bounded runner evidence,
not full D3D sampling conformance or an owned D3D12 device.
`CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b) are
not closed. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a) array comparison CPU execution (VM, 2026-11-22)

Heap-backed scalar FP32 `Texture2DArray::SampleCmpLevelZero` now lowers
through the existing shared `feme.cpu.image.samplecmp.2darray.f32` helper.
Admission and lowering share shape-aware validation: the array requires
three FP32 coordinates, while plain 2D retains two. Both use two constant
i32 spatial offsets. The array layer is passed separately to the helper;
offsets do not modify it. Explicit LOD zero, sampler reflection and
consumed dead-handle cleanup are unchanged.

Four new fixtures verify the exact array helper operands, repeat-pass
idempotence and sampler reflection; missing-layer rejection in normal/
reference/AOT; canonical point/bilinear comparison; and actual SDK DXC
array execution. Distinct contents in two layers, divergent coordinates,
negative offsets, five-thread partial waves, complete guards and repeated
normal/reference/AOT dispatches exercise layer selection independently
of spatial offsets. The LLVM forward/reverse fixture now also covers
2D-array coordinates, comparison references and positive/negative offsets.

Focused LIT passes **9** in **5.16 seconds**. Full FeMe LIT passes **4,084**,
with **15 Skipped, 10 Unsupported and zero failures**, from **4,109**
discovered tests in **74.39 seconds**. Four new fixtures add four passes.
Assertions, disabled PCH and the two-worker build limit are retained;
timings are not a controlled speedup comparison.

Artifact ABI remains 8 and argument layouts are unchanged. 1D/cube
comparison CPU execution, implicit comparison, clamps, half/vector results,
dynamic/undefined offsets, bound image/sampler normalization and static
descriptor materialization remain open. This is bounded runner evidence,
not full D3D sampling conformance or an owned D3D12 device.
`CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b) are
not closed. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a) bounded comparison CPU execution (VM, 2026-11-22)

Heap-backed scalar FP32 `Texture2D` level-zero comparison now executes
through the existing shared `feme.cpu.image.samplecmp.2d.f32` helper.
Early CPU admission and resource lowering share one matcher for the
texture/sampler handles, two FP32 coordinates, reference and two constant
i32 texel offsets. The helper receives explicit LOD zero, zero derivatives/
bias and no shader MinLod clamp. Point comparison and bilinear comparison
filtering reuse the existing runtime rather than a second D3D sampler.
Consumed dead texture/sampler handles are removed for AOT code generation;
comparison use sets the existing sampler-heap reflection/artifact flag.

New canonical and actual SDK DXC fixtures verify point/bilinear results,
negative offsets, divergent coordinates/references, nonuniform two-entry
image/sampler heaps, five-thread partial waves, complete guards and
repeated normal/reference/AOT dispatches. Distinct image values and compare
functions make incorrect heap selection observable. A transform fixture
checks explicit LOD zero, positive/negative offsets, sampler reflection,
repeat-pass idempotence and unmodified unsupported 3D/vector/dynamic-offset
calls. The existing admission fixture now checks rejection of a default
sampler rather than rejecting all level-zero comparison.

Initial validation found dead handles reaching AOT target-type codegen;
the consumed-handle cleanup fixes that compiler issue. Fixture corrections
use the boolean `--object` option with a positional object input, and
supported scalar raw stores instead of the still-unraised native `Store2`
form. Final full FeMe LIT passes **4,080**, with **15 Skipped,
10 Unsupported and zero failures**, from **4,105** discovered tests in
**102.27 seconds**. Three new fixtures add three passes. Assertions,
disabled PCH and the two-worker build limit are retained; timings are not
a controlled performance comparison.

Artifact ABI remains 8 and argument layouts are unchanged. Bound image/
sampler normalization, static descriptor materialization, other comparison
dimensions/types, implicit comparison, clamps and dynamic/undefined offsets
remain open. This is bounded runner execution, not an owned D3D12 device
or full D3D sampling conformance. `CreateDevice` remains `E_NOTIMPL`;
W0(c), W0(g), W1 and W2(a)/W2(b) are not closed. No new adapter-matrix or
external Vulkan CTS result is claimed.

## W2(a) level-zero comparison mapping (VM, 2026-11-22)

LLVM now defines and lowers DXIL opcode 65 for scalar FP32
`llvm.dx.resource.samplecmplevelzero`; FeMe raises supported
`dx.op.sampleCmpLevelZero.f32` calls back to it. Forward lowering uses the
existing sample operand/result helpers and requires a comparison sampler.
Reverse raising validates the texture/sampler, relevant coordinate/offset
and reference types, and all result uses before adding a canonical call.
Only field-zero scalar FP32 results are modeled. Status, aggregate and
extra-component uses, malformed types, default samplers and unsupported
shapes such as 3D remain unraised without introducing duplicate reads.

New LLVM fixtures check positive/invalid forward mapping. FeMe fixtures
check raw raising and real forward/reverse roundtrips for 1D, 2D and
cube-array forms, including nonzero offsets and comparison references.
Unused cube offsets preserve poison through the shared forward helper;
the positive LLVM fixture was corrected to expect that existing behavior.
The actual SDK DXC comparison fixture now verifies canonical access after
import; valid Root Signature 1.0/1.1 linkage reaches unsupported bound
descriptor admission rather than an unraised comparison operation.

A canonical bindless fixture checks explicit CPU rejection in normal,
reference and AOT compilation: DXIL comparison sampling lowering is not
yet implemented. Implicit `SampleCmp` (opcode 64), clamps, half/vector
results and CPU comparison execution are outside this increment. No
static sampler or bound image/sampler descriptor is materialized.

All automated validation uses LIT. Focused FeMe coverage passes **861**
in **14.71 seconds**. Full FeMe LIT passes **4,077**, with **15 Skipped,
10 Unsupported and zero failures**, from **4,102** discovered tests in
**157.62 seconds**. Three added FeMe fixtures add three passes. DirectX
LIT passes **630**, with **one Expectedly Failed and one Unsupported**,
from **632** discovered tests in **97.36 seconds**, using one worker.
An initial eight-worker DirectX run lost a worker without a test-specific
failure; its partial result is not counted as completed coverage, and
the cause is not established. The serial rerun completed successfully.
Assertions, disabled PCH and the two-worker build limit are retained.
Timings are not a controlled performance comparison.

Artifact ABI remains 8 and shader argument layouts are unchanged.
Descriptor preparation, static sampler materialization, general CBVs,
multiple inline parameters and owned D3D12 execution remain open.
`CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b) are
not closed. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a) native legacy sampler handles (VM, 2026-11-22)

Legacy pre-SM6.6 sampler bindings now reach static-mode preflight. The
private `ResourceMetadata` reader interprets the sampler entry's seventh
operand as default/comparison mode, validates it and preserves it in the
binding. `buildHandleType` reconstructs sampler-class `dx.Sampler` handles
through the existing `createHandle` raising/cast bridge. Registers, spaces,
range sizes and relative indexing remain intact. Mono, unknown and malformed
modes remain unraised for standard admission to reject; a sampler kind
mislabeled as an SRV is not reconstructed.

A new transform fixture checks both modes, finite/unbounded ranges,
dynamic rebasing and bridges retaining opaque consumers. The prior
unsupported-kind fixture now names its actual metadata ID, rather than
accidentally testing a missing ID.

The real SDK DXC fixture now verifies exact static-mode mismatch errors in
normal/reference/AOT compilation, including Root Signature 1.0 and 1.1.
The SDK accepts these layouts without `/Vd`; no SDK rejection is claimed.
Valid comparison linkage still fails on the unraised comparison operation.
Ordinary `Sample`/`SampleLevel` can use existing access raising, but valid
explicit and inferred compilation still rejects unsupported bound image/
sampler descriptors. Root-mode validation remains opt-in. This intentionally
advances the ordinary sampling diagnostic boundary; it does not establish
static descriptor materialization or shader sampling execution.

All automated validation uses LIT. Focused coverage passes **858** in
**4.70 seconds**. Full FeMe LIT passes **4,074**, with **15 Skipped,
10 Unsupported and zero failures**, from **4,099** discovered tests in
**69.15 seconds**. The new transform fixture adds one pass. Assertions,
disabled PCH and the two-worker build limit are retained. An initial
relink encountered executable locks during another run; retry succeeded
without terminating its processes. Timings are not a controlled speedup.

Artifact ABI remains 8 and shader argument layouts are unchanged. Bound
descriptor preparation, static sampler materialization, comparison access,
general CBVs, multiple inline parameters and owned D3D12 execution remain
open. `CreateDevice` is still `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)
are not closed. No new adapter-matrix or external Vulkan CTS result is claimed.

## W2(a) static sampler modes (VM, 2026-11-21)

Explicit-root preflight now matches visible static sampler filters to the
mode of canonical `dx.Sampler` handles. Default declarations accept
ordinary/minimum/maximum filters; comparison declarations require
comparison filters. Both reduction bits are used, because maximum filters
also set bit 7. The existing static register/space/visibility lookup is
shared with range coverage. Helper traversal, unrelated-function and
dead-handle handling remain unchanged. Table/native-heap sampler contents
are not inspected.

The [Direct3D functional specification](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm),
section 22.3.34, defines mode/filter violations as undefined sampling
behavior. The measured SDK DXC accepts the mismatched declarations without
`/Vd`; no SDK rejection is claimed.

Two unit cases cover all 36 valid filters with four declared mode values
and both signature versions (288 combinations), unchanged table handling,
native heaps, helpers, dead handles and stage-disjoint static samplers.
A canonical IR fixture verifies exact function/register/space/mode/filter
errors in normal/reference/AOT compilation. A separate native DXC fixture
checks accepted layouts and preserves the existing unsupported bound
sampling errors in inferred/explicit modes. These unraised DXC operations
do not yet reach canonical sampler preflight; static sampler descriptor
raising/materialization/execution is not established.

All automated validation uses LIT. Focused coverage passes **855** in
**10.91 seconds**; the rebuilt full suite passes **4,073**, with **15
Skipped, 10 Unsupported and zero failures**, from **4,098** discovered
tests in **73.94 seconds**. Four added passes are two unit cases and two
source fixtures. Assertions, disabled PCH and the memory-safe job limit
are retained; timings are not a controlled performance comparison.

Artifact ABI remains 8, shader argument layouts and inferred behavior
are unchanged. General CBVs, multiple inline parameters, descriptor
preparation, counters/promises and owned D3D12 execution remain open.
`CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)/W2(b)
are not closed. No adapter-matrix or external Vulkan CTS result is claimed.

## W2(a)/W2(b) native heap root flags (VM, 2026-11-21)

Explicit-root preflight now validates live original native heap handles:
resources require `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`, and samplers require
`SAMPLER_HEAP_DIRECTLY_INDEXED`. The existing entry/direct-helper traversal
ignores unrelated functions and dead handles. Checks run before bound
normalization, so emulation of traditional bindings does not acquire a
native-heap flag requirement. Missing flags yield function-specific errors.

Two new unit cases cover 48 resource/type/flag/version combinations and
reachable helpers, dead handles and unrelated functions. The real DXC
SM 6.6 fixture indexes two resource descriptors nonuniformly with three
threads. Widths 4/8, scalar reference and native AOT retain three dispatches
and verify complete outputs and untouched guards.

The measured SDK DXC accepts missing and sampler-only flags for this
resource-heap shader without `/Vd`. FeMe independently rejects both during
normal/reference/AOT explicit-root compilation. Inferred normal/reference/
AOT execution remains compatible; no SDK rejection is claimed.

Focused LIT passes **851** in **6.53 seconds**, with zero failures. The
rebuilt full suite with native SDK DXC/FXC passes **4,069**, with **15
Skipped, 10 Unsupported and zero failures**, from **4,094** discovered
tests in **124.85 seconds**. The three added passes are two unit cases and
one source fixture. Assertions, disabled PCH and the memory-safe build
limit are retained.
Timings are not a controlled performance comparison.

Artifact ABI stays 8. This validates native flag admission, not dynamic
descriptor contents/preparation, otherwise unsupported resource operations,
new sampler execution, multiple inline parameters or general CBVs. Owned
D3D12 execution remains absent: `CreateDevice` is still `E_NOTIMPL`.
W0(c), W0(g), W1, W2(a) and W2(b) remain open. No new adapter-matrix or
external Vulkan CTS result is claimed.

## W2(a) unread inline-constant reflection (VM, 2026-11-21)

Explicit-root compilation now retains the selected parameter's register,
space and full DWORD span when the shader never reads the cbuffer or
optimization removes every read. Previously use-based lowering emitted
zero root size for a mixed-heap shader, or no resource metadata for a
resource-free shader, losing the root layout's contract.

The shared `ResourceInfo::fromModule` reader now merges validated selection
metadata with resource usage, or creates root-only reflection when usage
metadata is absent. Heap flags, indices and bound ranges remain intact.
No unused function parameters are added, shader argument layouts remain
unchanged, and the default inferred behavior is retained. This is reflection
of the declared parameter, not a new requirement to touch unused root bytes.

Three new unit cases cover:

- Full 32-byte b3/space7 reflection with or without use-based metadata,
  preserving heap flags and static indices.
- Normal/reference compilation of resource-free and mixed-heap stages,
  including stage artifact reflection.
- The actual serialized reflection global loaded from a native object
  containing traditional and dynamic resources, not merely an IR proxy.

The real DXC fixture declares an unread eight-DWORD parameter and checks
the compiled shader has no cbuffer-load operation. Three-thread execution
at widths 4/8, scalar-reference and native AOT retains three dispatches
and verifies complete constant output plus untouched guard values.
Resource-free normal/reference/AOT shaders also execute successfully.
Unused root bytes are omitted; inferred-mode output remains unchanged.

All automated tests run through LIT. Focused coverage passes **848**, with
zero failures, in **6.28 seconds**. The rebuilt full suite with native SDK
DXC/FXC passes **4,066**, with **15 Skipped, 10 Unsupported and zero
failures**, from **4,091** discovered tests in **74.88 seconds**. Four
new passes correspond to three unit cases and one source fixture.
Assertions, disabled PCH and the memory-safe build limit are retained.
Timings are not a controlled performance comparison.

Artifact ABI remains 8. Multiple inline parameters, general CBVs, descriptor
preparation, counter/static-promise compatibility and owned D3D12 execution
remain open. No Windows adapter-matrix or external Vulkan CTS result is
claimed. `CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a)
are not closed.

## W2(a) root descriptor resource kinds (VM, 2026-11-21)

Opt-in explicit-root preflight now checks the containing parameter kind,
not only class, space, visibility and range coverage. Root SRV/UAV
descriptors accept canonical raw/structured buffer handles; typed buffers,
textures, multisample textures and feedback textures require descriptor
tables. The check occurs before normalization or root-selection metadata
attachment in stage/JIT/reference/AOT compilation. The inferred default
remains unchanged.

Two new unit cases cover a ten-type canonical matrix with both Root
Signature 1.0/1.1 and SRV/UAV descriptors, plus stage-disjoint root/table
parameters and direct helper reachability. Valid raw/structured declarations
are admitted; typed/texture declarations are rejected under roots but retain
their existing table behavior. An unrelated function does not affect
validation, and a helper's root-kind error names that helper.

The native DXC fixture uses b3/t3/u3 in space 7. Raw and scalar-structured
SRVs with a raw UAV execute under root descriptors, and a typed R32_UINT
SRV executes under a descriptor table. Normal, scalar-reference and native
AOT paths check three retained dispatches, complete accumulating output,
unchanged input and untouched guards; widths 4/8 exercise partial waves.
Native SDK compilation independently rejects a typed SRV root descriptor.
Compiling that same source with `/Vd` tests FeMe's rejection in normal,
reference and AOT compilation. Inferred mode still executes it without
enforcing the root signature.

All automated tests run through LIT. Focused coverage passes **844**, with
zero failures, in **8.44 seconds**. The rebuilt complete suite with native
SDK DXC/FXC passes **4,062**, with **15 Skipped, 10 Unsupported and zero
failures**, from **4,087** discovered tests in **157.32 seconds**. Three
new passes correspond to two unit cases and one source fixture. Assertions,
disabled PCH and the memory-safe job limit are retained. These timings are
not a controlled performance comparison.

This is a bounded resource-kind compatibility check, not counter
compatibility, descriptor contents/static promises, D3D12 table preparation,
general CBVs, multiple inline parameters or owned device execution.
Artifact ABI remains 8 and shader argument layouts are unchanged.
No Windows adapter-matrix or external Vulkan CTS result is claimed.
`CreateDevice` remains `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a) remain open.

## W2(a) buffer register namespace isolation (VM, 2026-11-21)

Bound raw/typed buffers now preserve SRV/UAV register namespaces from the
canonical writable flag through CPU normalization, reflection and heap
preparation. Previously `(space, register)` alone merged read-only and
writable raw declarations, or rejected typed/raw declarations from different
classes as conflicting. Distinct namespace keys now allocate separate
bounded array ranges, while conflicts within one namespace remain rejected.
Both zero and UINT32_MAX unbounded counts and a combined prefix exceeding
UINT32_MAX remain unnormalized for admission to reject.

`BoundResourceBinding::Namespace` and YAML `register-class: srv|uav` select
the intended declaration. Existing unqualified bindings remain compatible
when reflection has only one namespace at that identity. Ambiguous
unqualified, invalid namespace, duplicate qualified and unmatched qualified
inputs fail before JIT preparation or execution. Qualified readback labels
include the class; existing unqualified labels are unchanged. The shared
low-level preparation API treats invalid bindings as contract errors;
callers needing recoverable errors can use `validateBoundResourceBindings`.

DXIL publishes six-field `!feme.cpu.bound_resources.v2` ranges; the reflection
reader still accepts legacy/SPIR-V five-field metadata with its shared
namespace. Artifact ABI 8 serializes the namespace and rejects older objects
and invalid namespace/class combinations. Version-7 objects must be
recompiled; shader argument ABI layouts are unchanged.

Six new unit cases cover distinct namespace ranges, overflowing prefix
rejection, reversed host-binding order, short/null descriptors, ambiguous
and invalid host inputs, legacy/v2 metadata coexistence, namespace
serialization and old artifact-version rejection. The native DXC fixture
uses b3/t3/u3 in space 7 with two-element SRV/UAV arrays and three threads.
Widths 4/8, scalar-reference, inferred mode and AOT verify three retained
dispatches, accumulating UAV outputs, unchanged SRV inputs and untouched
guards on every buffer. Negative YAML tests check ambiguous bindings in
normal/reference paths and invalid register-class parsing.

All automated tests run through LIT. Focused coverage passes **841**, with
zero failures, in **5.28 seconds**. The rebuilt complete suite with native
SDK DXC/FXC passes **4,059**, with **15 Skipped, 10 Unsupported and zero
failures**, from **4,084** discovered tests in **76.80 seconds**. Seven
new passes correspond to six unit cases and one source fixture. Assertions,
disabled PCH and the memory-safe build job limit are retained. Timings are
not a controlled performance comparison.

This advances W2(a)'s overlapping-register compiler/executor subset, not
D3D12 descriptor-table materialization, general CBVs, multiple inline
parameters, descriptor promises or owned device execution. No adapter-matrix
or external Vulkan CTS result is claimed. `CreateDevice` remains
`E_NOTIMPL`; W0(c), W0(g), W1 and W2(a) remain open.

## W2(a) declared-binding preflight (VM, 2026-11-21)

Opt-in `--root-signature-constants` now checks live bound-resource
declarations before normalization or selection metadata attachment. Each
declaration must match the checked root plan's SRV/UAV/CBV/sampler class,
register space and stage visibility. One root binding must contain its
entire register range; neither adjacent ranges nor individual static
samplers collectively satisfy an array. Finite endpoints use wide
arithmetic; unbounded declarations extend to the end of the register domain.

The selected entry and reachable direct helper definitions are checked;
recursion terminates, unrelated functions and dead handles are ignored.
Dynamic/malformed declarations and indirect calls fail explicitly, without
attaching selection metadata. Dynamic-heap access is outside this static
check. The inferred default and artifact ABI remain unchanged.

Seven new unit cases cover resource classes, space/visibility, holes,
adjacent and unbounded ranges, individual samplers, canonical handle types,
helper reachability, malformed/dynamic declarations and indirect calls.
The real DXC fixture checks a two-element UAV array with three threads at
widths 4/8, scalar-reference and native AOT, retaining three dispatches and
verifying both complete output buffers and untouched guard values.
Wrong-class, wrong-space, wrong-visibility, gapped and adjacent layouts are
compiled with `/Vd` and rejected by FeMe. Native SDK validation independently
rejects the adjacent-range layout:

```text
Shader UAV descriptor range (RegisterSpace=7, NumDescriptors=2, BaseShaderRegister=3) is not fully bound in root signature
```

All automated tests run through LIT. Focused root/CPU/DXIL coverage passes
**827**, with zero failures, in **8.04 seconds**. After rebuilding all
prerequisites with assertions and disabled PCH, the full suite with native
SDK DXC/FXC passes **4,052**, with **15 Skipped, 10 Unsupported and zero
failures**, from **4,077** discovered tests in **136.86 seconds**. Eight
new passes correspond to the seven unit cases and one source fixture.
These are measured timings, not a controlled performance comparison.
No new Windows adapter-matrix or external Vulkan CTS result is claimed.

This is declared binding preflight, not table materialization, descriptor
contents, class-aware heap remapping, full resource-kind/counter/promise
compatibility or general CBV execution. Multiple inline parameters and
owned D3D12 device execution remain open; `CreateDevice` still returns
`E_NOTIMPL`. W0(c), W0(g), W1 and W2(a) are not closed.

## W2(a) explicit root-constant selection (VM, 2026-11-21)

`feme` and `feme-run` now expose opt-in `--root-signature-constants`,
backed by matching stage/JIT compilation options. It uses the checked
Root Signature 1.0/1.1 plan to select exactly one visible inline-constant
parameter, rather than treating a cbuffer's uses as its binding contract.
Missing/malformed signatures, multiple visible constant parameters,
unsupported stages, stage-denial flags and local signatures fail explicitly.
Compute accepts only all-stage parameters; conventional graphics stages
also accept their own visibility.

The selected register/space and full DWORD span control root reflection.
Each scalar is clipped against both its shader declaration and that
parameter, even if extra bytes are supplied. Preceding descriptor parameters
do not shift the inline byte block. Cbuffer arrays and other CBV bindings
remain unsupported, and descriptor-only layouts cannot silently become
inline constants. The default inferred mode is retained and tested.
Normal, scalar-reference, mixed heap/root and native AOT compilation share
selection metadata and guarded lowering; no artifact ABI revision is needed.

The first real DXC run exposed a frontend gap: RTS0 lived in the original
container but was lost before CPU selection. The shared DXIL/DXBC frontend
now copies those bytes onto canonical shader entries after metadata raising,
using the same container extraction as inspection. Per-entry signatures
take precedence; missing RTS0 is distinct from malformed/duplicate parts.

Nine new unit cases and three source fixtures cover:

- Exact parameter-required spans, including shader declarations smaller or
  larger than the inline parameter; malformed selection metadata is rejected.
- Visibility, denial flags, local/multiple parameters, wrong registers,
  array declarations, owned container bytes and per-entry precedence.
- A 16-byte IR cbuffer mapped to an 8-byte root parameter, with exact
  three-thread readbacks at widths 4/8, reference and AOT. Extra supplied
  values remain invisible; short AOT input is guarded. Inferred mode retains
  its original 16-byte behavior on the same shader.
- Real DXC 1.0/1.1 layouts with a UAV table before the constant parameter,
  overlapping b3/u3 register numbers in space 7, and native 16-/64-bit packing.
  Normal/reference/AOT output is checked across three retained dispatches.
- Original FXC SM5.1 DXBC with root constants, checked through normal
  widths 4/8, reference and AOT using a weighted four-DWORD checksum.
  Root-descriptor and table-backed CBV layouts fail in explicit mode;
  inferred-mode compatibility remains passing.
- Rejection of the compile option in object-dispatch/inspection modes and
  for non-CPU `feme` targets.

All automated tests run through LIT. Focused CPU/DXIL/frontend/driver/target
and source coverage passes **839**, with zero failures, in **2.57 seconds**.
After rebuilding all prerequisites and the native ARM64 ICD with assertions
and PCH disabled, the full suite with native SDK DXC/FXC passes **4,044**,
with **15 Skipped, 10 Unsupported and zero failures**, from **4,069**
discovered tests in **67.26 seconds**. This is a measured run time, not a
controlled performance comparison. No new Windows adapter-matrix or external
Vulkan CTS result is claimed; advertisements are unchanged.

This is a single-visible-parameter inline-constant subset of W2(a), not
general root argument materialization. Multiple inline parameters, general
CBVs, descriptor tables/preparation and full shader/root compatibility
remain open. Owned device execution remains absent and `CreateDevice`
still returns `E_NOTIMPL`; W0(c), W0(g), W1 and W2(a) are not closed.

## W2(a) wide constant rows and bounded reads (VM, 2026-11-21)

The shared CPU root-constant lowering now accepts all six canonical DXIL
scalar shapes: `i16`/`half`, `i32`/`float`, and `i64`/`double`, in the
128-bit `.8`/`.4`/`.2` rows respectively. It reuses the DXIL raiser's row
matcher, including rejection of empty, opaque, mixed and wrong-width
aggregates. The declared element-size times array-length span must fit
the ABI's `uint32_t` byte size; tests check the exact limit and standard
unsupported-operation errors above it.

Array and row offsets are widened before multiplication. Each component
requires a valid array index, a complete scalar within that array element,
and sufficient supplied bytes. Invalid large indices cannot wrap into a
valid address, and a row cannot borrow bytes from a following element.
This intentionally corrects the old whole-row behavior: valid components
of partial rows survive, while incomplete scalars read zero. Alignment is
bounded by the root block's four-byte guarantee and reduced for odd strides.

Four source fixtures and three unit cases exercise:

- All six scalar types in normal widths 4/8, scalar-reference and AOT
  execution, with three complete dispatch/readback snapshots per mode.
- Six-lane varying indices, partial waves, 12-byte array elements, invalid
  indices/rows that wrapped in the old 32-bit arithmetic, and guard words.
- Three-byte elements with `i16` loads requiring alignment 1; extra supplied
  bytes cannot complete a scalar outside its declared element.
- Real native ARM64 SDK DXC SM6.2 HLSL with `/enable-16bit-types`: `double`
  at offset 0, `uint64_t` at 8, `half` at 16 and `uint16_t` at 18. DXC reports
  a 20-byte cbuffer; the three-thread shader validates exact readback at both
  wave widths and in reference mode.
- AOT YAML root input, now packed through the same helper as normal/reference
  execution and retained across repeats. Short and empty AOT blocks bypass
  reflected span validation and verify the compiled load guards directly.

All automated execution is through LIT. Focused root/CPU/DXIL and existing
AOT coverage passes **700 cases, zero failures**, in **5.68 seconds**.
After rebuilding all FeMe prerequisites and the native ARM64 ICD with
assertions and PCH disabled, the complete suite with SDK FXC on PATH passes
**4,032**, with **15 Skipped, 10 Unsupported and zero failures**, from
**4,057** discovered tests in **184.88 seconds**. No artifact ABI or Vulkan
advertisements change. Windows adapter matrices were not rerun for this
portable compiler milestone; no external Vulkan CTS result is claimed.

This advances W2(a)'s non-32-bit and bounded-index prerequisite only.
It still promotes one use-inferred cbuffer binding, not an explicit root
layout or multiple descriptor-backed CBVs. Root descriptors, descriptor
tables and promise enforcement remain unwired to CPU dispatch. W0(c),
W0(g), W1 and W2(a) remain open; owned `CreateDevice` is still `E_NOTIMPL`.

## W2(a) root-signature parsing and immutable binding plans (VM, 2026-11-21)

[RootBindingPlan](../include/feme/Transforms/DXIL/RootBindingPlan.h), in
the existing portable `FeMeTransformsDXIL` library, now owns a read-only
Root Signature 1.0/1.1 layout. It reuses LLVM's DirectX container views and
binary-format types, not a Windows COM deserializer or a second runtime.
Raw RTS0 payloads, root-only containers and shader DXBC/DXIL containers
share the same parser. Missing/duplicate RTS0 parts, unsupported plan
versions and malformed input are explicit errors.

Plans retain root constants, CBV/SRV/UAV root descriptors, descriptor
tables, static sampler state, register class/space/range, shader visibility,
root flags and serialized descriptor/range flags. APPEND resolves relative
to the preceding range, including explicit gaps and offsets moving back
into unused table slots. Unbounded ranges are represented without
allocating an unbounded heap; APPEND after one is rejected, while a
nonoverlapping explicit following range is accepted. Tests cover:

- The exact 64-DWORD root budget and overflow, empty/invalid ranges,
  conflicting data flags and mixed resource/sampler tables.
- Register and table-slot overlap, distinct register classes at the same
  number, and disjoint stage visibility versus all-stage overlap.
- Static sampler collisions and preservation of filter/address/LOD state.
- Every truncated prefix of a complete layout, oversized counts/offsets,
  noncontiguous/backward range payloads and samplers before root payloads.
- Owned storage after the input bytes are overwritten, register lookup,
  and canonical `!feme.dxil.rootsignature` metadata: absence is distinct
  from malformed metadata or an invalid serialized layout.

The shared LLVM parser needed two directly coupled fixes: complete,
overflow-safe array/parameter bounds checks, and reading descriptor
ranges from their serialized absolute offset rather than assuming they
immediately follow the table header. Its old sampler fixtures were
truncated or declared an undersized 1.2 part; these were corrected instead
of weakening the checks. LLVM's existing 1.2 static-sampler parsing is
preserved, but FeMe binding plans explicitly accept only 1.0/1.1.

`feme-run --inspect-root-signature INPUT` prints the plan and returns
without loading a JIT or dispatching. Combining it with any dispatch
option is rejected. Native ARM64 SDK `10.0.26100.0` DXC and FXC compile
the LLVM-owned HLSL fixture. Real DXC shader containers cover 1.0 and 1.1,
and an extracted root-only container is also checked. FXC covers an
SM5.1 shader with its default 1.1 root signature and a separately compiled
`rootsig_1_0` container. Each reports six parameters, one static sampler
and exactly 12 DWORDs; the oracle checks all parameter/range rows,
spaces, APPEND offsets and serialized flags.

All automated execution is through LIT:

- Focused FeMe DXIL units, compiler fixtures and LLVM Object tests:
  **173 Passed, 2 Skipped, zero failures**.
- Rebuilt complete FeMe suite with SDK FXC on PATH:
  **4,025 Passed, 15 Skipped, 10 Unsupported, zero failures**, from
  4,050 discovered tests in **162.44 seconds**. This includes the twelve
  new plan unit cases and three new source fixtures.
- Rebuilt LLVM Object cases plus the pinned public-registry capability
  check: **154 Passed, 2 Skipped, zero failures**. Both Vulkan inventories
  reproduce unchanged against registry `f84d432d5b89`.

This does **not** replace use-inferred cbuffer promotion, prepare
descriptors, validate shader/root-layout compatibility, enforce 1.1
promises, implement DXR local arguments or establish owned D3D12
execution. The plans expose serialized flags for future frontend policy,
not a claim that every SDK semantic rule is enforced. Artifact ABI,
Vulkan advertisements and default CPU dispatch behavior are unchanged.
W2(a), W1(a)/W1(b) and owned `CreateDevice` (`E_NOTIMPL`) remain open.
The standalone Windows adapter matrices were not rerun for this
parsing-only milestone; their preceding results are historical evidence.

## Environment and limits

| Component | Measured configuration |
|---|---|
| Host | Windows 11 Enterprise 26H2, OS build 26300.9711, x64 |
| Compiler | VS 2022 Enterprise 17.14.44; MSVC 19.44.35229.0 |
| SDK/WDK headers and libraries | `10.0.28000.0`, including `d3d12umddi.h` |
| Manifest tool | SDK `10.0.26100.0` `mt.exe`; see the build issue below |
| Compiler cache / build | sccache 0.3.1, Ninja, Debug, assertions enabled, PCH disabled |
| Inbox `d3d12.dll` / `D3D12Core.dll` | `10.0.26100.9549` |
| Inbox `d3d10warp.dll` | `10.0.26100.9711` |
| Existing NuGet WARP | Package 1.0.19; file `1.0.19.0.20260422.1` |
| Existing Agility SDK | Package 1.619.5; core file `1.619.5.0.20260730.3`; exported SDK version 619 |
| Reference adapter | Microsoft Basic Render Driver, vendor `0x1414`, device `0x008c`, software flag; LUID `00000000:0001283b` in this boot |
| FeMe D3D12 DDI negotiation | Original generic probe: not reached. Alternative B below reaches owned adapter callbacks, but advertises no supported DDI version and supplies no device tables |
| FeMe Vulkan ICD | Not installed on this host; `vulkaninfo --summary` reports NVIDIA and Dozen adapters, not FeMe |

The probe prints the loaded D3D12 runtime/core/WARP module paths. Agility
selection was verified from the application-local core path, not merely from
the build options. LUIDs are boot-local evidence, not stable identity constants.
The reference test asserts Microsoft's vendor/device/software identity and
checks the opened device's LUID against the selected adapter.

No driver registration, signing changes, registry changes, system-DLL
replacement, or reboot occurred. No Vulkan implementation or capabilities
changed; Vulkan CTS and `check-feme` were not run. Their previous results are
not evidence for this Windows adapter probe.

## Measurements

The positive test opens a minimum-FL-11_0 D3D12 device, creates a compute queue
and fence, registers a completion event, signals value 1, checks completion
within 10 seconds, verifies the completed value, and releases the objects.
This is a focused public-API reference test, not shader execution or FL-12_2
qualification.

| Runtime / entry path | Result |
|---|---|
| Inbox core, `EnumWarpAdapter`, inbox WARP | Device, queue and fence test succeeds |
| Inbox core, `CreateSoftwareAdapter`, inbox WARP | Same test succeeds |
| Inbox core, `CreateSoftwareAdapter`, NuGet WARP 1.0.19 | Same test succeeds; requested WARP module is loaded |
| Agility 619 core, `EnumWarpAdapter`, inbox WARP | Same test succeeds; application-local Agility core is loaded |
| Agility 619 core, `CreateSoftwareAdapter`, inbox WARP | Same test succeeds |
| Agility 619 core, `CreateSoftwareAdapter`, NuGet WARP 1.0.19 | Same test succeeds |
| Inbox and Agility cores, `CreateSoftwareAdapter`, rejection stub | Adapter creation and `IDXGIAdapter1` query succeed; empty description, zero IDs/flags/LUID; `D3D12CreateDevice` returns `0x887a0004` (`DXGI_ERROR_UNSUPPORTED`) |
| Stub entry-point counters after rejection and adapter release | `OpenAdapter10=0`, `OpenAdapter10_2=0`, `OpenAdapter12=0`, on both cores |
| Inbox core, executable-local NuGet DLL named `d3d10warp.dll`, `EnumWarpAdapter` | Reference identity and device/queue/fence test succeed; local WARP path is reported |
| Inbox core, executable-local stub renamed `d3d10warp.dll`, `EnumWarpAdapter` | Microsoft reference identity is still enumerated, but device creation returns `DXGI_ERROR_UNSUPPORTED`; debugger observes the stub load, and it is no longer loaded when device creation returns |
| Nonexistent software DLL | Explicit load error `0x8007007e`, nonzero exit |

The probe has four cases: `reference-warp`, `software-reference-warp`,
`rejection-stub`, and `missing-module`. All four passed against each runtime.
The negative stub case requires successful adapter creation/interface query
followed by specifically `DXGI_ERROR_UNSUPPORTED`; an arbitrary earlier failure
is not accepted as a successful experiment.

**Test-runner correction (2026-11-17):** FeMe uses LIT, not CTest. The
standalone Windows probes now generate LIT shell tests and expose
`check-feme-windows-probes`; configure/build commands below use that target.
Historical CTest names/counts and historical command transcripts are retained
as evidence of what was actually run, not instructions to keep using CTest.
Select a Python interpreter with `psutil` installed (LIT requires it for the
30-second process-tree timeout), using `-DPython3_EXECUTABLE=<python-path>`
when configuring if necessary. `FEME_PROBE_LIT` defaults to this checkout's
`llvm/utils/lit/lit.py` and can select another existing LIT runner.

The stub deliberately returns unsupported from its exported DDI open functions.
Its counters distinguish rejection before those functions from rejection inside
them. It does not implement a complete software driver, adapter identity
bootstrap, or callback tables. Its failure therefore cannot prove that a valid
user-mode software adapter is impossible.

## What this resolves

1. **A new kernel driver is not established as mandatory.** Microsoft's public
   [CreateSoftwareAdapter contract](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgifactory-createsoftwareadapter)
   permits emulating required kernel graphics components. Both tested D3D12
   runtimes actually open Microsoft's WARP through this API. That proves the
   reference path works, not a third-party hosting contract.
2. **The application-local WARP filename is honored in the tested configuration.**
   The working NuGet control and failing renamed stub rule out a blanket
   assertion that Windows always ignores executable-local WARP binaries.
   Filename substitution alone does not supply a compatible driver.
3. **The current generic stub fails before FeMe DDI negotiation.** Adapter
   creation success is not device creation success. A valid adapter/bootstrap
   contract is the immediate missing implementation, not the shader compiler.

The reference WARP export tables include a non-name export at ordinal 199;
the local reference definition labels it `WarpPrivateApi`. This is evidence of
a private compatibility surface, not proof that this export caused the observed
failure. Debugger lookup experiments did not establish that causal link.
No implementation, signature, or private call was copied or added to the
probe. The design's prohibition on depending on private WARP ordinals remains.

## Remaining work under the selected WARP-compatible contract

The user selected a WARP-compatible application-local UMD drop-in on
2026-11-17: keep Microsoft's WARP adapter identity and use the existing,
unmodified WARP kernel-mode driver. This closes the product-choice gate, not
the technical feasibility gate. The VM-first implementation must still
prove that a real FeMe device/resource lifecycle works through that existing
kernel-mode support. No system WARP binaries are replaced, no kernel driver is
installed or modified, and no application-local COM runtime is selected.

1. ~~Build this probe and run all four CTest cases inside the Windows
   container. Record OS/kit/runtime/core/WARP versions and loaded paths,
   identity/LUID, HRESULTs and DDI counters. Verify reference WARP first; if
   it fails, record and isolate the actual environment/runtime blocker rather
   than using the host results as a substitute or assuming a kernel driver is
   required.~~ Completed 2026-11-06; see
   [Container measurements](#container-measurements) below. All four cases
   passed, with an extended NuGet-WARP/Agility-core matrix also passing.
2. ~~Identify the public, modern third-party software-adapter bootstrap contract
   needed to provide valid identity/thunk services and reach `OpenAdapter12`.
   No kernel installation is needed to build or run the loading experiments.~~
   Completed 2026-11-06 with a negative result; see
   [Decision: no public third-party route to `OpenAdapter12` was found](#decision-no-public-third-party-route-to-openadapter12-was-found).
   No such contract was found; the later W0(b) choice selected the separately
   measured WARP-specific application-local route, not a general provider.
3. Extend an LLVM-owned prototype through open/callback negotiation/close under
   Microsoft's WARP identity, preserving the WARP device IDs and using the
   unmodified WARP kernel-mode driver. Measure the chosen DDI version and
   teardown, including failure cleanup, rather than inferring support from the
   installed headers.
   The [direct-call experiment](#direct-openadapter12-invocation-bypassing-dxgi)
   proves the entry point's mechanics; alternative B below now proves
   stock-runtime routing and adapter queries/close without a new kernel driver.
   Supported-version negotiation, real device creation, and FeMe-module
   provenance remain separate unfinished requirements; a distinct adapter
   identity is not part of the selected contract.
4. The selected scope does not authorize undocumented private WARP ABI, ordinal
   199, system-WARP replacement, or a new kernel component. If one proves
   necessary, stop and return to the user rather than silently expanding scope.
   The route must also demonstrate FeMe-module provenance independently from
   the intentionally shared WARP adapter identity.

W0(a) and W0(d) remain incomplete: there is no FeMe D3D12 device, no verified
resource lifecycle through WARP's existing kernel-mode driver, and no runner
that asserts both WARP identity and FeMe-module provenance. W0(b)'s selected
product boundary is closed. The user-mode stock-runtime path was historically
verified in the container through owned adapter queries/close in alternative
B, but that is not a real-device result. No public
general-provider bootstrap was found; the
WARP-specific route is separately proven and remains subject to its
application-local compatibility limits. Installed-driver, signing/reboot,
display and HLK work are outside the selected deployment contract. Missing
evidence is not Pass.

## Container measurements

Historical results collected 2026-11-06 in the process-isolated Windows
container; these are retained as evidence, not as the current development
environment. Current implementation and validation proceed in the Windows VM.
The measurements used the
same LLVM-owned standalone probe as the host measurements above (no changes
to `AdapterProbe.cpp`/`RejectionStub.cpp` were needed to build or run here).

| Component | Measured configuration |
|---|---|
| Container OS | Windows Server 2025 Datacenter 24H2, OS build 26100.33650, x64 |
| Compiler | MSVC 19.51.36260.0 (`C:\BuildTools` VS 2026 Build Tools) |
| SDK/WDK kit selection | `10.0.28000.0` (`WINDOWS_KIT_VERSION`); no `CMAKE_MT` workaround needed -- the container's `mt.exe` launches cleanly, unlike the host's SDK 28000 `mt.exe` failure |
| Compiler cache / build | sccache 0.18.0, Ninja, Debug, assertions enabled (container default), PCH disabled |
| Inbox `d3d12.dll` / `D3D12Core.dll` / `d3d10warp.dll` | all `10.0.26100.33648` |
| Container NuGet WARP (via `DirectXShaderCompiler/build-rel`) | package `1.0.21`; file `1.0.21.0.20260922.2` |
| Container NuGet WARP (via `llvm-project/build/bin`, from the OffloadTest D3D12 test-infrastructure restore) | package `1.0.19`; file `1.0.19.0.20260422.1` |
| Container Agility SDK core (via `llvm-project/build/tools/OffloadTest/agility-sdk`) | file `1.619.5.0.20260730.3`; exported SDK version 619, matching the host's package |
| Reference adapter | Microsoft Basic Render Driver, vendor `0x1414`, device `0x008c`, software flag; LUID `00000000:0001283b` in this container boot |
| FeMe D3D12 DDI negotiation | Original generic probe: not reached. Alternative B below reaches owned adapter callbacks in this container; no supported DDI version/device tables |

Configured and built with the exact commands from the "Container starting
point" section below; all four CTest cases passed, with identical pass/fail
shape to the host measurements:

| Runtime / entry path | Container result |
|---|---|
| Inbox core, `EnumWarpAdapter`, inbox WARP | Device, queue and fence test succeeds; `d3d12.dll`/`D3D12Core.dll`/`d3d10warp.dll` all load from `System32` |
| Inbox core, `CreateSoftwareAdapter`, inbox WARP | Same test succeeds |
| Inbox core, `CreateSoftwareAdapter`, container NuGet WARP 1.0.19 (`llvm-project\build\bin\d3d10warp.dll`) | Same test succeeds; requested WARP module is loaded from the supplied path |
| Inbox core, `CreateSoftwareAdapter`, container NuGet WARP 1.0.21 (`DirectXShaderCompiler\build-rel\...\bin\x64\d3d10warp.dll`) | Same test succeeds |
| Agility 619 core (rebuilt against `llvm-project\build\tools\OffloadTest\agility-sdk\...\D3D12Core.dll`), `EnumWarpAdapter`, inbox WARP | Same test succeeds; application-local Agility core is loaded from `AgilitySDK\D3D12Core.dll` |
| Agility 619 core, `CreateSoftwareAdapter`, inbox WARP | Same test succeeds |
| Agility 619 core, `CreateSoftwareAdapter`, container NuGet WARP 1.0.19 | Same test succeeds |
| Agility 619 core, `CreateSoftwareAdapter`, rejection stub | Adapter creation and `IDXGIAdapter1` query succeed; empty description, zero IDs/flags/LUID; `D3D12CreateDevice` returns `0x887a0004` (`DXGI_ERROR_UNSUPPORTED`); stub counters `OpenAdapter10=0 OpenAdapter10_2=0 OpenAdapter12=0` |
| Inbox core, `CreateSoftwareAdapter`, rejection stub (CTest `rejection-stub`) | Identical to the Agility-core row above |
| Inbox core, missing software module (CTest `missing-module`) | `LoadLibraryExW` fails with `0x8007007e`, nonzero exit, as expected |

This closes the measurement half of `W0(f)` with no discrepancy from the host
results: the container's own inbox D3D12/WARP stack, and every container-local
NuGet WARP/Agility SDK package already present from unrelated FeMe/DXC/
OffloadTest build restores, all pass the same reference, software-adapter,
and rejection-stub experiments as the host did. No driver registration,
signing changes, registry changes, system-DLL replacement, or reboot
occurred in the container either. In these generic `CreateSoftwareAdapter`
runs the rejection stub's `OpenAdapter12` counter stays at zero. This
does not generalize to every loader path: alternative B below routes even
the original rejection stub through `EnumWarpAdapter` to its owned DDI.

## Direct `OpenAdapter12` invocation (bypassing DXGI)

Collected 2026-11-06 in the container, using a second LLVM-owned standalone
project, [windows-adapter-bootstrap](../utils/windows-adapter-bootstrap/),
kept separate from `windows-adapter-probe` above. It answers a question the
rejection-stub result above could not: is `OpenAdapter12` and the DDI table
it fills in mechanically callable at all, independent of whether DXGI ever
routes to it?

`BootstrapStub.cpp` implements a real (if minimal) `OpenAdapter12` that fills
in a public `D3D12DDI_ADAPTERFUNCS` table with instrumented functions, each
returning a deliberate, distinguishable result (`E_NOTIMPL` past the open/
negotiate boundary; no real device, resource, or command contract).
`DirectHarness.cpp` does not use DXGI or `D3D12CreateDevice` at all: it loads
the stub directly with `LoadLibraryExW`, resolves `OpenAdapter12` with
`GetProcAddress`, and calls it by hand with a zeroed `D3DDDI_ADAPTERCALLBACKS`
(safe only because this stub's DDI functions never invoke it) and a minimal
`D3D12DDIARG_OPENADAPTER`.

| Call (direct, not OS-routed) | Result |
|---|---|
| `OpenAdapter12` | `S_OK`; `D3D12DDI_ADAPTERFUNCS` fully filled; `hAdapter` set |
| `pfnGetSupportedVersions` | `S_OK`; 0 supported interface versions |
| `pfnGetCaps` | `E_NOTIMPL` (deliberate) |
| `pfnCalcPrivateDeviceSize` | `64` (deliberate sentinel) |
| `pfnGetOptionalDDITables` | `S_OK`; 0 optional tables |
| `pfnCreateDevice` | `E_NOTIMPL` (deliberate) |
| `pfnCloseAdapter` | `S_OK` |
| Call counters after the sequence | each of `OpenAdapter12`/`CalcPrivateDeviceSize`/`GetSupportedVersions`/`GetCaps`/`GetOptionalDDITables`/`CreateDevice`/`CloseAdapter` is exactly 1; `FillDDITable`/`DestroyDevice` are 0 (never exercised by this sequence) |

CTest case `direct-openadapter12` passed. **This is a direct DDI call, not an
OS-routed adapter; it is not evidence that DXGI/D3D12CreateDevice can reach
this module.** It does establish that the public `OpenAdapter12`/
`D3D12DDI_ADAPTERFUNCS` contract, as declared in the WDK's `d3d12umddi.h`, is
self-consistently implementable and callable in user mode with no kernel
involvement in this direct-call fixture. At that point OS-side routing was
unproved; alternative B below subsequently proves routing to the same fixture.

### Decision: no public third-party route to `OpenAdapter12` was found

Combining this session's direct-call result with the prior rejection-stub
result and public documentation research:

1. The rejection stub's `OpenAdapter10`/`OpenAdapter10_2`/`OpenAdapter12`
   counters all stay at zero through a full `CreateSoftwareAdapter` ->
   `D3D12CreateDevice` -> `DXGI_ERROR_UNSUPPORTED` sequence (host and
   container, this and the prior session). `D3D12CreateDevice` rejects the
   software-adapter object before touching any UMD entry point.
2. Microsoft's public
   [`IDXGIFactory::CreateSoftwareAdapter`](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgifactory-createsoftwareadapter)
   documentation only references "the Windows Vista Driver Development Kit"
   (the D3D10-era UMD contract) and does not document an `OpenAdapter12`/
   D3D12 contract. No other public DXGI/D3D12/DXCore API documents a
   third-party route to `OpenAdapter12`; DXCore's adapter enumeration is
   explicitly documented as listing only adapters a kernel-mode (WDDM/MCDM)
   driver has already registered with Windows, not a way to register a
   purely user-mode adapter.
3. This session's direct-call experiment above shows the entry point and
   table-filling mechanics are not themselves the obstacle -- a correctly
   shaped `OpenAdapter12` is trivially callable by hand. The obstacle is
   specifically the absence of a documented general-provider bootstrap,
   not evidence that stock Windows can never load an owned `OpenAdapter12`.
4. The reference WARP export table's private ordinal-199 `WarpPrivateApi`
   (noted in the host measurements above) is an observed compatibility surface,
   not proof it is required for loading an owned DDI. Alternative B below
   reaches owned adapter callbacks without this export.

**No public, third-party, no-install bootstrap contract to `OpenAdapter12`
was found.** This answers `W0(g)`'s "identify a public third-party adapter
identity/thunk bootstrap" step with a negative result rather than a positive
one. This originally triggered `W0(b)`'s decision gate among (a) an installed
adapter, (b) WARP-specific compatibility, or (c) an application-local COM
runtime. The user selected B for the application-local product boundary on
2026-11-17. Its successful routing result below supports that choice but does
not prove a working device or a WARP-kernel resource contract.

### `W0(b)` decision: WARP-compatible application-local UMD

Collected 2026-11-07, from Microsoft's public driver-signing documentation
and the WARP architecture documented by Microsoft's own public articles. This
section records the user's selection on 2026-11-17 and the boundaries that
follow from it. The comparison below remains useful context; it is no longer
an open decision gate.

The selected product is an application-local FeMe user-mode driver intended
to act as a WARP drop-in under Microsoft's WARP adapter identity
(`VendorId=0x1414`, `DeviceId=0x008c`, software-adapter flag), relying on the
existing, unmodified WARP kernel-mode driver. FeMe does not install a new
miniport, modify that kernel driver, replace system WARP binaries, or provide
its own D3D12/DXGI COM runtime. The choice is based on WARP-specific
compatibility, not a public third-party provider-registration contract.

"Drop-in" is bounded to the application-local loading/selection path under
investigation; it does not claim that every application or Windows runtime
will transparently load FeMe for `D3D_DRIVER_TYPE_WARP` or
`EnumWarpAdapter`. The probe establishes owned UMD routing and callback
negotiation under that identity, but has no real device and has not invoked
the kernel-routed allocation/residency callbacks. A real device/resource
lifecycle using WARP's existing kernel-mode support is therefore a required
W0(g) acceptance gate. If that path requires an undocumented private ABI,
system DLL replacement, or a new kernel component, stop and return to the
user rather than silently changing the selected scope.

**(a) Installed-adapter (kernel-mode driver), signing cost.** Microsoft's
[Driver Signing offerings](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings)
page documents three signing tiers and a per-OS acceptance table:

- *Attestation signing* ("testing scenarios"): no HLK test required, only an
  EV code-signing certificate and a dashboard submission, but the same page's
  acceptance table states attestation-signed drivers are **not accepted on
  Windows Server >= 2016** (the row reads "No"; only Windows 10/11 Desktop and
  Windows IoT Enterprise accept it). The page's "Windows Server signed
  drivers" section makes this explicit: *"Windows Server 2016 and greater
  doesn't accept attested device and filter driver signing submissions...
  Windows Server 2016 and greater only loads dashboard signed drivers that
  successfully pass the HLK tests."* Since this container's measured OS is
  Windows Server 2025 Datacenter 24H2 (see the Environment and limits table
  above), attestation signing is **not available for this container's own OS
  family** regardless of host/VM choice, though it would remain available on
  a Windows 11 desktop host.
- *HLK-tested, dashboard-signed*: works on Windows Vista and later including
  all Windows Server editions, but requires passing Microsoft's full Hardware
  Lab Kit test suite (reliability, security, power efficiency, serviceability,
  performance, industry-standard compliance) and a Partner Center dashboard
  submission -- a substantial, open-ended engineering and process investment
  disproportionate to a research/compiler project, and the only signing tier
  Windows Server will load outside test-signing mode.
- *Preproduction signing*: a third tier for partners validating early driver
  builds with Secure Boot still enabled; requires explicitly provisioning
  target devices to trust the preproduction signature via Hardware Dev Center
  APIs (see
  [Manage preproduction signing submissions](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/manage-preprod-submissions)).
  This still requires a partner-level Hardware Dev Center relationship and
  per-device provisioning; it is not a zero-setup local option.
- *Test signing* (`bcdedit /set testsigning on`, per Microsoft's
  [Loading Test Signed Code](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)
  page): the lightest-weight option, loads self-signed/test-certificate
  drivers with no Partner Center submission, but secondary sources
  consistently report that enabling it on a Secure-Boot-enabled system fails
  (*"The value is protected by Secure Boot policy and cannot be modified or
  deleted"*) until Secure Boot is disabled in firmware, after which Windows
  shows a persistent "Test Mode" desktop watermark. This requires a dedicated
  development host or VM with firmware-level access to toggle Secure Boot and
  a reboot -- **not possible from inside this process-isolated container**,
  consistent with prior sessions' conclusion that kernel-driver work needs a
  separate host/VM. Realistically, alternative (a) for a research project
  like FeMe means a dedicated test-signed development VM, not an HLK-certified
  production driver; the HLK path's cost should only be paid if a signed,
  shippable driver is later a hard requirement.
- Unverified secondary-source claims (an EV certificate requiring a hardware
  token, a specific "April 2026" cross-signing trust removal date, and a
  "March 2027" SBOM/VEX documentation requirement for Windows Server driver
  submissions) could not be confirmed against the primary Microsoft pages
  fetched this session and are recorded here only as items needing
  verification before being relied upon, not as established fact.

**(b) WARP-specific compatibility, selected.** Application-local WARP
filename/identity selection is the provider boundary. The bounded
investigation uses the public `EnumWarpAdapter` API and public WDK DDI
signatures to enter owned adapter callbacks; it does not hook APIs or guess
ordinal-199 signatures. This is not a documented general third-party
registration contract, and the Microsoft adapter identity is intentionally
retained rather than presented as a distinct FeMe identity. Any later
private-API requirement adds compatibility and licensing-review costs;
ordinals can change without a compatibility guarantee. The selected scope
does not authorize such a dependency.

**(c) Application-local COM runtime, cost.** This means FeMe owning its own
D3D12/DXGI-shaped API surface entirely outside the real Microsoft runtime
(own `IUnknown`/COM activation, own adapter/factory/device interface
implementations binary-compatible with `d3d12.h`/`dxgi.h` signatures, so
existing D3D12 application code can link/call it unmodified), rather than
being reached through the real `d3d12.dll`/`dxgi.dll`/DXGI adapter
enumeration at all. Concretely this adds: (1) COM activation/lifetime
plumbing (`IUnknown::QueryInterface`/`AddRef`/`Release`, interface GUID
tables) for every public interface FeMe exposes; (2) a DXGI-equivalent
factory/adapter/swap-chain surface, since real DXGI enumeration would not
list this adapter at all; (3) debug-layer and DRED (Device Removed Extended
Data) equivalents, both already real D3D12 application-facing features that
existing test content may depend on; (4) a distribution/injection story,
since applications must be redirected to the FeMe-local runtime instead of
the system `d3d12.dll`/`dxgi.dll` (e.g. via an application-local DLL next to
the executable, as many non-redistributable game-engine or test-harness
DLLs already do) rather than any system-wide registration. Unlike (a) and (b),
this alternative needs no OS-level signing or private-API dependency and
remains fully buildable/testable inside this container, at the cost of
reimplementing a second, parallel public-API surface rather than plugging
into the real one.

## Alternative B: application-local WARP DDI routing

Collected 2026-11-06 after the user explicitly requested investigation of B.
The original approval covered bounded, application-local diagnostics, not
installation, system hooks, or guessed private ABIs. The later W0(b) decision
selects this WARP-specific compatibility boundary as the product direction;
it does not convert the probe into a working driver or authorize private ABI.
The new LLVM-owned
[windows-warp-interposition](../utils/windows-warp-interposition/CMakeLists.txt)
project reuses the probe harness and public adapter-table fixture. No
Microsoft source/test implementation was copied.

### Controlled export matrix

Each case has its own executable directory and DLL named `d3d10warp.dll`.
The forwarding controls copy only the explicitly supplied reference DLL into
their build directories as `feme_warp_reference.dll`. CMake verifies SHA256
`1fd2f9d991f00d890d06c00f791a756446f5f29da508b12fdeb8ffd1b5696add`
(the existing x64 NuGet WARP 1.0.19 binary) before copying it.

| Variant / CTest case | Export policy | Measured result |
|---|---|---|
| `reference` / `reference-forwarding` | Known named exports, `OpenAdapter12`, and ordinal 199 forwarded to reference WARP | Microsoft device/queue/fence control succeeds; not FeMe coverage |
| `public-exports` / `public-exports-interception` | Other named exports forwarded; owned rejecting `OpenAdapter12`; no ordinal 199 | Owned `OpenAdapter12=1`; unsupported by design |
| `private-ordinal` / `private-ordinal-interception` | Same owned open plus ordinal-199 forwarder | Same owned `OpenAdapter12=1`; ordinal forwarding is unnecessary for this stage |
| `bare` / `bare-interception` | Only owned open/counter exports; no forwarding or reference DLL | Owned `OpenAdapter12=1`; unsupported by design; reference DLL not loaded |
| `negotiation` / `os-routed-negotiation` | Owned `OpenAdapter12` fills the public adapter table; no forwarding/reference DLL | Windows queries supported versions/caps and closes the adapter; no device |
| `pinned-version` / `os-routed-pinned-version` | Same as `negotiation`, but pins one public `D3D12DDI_SUPPORTED_0010` version and logs `GetCaps` types/`CreateDevice` thunk-pointer presence | Identical call counters to `negotiation`; `CreateDevice` still unreached -- see [W0(g) pinned-DDI/thunk-service audit](#w0g-pinned-ddithunk-service-audit) |
| `bare` / `generic-software-rejection` | Same DLL, but selected through `CreateSoftwareAdapter` instead of `EnumWarpAdapter` | Zero adapter identity and `OpenAdapter12=0`; unsupported before owned DDI |

The owned WARP cases retain an explicit absolute-path `LoadLibraryExW`
reference, call `EnumWarpAdapter`, and pass that adapter to the real
`D3D12CreateDevice`. Microsoft Basic Render Driver remains enumerated:
vendor `1414`, device `008c`, software flag, LUID `00000000:0001283b`
in this boot. The harness asserts that identity as a diagnostic limitation,
not a FeMe-selection check. D3D12 ultimately returns `0x887a0004` deliberately:
the bare entry rejects opening; the table fixture advertises zero versions
and rejects capabilities. These are routing tests, not working devices.

Exact table-fixture counters on host inbox, host Agility 619, container inbox
and container Agility 619:

```text
Open=1 Size=0 Versions=2 Caps=2 Optional=0 Fill=0 Create=0 Close=1 Destroy=0
```

The test requires one open/close, both kinds of query, and zero device/table
creation callbacks. It does not assume a universal exact query count across
future runtimes. The independent owned cases have no PE forwarders and never
load `feme_warp_reference.dll`; the negotiation harness rejects such a dependency.

### Loader contrast and corrected interpretation

A debugger breakpoint in the bare DLL conclusively records stock
`D3D12Core!NDXGI::CUMDAdapter::OpenAdapter<0>` calling the owned entry point.
The same entry is also reached **without explicit preloading**, when the DLL
is executable-local and named `d3d10warp.dll`. The runtime calls
`LoadLibraryExW("d3d10warp.dll", ..., 0x8)` on the measured host
(`LOAD_WITH_ALTERED_SEARCH_PATH`). The DLL is released after its deliberate
failure, so a module report after `D3D12CreateDevice` says "not loaded".
That report is not evidence that its entry point was never called. Explicit
preloading is useful here to retain counters through failure cleanup, not a
proven routing prerequisite.

The original rejection stub, renamed locally and retained by `--warp-shim`,
also records `OpenAdapter12=1`. Conversely, the same bare DLL through
`--stub`/`CreateSoftwareAdapter` records zero open calls. The original generic
negative result is valid; extending it to WARP-specific selection was not.
Ordinal 199 appears in reference-runtime lookup traces, but neither its
presence nor that lookup establishes a requirement for this owned bootstrap.

### Verification and remaining boundary

Both projects were built with x64 MSVC, SDK/WDK 28000, Debug `/Z7`, sccache,
assertions enabled and PCH disabled. The interposition project explicitly
selects CMake's `Embedded` debug-information format so `/Zi` does not override
`/Z7`. Container cases were built from staged LLVM-owned sources with the
container's compiler and inbox binaries, not just host-built DLLs:
Windows Server 2025 build `26100.33650`; `dxgi.dll`/`d3d12.dll`/
`D3D12Core.dll`/inbox WARP `10.0.26100.33648`;
`dxcore.dll` `10.0.26100.32995`. Host pins are listed above.
Both Agility runs loaded local core `1.619.5.0.20260730.3`, SDK version 619.

| Repeated validation | Result |
|---|---|
| Six interposition CTests, host inbox, each repeated 3 times | 18/18 |
| Six interposition CTests, container inbox, each repeated 3 times | 18/18 |
| Original four probe CTests, host inbox and host Agility, each repeated 3 times | 24/24 |
| Original four probe CTests, source-built container Agility, each repeated 3 times | 12/12 |
| Bare/negotiation/generic-negative controls, host and container Agility, each repeated 3 times | 18/18 |

**Conclusion:** no new/custom kernel driver, installation, reference forwarding,
or ordinal 199 is needed to route stock Windows into owned adapter callbacks
on these measured runtimes. This uses the existing OS WARP adapter
infrastructure; it does not prove that the kernel-routed resource callbacks
work for FeMe. Microsoft's WARP identity is intentionally selected, but no
supported DDI version, actual FeMe D3D12 device, feature level, shader
execution, presentation, or working drop-in implementation is established.
Private dependencies later in device creation remain unknown.

The next bounded technical step is to audit a pinned public DDI version and
the adapter/device/thunk services it requires, separating missing owned
implementation from any genuinely required private boundary. Seek approval
before expanding into private ABI implementation or changing the product's
identity/distribution contract. Do not return to driver installation merely
because the public general-provider search was negative.

### W0(g) pinned-DDI/thunk-service audit

Collected 2026-11-06, extending `negotiation` with a seventh `pinned-version`
variant and `os-routed-pinned-version` CTest. `BootstrapStub.cpp`'s
`getSupportedVersions` still advertises zero versions by default; the
`pinned-version` build instead defines `FEME_BOOTSTRAP_PINNED_VERSION` to
`D3D12DDI_SUPPORTED_0010` (Interface Version R1, Build 10 -- the earliest
public D3D12 UMD DDI baseline in `d3d12umddi.h`), the lowest-surface value to
audit first. `getCaps` now also logs the public `D3D12DDICAPS_TYPE` value of
every query (`FeMeBootstrapGetAudit`/`FeMeBootstrapGetAuditCapacity`), and
`createDevice` records whether its publicly documented thunk-service pointers
(`pKTCallbacks`: kernel-routed `D3DDDI_DEVICECALLBACKS`;
`p12UMCallbacks`: user-mode-only `D3D12DDI_CORELAYER_DEVICECALLBACKS_0003`)
are non-null, without implementing any capability or device contract.

Measured result, container inbox runtime, repeated 3 times
(`ctest --repeat until-fail:3`; 7/7 passed per run across all seven
interposition CTests, including the new `os-routed-pinned-version`):

```text
Bootstrap calls: Open=1 Size=0 Versions=2 Caps=2 Optional=0 Fill=0 Create=0 Close=1 Destroy=0
GetCaps Type values queried (2 total): 1074 1007
CreateDevice args: Interface=0 Version=0 pKTCallbacks=null p12UMCallbacks=null
```

This is identical to the zero-advertised-version baseline's counters: pinning
one supported interface version does not by itself change how many times
`GetSupportedVersions`/`GetCaps` are called, and `CreateDevice` is still never
reached (`Create=0`). The two logged `D3D12DDICAPS_TYPE` values are
`D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1` (1074) and
`D3D12DDICAPS_TYPE_3DPIPELINESUPPORT` (1007): the runtime queries the newer,
input/output `D3D12DDI_3DPIPELINESUPPORT1_DATA_0081` cap first (it carries the
runtime's own requested `HighestRuntimeSupportedFeatureLevel`, matching the
probe's `D3D12CreateDevice(..., D3D_FEATURE_LEVEL_11_0, ...)` call), then
falls back to the older enum-only `D3D12DDICAPS_TYPE_3DPIPELINESUPPORT` when
the first attempt fails. Both are answered with `E_NOTIMPL` here, and no
later cap (shader model, options, architecture info, ...) is ever reached.

**This sharpens, not resolves, the open boundary.** Both caps types, their
exact structs, and `D3D12DDIARG_CREATEDEVICE_0003`'s thunk-service pointer
types are fully public, documented in `d3d12umddi.h` -- no private ordinal,
undocumented struct, or guessed signature is involved. The reason
`CreateDevice` is never reached is that this experiment deliberately never
answers a capability query with success; that is **missing owned
implementation, not a demonstrated private boundary**. The genuinely private
question -- whether an owned user-mode driver can actually be bound to a
kernel-mode WDDM adapter object without installing one, i.e. how an
existing-identity UMD like WARP's satisfies `pKTCallbacks`'s kernel-routed
thunks -- remains unanswered, because negotiation never reaches the point
where those pointers would be populated (`pKTCallbacks`/`p12UMCallbacks` are
both still logged `null`, since `createDevice` itself is never invoked).

The next bounded step is to answer `D3D12DDICAPS_TYPE_3DPIPELINESUPPORT` and
`_0081_3DPIPELINESUPPORT1` truthfully and minimally (e.g. echoing back the
runtime's own requested feature level rather than fabricating a larger one),
while continuing to fail every other cap and still returning `E_NOTIMPL` from
`createDevice`, to determine whether capability negotiation alone is
sufficient to reach `CreateDevice` with this pinned version, or whether the
version itself (`D3D12DDI_SUPPORTED_0010`) is rejected independently of caps.

### W0(g) follow-up: `CreateDevice` is reached, both thunk-service pointer
### families are non-null

Collected 2026-11-06 (same day, follow-up measurement). `getCaps` in
`BootstrapStub.cpp` now answers the two previously-logged caps truthfully and
minimally, still without fabricating any other capability:

- `D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1`: echoes the runtime's own
  `HighestRuntimeSupportedFeatureLevel` input field back as
  `MaximumDriverSupportedFeatureLevel` -- a true statement, not a larger
  fabricated claim, since the data the UMD "discovers" is exactly what the
  runtime already told it.
- `D3D12DDICAPS_TYPE_3DPIPELINESUPPORT`: reports
  `D3D12DDI_3DPIPELINELEVEL_1_0_GENERIC`, the lowest defined level -- a
  truthful floor, not a fabricated higher tier.

Every other cap, and `createDevice` itself, are still left returning
`E_NOTIMPL`/deliberately failing exactly as before; only the two already-
observed cap queries gained a real (if minimal) answer.

Measured result, container inbox runtime, repeated 3 times
(`ctest --repeat until-fail:3`; 7/7 passed per run):

```text
Bootstrap calls: Open=1 Size=0 Versions=2 Caps=1 Optional=0 Fill=0 Create=1 Close=1 Destroy=0
GetCaps Type values queried (1 total): 1074
CreateDevice args: Interface=786442 Version=0 pKTCallbacks=non-null p12UMCallbacks=non-null
```

Three findings here:

1. **`CreateDevice` is reached (`Create=1`).** Answering the first cap
   (`D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1`, 1074) truthfully was
   sufficient; the runtime never falls back to the older
   `D3D12DDICAPS_TYPE_3DPIPELINESUPPORT` query at all once the newer one
   succeeds (`Caps=1`, not `2`), confirming the earlier hypothesis that 1007
   is a fallback for runtimes/drivers that don't answer 1074. This resolves
   the "missing owned implementation, not a demonstrated private boundary"
   framing from the prior measurement in the affirmative: it genuinely was
   just missing implementation. No private ordinal, undocumented struct, or
   guessed signature was needed to get this far.
2. **`Interface=786442` (`0x000C000A`) decodes exactly to the pinned
   version.** `D3D12DDI_MAJOR_VERSION` is `12` (`0x0C`), and
   `D3D12DDI_SUPPORTED_0010`'s `D3D12DDI_INTERFACE_VERSION_R1` component is
   `0x000A` (minor version `10`); `Version=0` matches
   `D3D12DDI_BUILD_VERSION_0010`'s value of `0`. The runtime negotiated
   precisely the one interface version this experiment advertised -- not a
   different or higher one it silently substituted.
3. **Both thunk-service pointer families are non-null.** `pKTCallbacks`
   (the kernel-routed `D3DDDI_DEVICECALLBACKS*`) and `p12UMCallbacks` (the
   user-mode-only `D3D12DDI_CORELAYER_DEVICECALLBACKS_0003*`) are both
   populated by the stock runtime when it calls `createDevice` on this
   LLVM-owned, non-installed `d3d10warp.dll`. This is the first direct
   evidence bearing on the "genuinely private question" from the prior
   measurement: the runtime supplies a real, usable kernel-routed callback
   table to an owned UMD identity reached purely through `EnumWarpAdapter`'s
   existing-identity substitution, with **no kernel-mode driver installed by
   this experiment**. This does not yet prove those kernel-routed callbacks
   can be *invoked* successfully (no resource/allocation call has been
   attempted against them) -- only that the pointer itself is real and
   non-null at this stage, routed through whatever KM adapter object already
   backs the system's WARP/Microsoft Basic Render Driver identity. The next
   bounded step is to dereference and call one read-only-feeling entry (e.g.
   a diagnostic/logging-style callback, not an allocation) to see whether it
   is actually live, before considering any real resource contract.

This measurement still implements no capability beyond the two caps above and
no device contract; `createDevice` still returns `E_NOTIMPL` after capturing
the audit evidence, so the probe's overall `FAILED(Result)` expectation is
unchanged and no new CTest assertion needed loosening.

### W0(g) follow-up: callback liveness probe and newer-version control

Collected 2026-11-07 (same container session, direct continuation of the
prior measurement). Two independent, bounded experiments, both still
implementing no capability beyond the existing two caps and still returning
`E_NOTIMPL` from `createDevice`:

**1. Callback-liveness probe (`callback-probe` variant, pins
`D3D12DDI_SUPPORTED_0010`, the same version that already reached
`CreateDevice`).** Rather than only null-checking `p12UMCallbacks`, this
variant also dereferences and *calls* exactly one entry --
`p12UMCallbacks->pfnSetErrorCb(hRTDevice, E_NOTIMPL)` -- wrapped in SEH
(`__try`/`__except`) so a fault would be caught and reported rather than
crashing the harness. `pfnSetErrorCb` was chosen deliberately because it is
pure user-mode (its first parameter is `D3D10DDI_HRTDEVICE`, with no
kernel-mode-routed argument) and purely diagnostic -- the documented
mechanism for a driver to report a device error back to the runtime, not an
allocation/resource operation. The two representative kernel-routed
(`pKTCallbacks`) entries, `pfnAllocateCb`/`pfnDeallocateCb`, are still only
null-checked, never invoked, per the explicit "not an allocation/resource
call" instruction.

Measured result, container inbox runtime, repeated 3 times
(`ctest --repeat until-fail:3`; 9/9 passed per run):

```text
Bootstrap calls: Open=1 Size=1 Versions=2 Caps=1 Optional=0 Fill=0 Create=1 Close=1 Destroy=0
GetCaps Type values queried (1 total): 1074
CreateDevice args: Interface=786442 Version=0 pKTCallbacks=non-null p12UMCallbacks=non-null
CreateDevice inner callback pointers (read-only, never invoked unless noted): pKTCallbacks->pfnAllocateCb=non-null pKTCallbacks->pfnDeallocateCb=non-null p12UMCallbacks->pfnSetErrorCb=non-null
Callback probe (p12UMCallbacks->pfnSetErrorCb): Attempted=1 Completed=1 ExceptionCaught=0 ExceptionCode=0x00000000
```

**The callback completed normally, with no SEH exception caught.** This is
the first direct evidence that a thunk-service callback supplied through
this owned-identity, no-kernel-driver-installed path is not merely a
non-null pointer but is genuinely *live and callable* -- the stock runtime's
own error-reporting machinery accepted a real call from this LLVM-owned
`d3d10warp.dll`. This remains narrowly scoped: it says nothing yet about
whether the kernel-routed (`pKTCallbacks`) allocation/residency callbacks are
similarly live, since those were deliberately not invoked here, and it says
nothing about whether a real resource/allocation contract could be built on
top of this -- only that the one pure user-mode diagnostic callback this
experiment chose to call did not fault.

**2. Newer-pinned-version control (`pinned-version-newer` variant, pins
`D3D12DDI_SUPPORTED_0119`, the newest `D3D12DDI_SUPPORTED_0NNN` macro in this
WDK's `d3d12umddi.h`, "Interface Version R8").** Same two caps answered
identically; everything else unchanged.

Measured result, container inbox runtime, repeated 3 times (same `ctest`
run; 9/9 passed):

```text
Bootstrap calls: Open=1 Size=0 Versions=2 Caps=1 Optional=0 Fill=0 Create=0 Close=1 Destroy=0
GetCaps Type values queried (1 total): 1074
CreateDevice args: Interface=0 Version=0 pKTCallbacks=null p12UMCallbacks=null
```

**`CreateDevice` is not reached (`Create=0`), and notably `CalcPrivateDeviceSize`
is not reached either (`Size=0`)** -- the runtime stops silently right after
`GetCaps` succeeds, the same single cap query as the working case, with no
additional cap queries logged and no fallback to an older interface version
attempted. This directly answers this session's control question: reaching
`CreateDevice` with this minimal two-cap implementation is **not** simply "any
pinned version works once the observed caps are answered" -- it is specific
to (at least) the older `D3D12DDI_SUPPORTED_0010` version tested so far. The
`D3D12DDI_ADAPTERFUNCS` table itself is unversioned (checked: its six
function-pointer fields are unconditionally defined, not gated behind any
`D3D_UMD_INTERFACE_VERSION` macro), so the divergence is not caused by the
adapter-function table shape; its cause is not yet established. A natural
bounded follow-up is bisecting across the intermediate
`D3D12DDI_SUPPORTED_0NNN` values to find where this behavior changes,
rather than guessing at a cause.

Both new variants are permanent CTest entries (`os-routed-callback-probe`,
`os-routed-pinned-version-newer`), both using the existing
`--warp-bootstrap-audit` probe mode. At the time of this measurement, neither
asserted a specific value for the
new evidence fields (consistent with the audit-only philosophy already
established for this harness) beyond a basic internal-consistency check (if
the callback probe ran at all, it must report either completing or having
been caught by SEH, never neither). The VM follow-up below tightens the
callback variant to require a completed, exception-free invocation and the
observed device-removal result.

### W0(g) public DDI-version matrix (VM measurements)

#### W0(g) 0022/0072/0110 SDK-discovery follow-up (2026-11-26)

The standalone matrix project initially used only MSVC discovery and did not
add the installed Windows SDK `um`/`shared` include directories explicitly.
This session added deterministic SDK discovery by scanning `10.0.*` directories
under both standard Windows Kits locations and preferring the newest directory
containing `d3d12umddi.h`.

The same 0022/0072/0110 matrix was then rebuilt and run natively with the
ARM64 MSVC toolchain. It passed all 18 LIT matrix and negative-control tests,
matching the earlier x64-toolchain run on the ARM64 host.

A broader boundary rerun added `0010`, `0070`, and `0071`. Native ARM64 and
x64-toolchain builds both passed all 28 strict matrix/negative-control LIT
tests. `0010`, `0022`, `0072`, and `0110` reached `CreateDevice`; `0070` and
`0071` remained expected rejections before device-size calculation and
`CreateDevice`. This is repeatable public negotiation evidence, not real
device, allocation, residency, or resource-path closure.

The complete 29-version native ARM64 matrix listed in this section also passed
166 strict LIT cases with the same 0070/0071 rejection expectation: every
version had a successful matrix build and a pass/fail stage assertion
appropriate to its observed public runtime behavior.

The matrix was rebuilt for public versions `0022`, `0072`, and `0110` with
SDK/WDK 10.0.26100.0 on Windows 11 Enterprise build 26300 ARM64. The first
run's `0072` expectation was invalid: `_0072` reached `CreateDevice`,
`CalcPrivateDeviceSize`, and the stub callback tables; the harness's only
result was the deliberate `E_NOTIMPL` device rejection. With the
expectations corrected, all 18 matrix and negative-control LIT tests passed.
The measured boundary is recorded but remains an audit result: no real
device, allocation, residency, or working resource contract was created.

The application-local probe project
[`windows-warp-interposition`](../utils/windows-warp-interposition/CMakeLists.txt)
now accepts a semicolon-separated list of public
`D3D12DDI_SUPPORTED_00NN` macros through `FEME_PROBE_DDI_VERSIONS`. Each entry
builds an owned audit shim and an `os-routed-pinned-version-custom-NNNN`
CTest, plus a paired `-wrong-stage` negative control.
`FEME_PROBE_DDI_MATRIX_ONLY=ON` omits the unrelated WARP-forwarding
controls, so this matrix does not require the pinned NuGet WARP binary. The
matrix remains an audit stub: it cannot establish a working device or
resource lifecycle.

The matrix was built with MSVC 19.44.35230.0 for x64 and Windows SDK/WDK
10.0.26100.0, CMake 3.31.6, and Ninja 1.12.1, then run on Windows 11
Enterprise build 26300 (ARM64). The system inbox `d3d12.dll` and
`D3D12Core.dll` were both 10.0.26100.9818. The runtime selected
`Microsoft Basic Render Driver` with WARP identity
`vendor=1414`, `device=008c`, `flags=2`. Twenty-nine public versions were
tested: representative interface/build boundaries from 0010 through 0110,
plus every macro defined by this WDK from 0060 through 0089. All 29 original CTest cases passed as audit assertions, but the result varied
at two exact builds:

- Every tested version other than 0070 and 0071 reached
  `CalcPrivateDeviceSize` and `CreateDevice`; `CreateDevice` deliberately
  returned `E_NOTIMPL` (`0x80004001`). The counters were
  `Open=1, Size=1, Versions=2, Caps=1, Create=1, Close=1`.
- `D3D12DDI_SUPPORTED_0070` and `_0071` returned
  `DXGI_ERROR_UNSUPPORTED` (`0x887a0004`) before
  `CalcPrivateDeviceSize` or `CreateDevice` (`Open=1, Size=0, Versions=2,
  Caps=1, Create=0, Close=1`). Each was repeated three times with the same
  result; `_0072` was the adjacent successful negotiation control.

Thus, on this particular inbox runtime, the earlier 0119 failure is not a
general "newer DDI" cutoff: the unsupported point is limited to builds 0070
and 0071 in the tested range, with 0072 and later tested values reaching the
stub. The cause of this narrow rejection remains unknown. No allocation or
residency callback was invoked, and `E_NOTIMPL` is not device creation.

To reproduce, use the x64 Visual Studio developer environment configured for
the same installed SDK/WDK (`VsDevCmd.bat -arch=amd64 -winsdk=10.0.26100.0`),
and keep configure/build/test in that environment so the matching WDK include
path remains selected. Update the macro list to match the VM's `d3d12umddi.h`:

```powershell
$cmake = 'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
$ninja = 'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
$repo = 'C:\Users\cbieneman\dev\llvm-project\feme'
$build = 'C:\Users\cbieneman\dev\warp-ddi-matrix'
$ddiVersions = @(
  'D3D12DDI_SUPPORTED_0010', 'D3D12DDI_SUPPORTED_0020',
  'D3D12DDI_SUPPORTED_0030', 'D3D12DDI_SUPPORTED_0040',
  'D3D12DDI_SUPPORTED_0050', 'D3D12DDI_SUPPORTED_0060',
  'D3D12DDI_SUPPORTED_0061', 'D3D12DDI_SUPPORTED_0062',
  'D3D12DDI_SUPPORTED_0063', 'D3D12DDI_SUPPORTED_0064',
  'D3D12DDI_SUPPORTED_0065', 'D3D12DDI_SUPPORTED_0070',
  'D3D12DDI_SUPPORTED_0071', 'D3D12DDI_SUPPORTED_0072',
  'D3D12DDI_SUPPORTED_0073', 'D3D12DDI_SUPPORTED_0074',
  'D3D12DDI_SUPPORTED_0075', 'D3D12DDI_SUPPORTED_0076',
  'D3D12DDI_SUPPORTED_0080', 'D3D12DDI_SUPPORTED_0081',
  'D3D12DDI_SUPPORTED_0082', 'D3D12DDI_SUPPORTED_0083',
  'D3D12DDI_SUPPORTED_0084', 'D3D12DDI_SUPPORTED_0086',
  'D3D12DDI_SUPPORTED_0088', 'D3D12DDI_SUPPORTED_0089',
  'D3D12DDI_SUPPORTED_0090', 'D3D12DDI_SUPPORTED_0100',
  'D3D12DDI_SUPPORTED_0110'
) -join ';'
& $cmake -S "$repo\utils\windows-warp-interposition" `
  -B $build -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninja" `
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=cl.exe `
  -DCMAKE_SYSTEM_VERSION=10.0.26100.0 `
  "-DCMAKE_CXX_FLAGS_DEBUG=/Z7 /Ob0 /Od /RTC1" `
  -DFEME_PROBE_DDI_MATRIX_ONLY=ON `
  "-DFEME_PROBE_DDI_EXPECT_UNSUPPORTED=D3D12DDI_SUPPORTED_0070;D3D12DDI_SUPPORTED_0071" `
  "-DFEME_PROBE_DDI_VERSIONS=$ddiVersions"
& $cmake --build $build --target check-feme-windows-probes --parallel 2
```

The custom targets are the only targets in matrix-only mode, so a default
build compiles all versions in `$ddiVersions`. Preserve the exact WDK macro
list and environment details with each result; SDK-version mismatches can
silently test a different header/runtime combination.

### W0(g) strict negotiation gates and versioned callback audit (VM)

Follow-up on 2026-11-17, using the same VM and SDK/WDK 10.0.26100.0.
The audit now distinguishes an observed failure from an expected negotiation
stage:

- `--expect-create-device` requires one size calculation and one
  `CreateDevice`, the deliberate `E_NOTIMPL` result, matching pinned and
  negotiated 64-bit DDI versions, populated runtime callback tables and
  `pfnSetErrorCb`, and adapter close without device destruction.
- `--expect-unsupported` requires `DXGI_ERROR_UNSUPPORTED` before either
  device-size calculation or device creation, and adapter close.
- `--expect-callback` additionally requires exactly one completed
  `pfnSetErrorCb` invocation, no SEH exception, and
  `DXGI_ERROR_DEVICE_REMOVED` (`0x887a0005`). Reporting `E_NOTIMPL` through
  that callback changes the runtime result; it is not interchangeable with
  the callback-free stub's `E_NOTIMPL`.
- Strict modes require the module registered as `d3d10warp.dll` to be the
  exact module handle explicitly loaded for the audit, with no reference
  WARP forwarding dependency. Adapter identity alone is insufficient.

Custom matrix cases default to `--expect-create-device`. Only versions
explicitly listed in `FEME_PROBE_DDI_EXPECT_UNSUPPORTED`, a checked subset of
`FEME_PROBE_DDI_VERSIONS`, use the rejection expectation. Do not copy the
0070/0071 exception list to another runtime without measuring it. Each case
has a paired wrong-stage CTest which requires exit code 1 and the explicit
expectation-mismatch diagnostic, not merely any failure or DLL-load error.
The unqualified `--warp-bootstrap-audit DLL` remains available for discovery
and compatibility with older audit shims; it is not a strict regression gate.

The public callback audit also corrects an important interpretation:
`p12UMCallbacks` is **not exclusively user-mode diagnostics**. Its public
core-layer tables also contain kernel-service wrappers. The WDK's
`D3D12DDI_CORELAYER_DEVICECALLBACKS_0022` extends the older callback prefix
with allocation/deallocation entries. The shim reads those added entries
only when the negotiated DDI is at least `D3D12DDI_SUPPORTED_0022`.

| Negotiated DDI samples | Legacy KT allocate/deallocate | KT `Deallocate2` | Core-layer 0022 allocate/deallocate |
|---|---|---|---|
| 0010, 0020 | Both non-null | Non-null | Not read: older contract |
| 0022, 0072, 0110 | Both null | Null | Both non-null |

These are pointer observations, not invocation evidence. In these samples,
KT `MakeResident`, `Evict`, `CreatePagingQueue`, `DestroyPagingQueue` and
`MapGpuVirtualAddress` were non-null. Core-layer `MakeResident`/`Evict`
were non-null, while its paging-queue entries were null. This identifies
the public, versioned allocation surface to investigate next; a null legacy
KT entry is not proof that allocation is unavailable. At this stage no
kernel-service callback was invoked and no allocation or real device was
created; the paging-queue follow-up below adds invocation evidence separately.

Validation used MSVC 19.44.35230.0, warnings as errors, assertions and
disabled PCH:

| Run | Result |
|---|---|
| x64 inbox, original 29 DDI versions with explicit 0070/0071 rejection expectations and paired negative controls | 58/58 CTests, each repeated three times |
| Native ARM64 inbox, 0010/0022/0070/0071/0072/0110 with paired negative controls | 12/12 CTests, each repeated three times |
| Native ARM64 Agility 619 (`D3D12Core.dll` 1.619.5.0), same six versions through the separately built Agility probe | All six strict expectations passed; loaded core path verified under `AgilitySDK` |
| Native ARM64 callback-enabled 0010 shim, inbox and Agility 619 | Both strict callback checks passed; completed once, no exception, device-removal result |
| Original standalone probe controls, x64 inbox and native ARM64 Agility | 4/4 CTests in each build |
| Direct, non-OS-routed adapter-table regression | 1/1 CTest |

For native builds use `VsDevCmd.bat -arch=arm64 -host_arch=amd64` and a
separate build directory. Match the shim, harness and Agility core
architectures. The available local Agility 619 binary was ARM64; no x64
Agility result is claimed here. The callback-only control was built with
`FEME_BOOTSTRAP_PROBE_CALLBACK=1` and run with `--expect-callback`, separately
from the callback-free version matrix.

Both native runtimes reject 0070/0071 at the same stage as the x64 inbox
matrix, while 0072 reaches the stub. Thus the rejection is not limited to
x64 emulation or the inbox runtime. The public header describes 0070/0071
as R7 builds 0/1 and 0072 as R7 build 2 with revised `AddToStateObject`
DDIs; that is a version boundary, **not an established cause** of rejection.
The exact runtime reason remains unknown. W0(g) stays open for that
explanation and, more importantly, an owned device and kernel-service
resource lifecycle through the unmodified WARP kernel-mode driver.

### W0(g) public kernel paging-queue lifecycle (VM)

Follow-up on 2026-11-17, on the same Windows 11 Enterprise build 26300 ARM64
VM, using MSVC 19.44.35230.0 and SDK/WDK 10.0.26100.0. An explicitly
enabled, LLVM-owned shim now invokes the runtime-supplied
`pKTCallbacks->pfnCreatePagingQueueCb` and `pfnDestroyPagingQueueCb`
during its deliberately failing `CreateDevice`.

The public contracts used are
[D3D12DDIARG_CREATEDEVICE_0003](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/ns-d3d12umddi-d3d12ddiarg_createdevice_0003),
[pfnCreatePagingQueueCb](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_createpagingqueuecb),
[D3DDDICB_CREATEPAGINGQUEUE](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-d3dddicb_createpagingqueue),
and [pfnDestroyPagingQueueCb](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_destroypagingqueuecb).
The shim passes `hRTDevice.handle`, a zero-initialized create structure with
normal priority and physical adapter index zero, and no private driver data.
On successful creation it records a nonzero paging-queue handle, a nonzero
sync-object handle and a non-null CPU fence mapping. It then destroys the
queue using the returned queue handle. The public destruction contract
also invalidates the associated sync object and fence mapping.

Both callbacks returned `S_OK` for each of the four versions that reached
`CreateDevice`:

| Runtime / architecture | DDI versions | Result |
|---|---|---|
| Inbox 10.0.26100.9818, x64 process | 0010, 0022, 0072, 0110 | Create/destroy both `S_OK`, all three outputs present, no SEH exception; each repeated three times |
| Inbox 10.0.26100.9818, native ARM64 | Same four | Same result; each repeated three times |
| Agility 619, core 1.619.5.0, native ARM64 | Same four | Same result; each repeated three times; actual loaded core path verified under `AgilitySDK` |
| All three configurations | 0070, 0071 | Expected `DXGI_ERROR_UNSUPPORTED` before `CreateDevice`; no paging callback attempted; each repeated three times |

Representative successful telemetry:

```text
Kernel paging queue probe: Enabled=1 CreateAttempted=1 CreateReturned=1 CreateResult=0x00000000 HasPagingQueue=1 HasSyncObject=1 HasFenceMapping=1 DestroyAttempted=1 DestroyReturned=1 DestroyResult=0x00000000 ExceptionCode=0x00000000
```

The shim returns `E_NOTIMPL` after a successful round trip. There is still
no owned device table, successful `D3D12CreateDevice`, buffer/texture
allocation, residency operation or command submission. The fence mapping is
not dereferenced, and none of the returned values is used after destruction.
This proves invocation and a bounded lifecycle through public runtime
kernel-service callbacks under the selected WARP identity, not the complete
WARP-kernel resource contract or an independently traced miniport call.
No system DLL, driver installation, signing or registry change was required.

The experiment is default-off. `FEME_PROBE_PAGING_QUEUE=ON` applies only to
the configured custom DDI matrix and selects `--expect-paging-queue`.
That runner mode requires the existing strict negotiation/provenance checks
plus both callback calls returning `S_OK`, all three outputs present and no
exception. It rejects a read-only shim rather than treating pointer
availability as successful execution. Explicitly rejected versions retain
their pre-device rejection expectation. Run the error-reporting callback
probe separately: setting a device error is intentionally incompatible with
this successful lifecycle experiment.

Failures are observable and do not become successful audit results.
The shim propagates callback failure HRESULTs and records SEH exception
codes. It does not destroy a queue after a failed create, but always attempts
destruction after a successful create with a valid queue handle, even if the
sync handle or fence mapping is missing. Incomplete outputs, non-`S_OK`
success codes and failed/exceptional destruction fail the strict check.
Separate mock-only fixtures exercise those paths without kernel calls.

Validation:

- The six-version x64 and native inbox matrices each passed 12/12 CTests
  (six expected outcomes and six wrong-stage controls), each repeated three
  times. The six native Agility outcomes also passed three repetitions.
- Both architectures passed all 14 mock scenarios plus the existing direct
  adapter-table regression (15/15 CTests each). Scenarios include missing
  callbacks/device/table, create OOM, destruction failure, missing outputs,
  exceptions in either callback, and unexpected `S_FALSE` results.
- The default-off x64 29-version matrix retains its prior negotiation
  checks and adds disabled-paging negative controls for versions reaching
  `CreateDevice` (85/85 CTests); a read-only shim must fail
  `--expect-paging-queue`.
- The four original reference-WARP/software-WARP/rejection/missing-module
  controls passed on native Agility 619.

To reproduce the opt-in matrix, use the matching Visual Studio developer
environment (`VsDevCmd.bat -arch=arm64 -host_arch=amd64
-winsdk=10.0.26100.0` for native ARM64, or `-arch=amd64` for x64) and a
separate build directory:

```powershell
$repo = 'C:\Users\cbieneman\dev\llvm-project\feme'
$build = 'C:\Users\cbieneman\dev\warp-paging-probe'
$versions = @(
  'D3D12DDI_SUPPORTED_0010', 'D3D12DDI_SUPPORTED_0022',
  'D3D12DDI_SUPPORTED_0070', 'D3D12DDI_SUPPORTED_0071',
  'D3D12DDI_SUPPORTED_0072', 'D3D12DDI_SUPPORTED_0110'
) -join ';'
cmake -S "$repo\utils\windows-warp-interposition" -B $build -G Ninja `
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=cl.exe `
  -DCMAKE_SYSTEM_VERSION=10.0.26100.0 `
  "-DCMAKE_CXX_FLAGS_DEBUG=/Z7 /Ob0 /Od /RTC1" `
  -DFEME_PROBE_DDI_MATRIX_ONLY=ON -DFEME_PROBE_PAGING_QUEUE=ON `
  "-DFEME_PROBE_DDI_VERSIONS=$versions" `
  "-DFEME_PROBE_DDI_EXPECT_UNSUPPORTED=D3D12DDI_SUPPORTED_0070;D3D12DDI_SUPPORTED_0071"
cmake --build $build --parallel 2
cmake --build $build --target check-feme-windows-probes --parallel 2
```

The standalone `windows-adapter-bootstrap` project builds the mock fixtures.
For Agility, use the separately built `windows-adapter-probe` with its
documented core/version options and a matching-architecture shim; run
`--warp-bootstrap-audit <shim-path> --expect-paging-queue` for each accepted
version and `--expect-unsupported` for the two rejected controls.

W0(g) remains open. The next resource gate is a public allocation/
deallocation and residency lifecycle, using the version-appropriate
callback surface, followed by a real owned device. Do not infer either from
this paging-queue result or introduce private WARP allocation data without
separate approval. The exact 0070/0071 rejection reason also remains unknown.

### W0(g) public KMT standard-allocation and residency control (VM)

The standalone LLVM-owned `utils/windows-kmt-allocation` diagnostic now
exercises a separate public OS allocation/residency control on the current
Windows 11 Enterprise build 26300 ARM64 VM. Both native ARM64 and emulated
x64 builds use MSVC 19.44.35230.0 and SDK/WDK 10.0.26100.0.
This executable uses DXGI and GDI/KMT, not D3D12: there is no inbox/Agility
core or negotiated UMD DDI selection to infer from these results.

The public UMD allocation structures (`D3DDDICB_ALLOCATE` and
`D3D12DDICB_ALLOCATE_0022`, including their allocation-info structures)
do not expose an allocation size or the KMT standard-allocation input.
An optional private driver-data pointer does not document WARP's allocation
encoding. The control therefore does **not** invent private data, cast a
runtime device handle to a KMT device handle, or pass allocations between
different devices.

Instead, it asserts DXGI WARP identity (`1414:008c`, software flag), opens
that adapter's LUID through `D3DKMTOpenAdapterFromLuid` and creates a
**separate** KMT device with zero device flags. It backs a single 64 KiB
`D3DKMT_STANDARDALLOCATIONTYPE_EXISTINGHEAP` with zero-initialized
`VirtualAlloc` memory and uses `D3DKMTCreateAllocation2`. Following the
[public create-allocation flag contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/ns-d3dkmthk-_d3dkmt_createallocationflags),
the flags are `StandardAllocation`, `ExistingSysMem`, `CreateShared`,
`CrossAdapter`, `CreateResource` and `NtSecuritySharing`.
`ExistingSection` is not combined with `ExistingSysMem`. Standard-allocation
flags, runtime/driver private-data pointers and sizes, and other allocation
flags are zero; in particular, **`NoKmdAccess=0`**. No shared NT handle is
exported. The documented standard-allocation `ExistingSysMem` case
explicitly accepts a user memory pointer; the general header comment about
user-mode `ExistingSysMem` alone is not the standard-allocation contract.

The control creates a normal-priority paging queue on that same KMT device,
makes the allocation resident, waits for asynchronous completion when
necessary, and evicts it. The observed outputs are:

| Operation | Native ARM64 | x64 |
|---|---|---|
| Open adapter / create KMT device | `STATUS_SUCCESS` / `STATUS_SUCCESS` | Same |
| Create standard allocation | `STATUS_SUCCESS`; nonzero resource/allocation handles | Same |
| Create paging queue | `STATUS_SUCCESS`; queue, sync object and fence mapping present | Same |
| Make resident | `STATUS_PENDING` (`0x00000103`); one allocation; paging fence `7001`; bytes to trim `0` | Same |
| Register asynchronous CPU fence wait | `STATUS_SUCCESS` | Same |
| Wait for paging event, 10000 ms bound | `WAIT_OBJECT_0` | Same |
| Evict | `STATUS_SUCCESS` | Same |
| Destroy allocation / paging queue / device / close adapter | All `STATUS_SUCCESS` | Same |

Fence values and LUIDs are observations, not pinned constants. A synchronous
`STATUS_SUCCESS` make-resident result is also accepted. All other operations
require exact `STATUS_SUCCESS`; unexpected informational statuses fail.
The allocation count and required handles/mapping must be present.
The mapped fence address is not dereferenced. For pending residency,
`D3DKMTWaitForSynchronizationObjectFromCpu` registers a process-owned event,
then `WaitForSingleObject` has a 10-second limit; a failed registration,
timeout or failed wait is an error, never successful residency.
Eviction is not attempted before completion. This proves OS acceptance
and completion of the public residency operations, not data correctness,
physical memory migration, GPU virtual-address mapping or command execution.

Cleanup attempts resource/allocation destruction, paging-queue destruction,
device destruction, adapter close and event/backing-memory release.
A valid resource or allocation returned with incomplete companion outputs
is still destroyed. Device destruction is attempted even after an earlier
cleanup failure, but the original failure still fails the test. Backing
memory is retained until process exit if device teardown fails rather than
freed while the device could retain it. Queue destruction owns the associated
sync object and fence mapping; they are not reused or separately destroyed.
All HRESULT/NTSTATUS stages and cleanup errors are reported.

Before the runner migration, each architecture passed **31/31 CTests, each
repeated three times**:
one real public lifecycle and 30 mock-only fixtures. Fixtures check required
flags, zero private data, same-device handles and cleanup call order;
they cover synchronous/pending success, open/device/allocation/queue/
residency/wait/eviction failures, incomplete outputs, unexpected positive
statuses, wait timeout/failure, teardown failures and backing-memory
retention. Mock fixtures never invoke KMT; their backing memory/event are
ordinary process-owned Win32 objects.

To reproduce, enter the matching Visual Studio developer environment
(`VsDevCmd.bat -arch=arm64 -host_arch=amd64 -winsdk=10.0.26100.0` for
native ARM64, or `-arch=amd64` for x64), then use a separate build directory:

```powershell
$repo = 'C:\Users\cbieneman\dev\llvm-project\feme'
$build = 'C:\Users\cbieneman\dev\warp-kmt-allocation'
cmake -S "$repo\utils\windows-kmt-allocation" -B $build -G Ninja `
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=cl.exe `
  -DCMAKE_SYSTEM_VERSION=10.0.26100.0 `
  "-DCMAKE_CXX_FLAGS_DEBUG=/Z7 /Ob0 /Od /RTC1"
cmake --build $build --parallel 2
cmake --build $build --target check-feme-windows-probes --parallel 2
& "$build\feme-windows-kmt-allocation.exe"
```

W0(g) remains open. This control does not load the owned UMD, invoke its
runtime allocation callbacks, implement an owned D3D12 heap/resource, create
a working owned D3D12 device or independently trace a miniport call.
The next integration gate is a documented resource lifecycle associated
with the **runtime-owned** device, not reuse of these separate-device handles.
Private WARP allocation ABI still requires separate approval. No system
binary, kernel driver, registry, signing or installation change was made.

### W0(g) LIT test-runner correction

All four standalone projects (`windows-adapter-probe`,
`windows-adapter-bootstrap`, `windows-warp-interposition` and
`windows-kmt-allocation`) now share LIT registration through
`utils/windows-probe-tests/WindowsProbeTests.cmake`. There are no
`enable_testing`, `add_test`, `set_tests_properties` or CTest-module
registrations in FeMe's CMake files. The check target builds required
executables/DLLs before running LIT, including dependencies embedded in
the negative-control arguments. Generated tests are configuration-specific;
reconfiguring a DDI matrix removes obsolete generated cases.

The original success/rejection assertions remain in their harnesses.
LIT's `not` handles the missing-module case. Wrong-stage and disabled-paging
controls retain the explicit exit-code/diagnostic check, rather than passing
on any error. Each test has a 30-second limit through the LIT check target.
To repeat a suite, invoke the check target repeatedly; CTest's
`--repeat until-fail:3` is not a LIT option.

LIT validation on this VM:

| Suite | Result |
|---|---|
| Native ARM64 adapter reference/rejection/missing-module controls | 4/4 passed |
| Native ARM64 direct adapter and paging fixtures | 15/15 passed |
| Native ARM64 paging-enabled six-DDI matrix and wrong-stage controls | 12/12 passed |
| x64 default-off 29-DDI matrix, wrong-stage and disabled-paging controls | 85/85 passed |
| Public KMT allocation/residency and failure fixtures | 31/31 passed on native ARM64 and x64 |
| Reconfigure native matrix to two DDIs, paging disabled | 5/5 passed; no stale cases from the prior matrix |
| Shared-core LIT target | 90/90 passed |
| Bounded fuzz LIT target | 6/6 passed |
| Vulkan unit tests through `FeMe-Unit` LIT | 892 passed, 15 skipped, zero failures |

These are LIT results, distinct from the historical CTest counts above.
The Vulkan unit-test target already uses `add_feme_unittest` and
the `FeMe-Unit` GoogleTest LIT suite; it requires no CTest conversion.
The shared-core and bounded fuzz check targets also now enter through LIT,
and seed-corpus cases are included in the regular `check-feme` suite.
An additional full `check-feme` build reached LIT but was stopped after
several minutes with Runtime CPU GoogleTest shards still running. No
full-suite pass is claimed; the completed scoped results are listed above.

### W0(d) public buffer-copy and readback oracle (VM)

The 2026-11-18 follow-up adds opt-in resource-data tests to the LLVM-owned
`windows-adapter-probe` runner. The previous queue/fence test proves ordering
of a signal, not that any buffer data traverses a command list. The new
oracle provides that reference behavior for W1(a)'s future owned resource
path. It does not import the separate KMT control's allocations or assume
that a runtime callback accepts a KMT device/allocation handle.

The two new CLI modes are:

- `--warp-buffer-copy`: enumerate WARP, require vendor/device/software
  identity, create a device and require its adapter LUID to match.
- `--software-buffer-copy DLL`: explicitly load the requested software
  module, require WARP identity and matching device LUID, then also require
  the loaded canonical `d3d10warp.dll` handle to equal the requested module.

Both use only public D3D12 calls: create a 64 KiB default heap and placed
buffer, a 128 KiB committed upload buffer and a 64 KiB committed readback
buffer. Initialize the upload buffer's two halves with different,
offset-dependent byte patterns, including high-offset bits rather than a
pattern repeating every 256 bytes. Record three non-overlapping copies
into the placed buffer, transition it from `COPY_DEST` to `COPY_SOURCE`,
and copy its entire contents to readback:

| Region | Destination offset | Upload offset | Bytes |
|---|---|---|---|
| Prefix baseline | 0 | 0 | 257 |
| Patch | 257 | 65536 + 113 | 60013 |
| Tail baseline | 60270 | 60270 | 5266 |

The copy queue executes the closed copy list, signals a fence and waits
at most 10000 ms. Only after completion does the probe map readback and
compare **all 65,536 bytes** against the CPU oracle, including both guards
and patch boundaries. Map read/write ranges are explicit. Successful runs
release resources, heap, allocator/list, queue, fence/event and device.
Fence/event creation and completion-event registration precede submission.
If submitted work's completion cannot be established, work resources,
queue/device and synchronization objects are retained until process exit
rather than released while work may still reference them. Failed operations
and validation mismatches return failure; no device-loss recovery is claimed.
The failure-retention policy is not a pending-work fault-injection test.

`ExpectBufferCopy.cmake` requires exit zero **and** the exact full-coverage
completion marker. A successful old queue-only test, load failure or
incomplete copy cannot satisfy that assertion. Nine CPU-only fixtures test
valid data, wrong length, a missing mapping, corruption in the prefix,
first/last patch bytes, first tail byte and final buffer byte, plus fixed
pattern values independent of the checker. They are data-oracle controls,
not mocks of D3D12 failure behavior.

Validation uses Windows 11 Enterprise build 26300 ARM64, MSVC 19.44.35230.0
and SDK/WDK 10.0.26100.0:

| Configuration | LIT outcome |
|---|---|
| x64 inbox runtime 10.0.26100.9818 | 15/15, repeated three times |
| Native ARM64 inbox runtime 10.0.26100.9818 | 15/15, repeated three times |
| Native ARM64 Agility 619 core 1.619.5.0.20260730.3 | 15/15, repeated three times |
| Shared-runner x64 six-DDI negotiation regression | 16/16 |

Each 15-test suite contains the four original adapter controls, the two
real buffer-copy paths and nine CPU fixtures. Agility runs reported the
application-local `AgilitySDK\D3D12Core.dll`; inbox runs reported the system
core, and all reported system WARP. The six-DDI regression covers
0010/0022/0070/0071/0072/0110, expected 0070/0071 rejection, wrong-stage
controls and disabled-paging controls. These results do not replace the
earlier 29-version matrix or imply that its unexplained rejection is fixed.

Use the existing standalone configure instructions and matching developer
environment/Python with LIT timeout support, then run:

```powershell
cmake --build $build --target check-feme-windows-probes --parallel 2
& "$build\feme-windows-adapter-probe.exe" --warp-buffer-copy
& "$build\feme-windows-adapter-probe.exe" --software-buffer-copy `
  "$env:SystemRoot\System32\d3d10warp.dll"
```

For Agility, configure with the existing matching-architecture
`FEME_PROBE_AGILITY_CORE` and `FEME_PROBE_AGILITY_VERSION=619` options.
No new shader compiler, binary fixture, private WARP ABI, installed driver
or system change is required. W0(g) still needs an owned runtime/DDI
resource lifecycle and a real FeMe device; this is reference-WARP coverage,
not a FeMe pass or closure of W0(d)'s owned-device provenance gate.

### W0(d) legacy compute dispatch/readback oracle (VM, 2026-11-20)

The reference adapter probe now executes the original
[`fxc-legacy-compute.hlsl`](../test/Translate/DXBC/fxc-legacy-compute.hlsl)
through stock D3D12, not a private WARP interface. Its public entry paths are:

- `--warp-compute-shader SHADER {0|7}`: enumerate and identity-check WARP.
- `--software-compute-shader DLL SHADER {0|7}`: select the requested
  software module and check WARP identity and loaded-module handle identity.

Both paths create a compute PSO with a root raw-UAV descriptor at `u3`,
using space 0 for `cs_5_0` and space 7 for `cs_5_1`. A 64 KiB placed UAV
buffer is initialized through an upload buffer, transitioned for compute,
dispatched as 32 groups of eight threads, transitioned for copy and copied
to readback. Fence completion precedes mapping and verification.
The independent scalar expectation is
`(index * 17 + 23) ^ (index >> 3)` for 256 little-endian uints; all
64,512 remaining bytes must retain the baseline pattern. The wrapper
requires exit zero and the exact full-coverage completion marker.

Nine CPU fixtures cover valid output, short/oversized and missing data,
first/last result corruption, first/last guard corruption, an untouched
buffer representing no dispatch, and independently anchored pattern values.
Missing shader paths and invalid register spaces fail explicitly.
Submitted resources are retained until process exit if completion or
synchronization teardown fails, following the buffer-copy probe's policy;
this is not device-loss recovery or failure-retention fault injection.

#### DXIL admission findings and public validation

The real FXC DXBC inputs executed first, but all four translated DXIL cases
initially failed `CreateComputePipelineState` with `0x80070057`. The public
SDK `IDxcValidator` exposed two serialization defects, fixed rather than
reclassified as expected failures:

1. FeMe's private `!feme.signature` reflection record leaked into DXIL.
   The validator rejected metadata not used by DXIL. The shared target
   backend now removes this record only for DXIL serialization; other
   targets retain their signature/reflection behavior.
2. LLVM selected the PSV ABI from the validator version only for populated
   graphics signatures. Empty-signature compute shaders instead emitted
   PSV v3 with a 52-byte runtime-info structure despite declaring validator
   1.0, which requires PSV v0's 24-byte structure. PSV version selection
   now applies independently of signatures. Portable LIT coverage checks
   version boundaries through 1.8 and the missing/disabled-version defaults;
   existing validator-1.7 compute fixtures now assert PSV v2.

After these fixes, the SDK validator accepts the shader module. **Bare
FeMe export still fails runtime PSO admission.** The new standalone
`feme-dxil-validator SDK-DLL-DIRECTORY INPUT [OUTPUT]` diagnostic uses the
public SDK factories and validation API. When output is requested, it uses
`DxcValidatorFlags_InPlaceEdit`, requires successful operation status and
writes the returned validated/stamped container. That container executes
correctly on reference WARP. This is public shader validation, not driver
signing, a fabricated checksum, disabled validation or an installation step.
The diagnostic prints requested/loaded SDK module paths and validation
status, checks input/output sizes and writes, and releases COM objects
before unloading the SDK libraries.

The opt-in LIT workflow compiles HLSL with FXC, exports with the explicitly
selected FeMe executable, validates/stamps DXIL with the matching-architecture
SDK DLLs, then demands byte-exact dispatch/readback. It does not silently
substitute the original DXBC for translated DXIL. Separate negative controls
require wrong-root-space DXBC and unvalidated DXIL to fail at PSO creation.
Validator argument, missing-module, missing-input and malformed-input
controls also run through LIT.

#### Measured configurations and reproduction

Windows 11 Enterprise ARM64 build 26300, MSVC 19.44.35230.0 and
SDK/WDK 10.0.26100.0 were used. The selected SDK `dxcompiler.dll` and
`dxil.dll` report file version **1.9.2602.17**.

| Configuration | LIT outcome |
|---|---|
| Native ARM64 inbox core 10.0.26100.9818 | 40/40 |
| Emulated x64 inbox core 10.0.26100.9818 | 40/40 |
| Native ARM64 Agility 619 core 1.619.5.0.20260730.3 | 40/40 |
| Default native ARM64 configuration, no optional shader tools | 28/28 |
| Related LLVM PSV/container, FeMe DXIL/DXBC and backend regressions | 289 passed, 1 Unsupported |

Each 40-case matrix includes eight genuine compute successes:
two legacy profiles, DXBC/validated-DXIL input and both public adapter
entry paths. It also includes the prior 15 adapter/buffer-copy controls,
nine compute CPU fixtures, two input negatives, four validator negatives
and two PSO-rejection controls. Agility reports the application-local
`AgilitySDK\D3D12Core.dll`; inbox reports the system core. All select
Microsoft WARP, not the owned rejection shim.
The 28-case default does **not** run optional shader-dispatch coverage.
Without FXC on `PATH`, the two portable focused compiler tests pass and
the two real-FXC import/export tests are explicitly Unsupported.

Starting from the existing standalone configuration and matching developer
environment/Python with LIT timeout support:

```powershell
$sdkTools = "C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\arm64"
cmake -S feme\utils\windows-adapter-probe -B $build `
  "-DFEME_PROBE_FXC=$sdkTools\fxc.exe" `
  "-DFEME_PROBE_FEME=$PWD\build-rel\bin\feme.exe" `
  "-DFEME_PROBE_DXIL_VALIDATOR_DIR=$sdkTools"
cmake --build $build --target check-feme-windows-probes --parallel 2
```

Use SDK `x64` tools for an x64 probe build. Agility additionally needs the
existing matching-architecture core/version options. Supplying FeMe
requires FXC or DXC and a validator directory containing both SDK DLLs; bad
configuration fails explicitly. No shader fixture binaries are committed.

This is a scoped W0(c)/W0(d) reference oracle and W1(b) compiler/runtime
admission result. It does not close full legacy compatibility, descriptor
array/non-uniform binding coverage or graphics-stage execution. Owned
`CreateDevice` remains deliberately `E_NOTIMPL`; W0(g)/W1(a)'s owned
device/resource and shader-DDI/PSO integration remain open. A FeMe-translated
shader running on Microsoft WARP is not an owned FeMe D3D12 device pass.

### W1(b) grouped SM6 compute oracle (VM, 2026-11-20)

The compute probe now also accepts an optional `linear|grouped` workload
argument on both public shader modes; omission preserves the original
linear dispatch and completion marker. Unknown workloads fail explicitly.
The original
[`feme-dxc-grouped-compute.hlsl`](../test/Tools/feme/feme-dxc-grouped-compute.hlsl)
uses real DXC `cs_6_0` output and the same raw UAV `u3`, in spaces 0 and 7.
This checkpoint measured the SM6 path only; the
[legacy grouped follow-up](#w1b-legacy-grouped-compute-follow-up-vm-2026-11-20)
below records the later DXBC groupshared/synchronization result.

The grouped workload dispatches `(2,2,2)` groups of `(8,4,2)` threads,
giving a `(16,8,4)` dispatch-ID grid and 512 distinct output words. It
initializes 64 groupshared uints per group, synchronizes, reads the thread
at flattened local index `local ^ 32`, synchronizes before reusing that
storage, writes the neighbor value plus `101 * group`, synchronizes
again and reads `local ^ 1` for output. The middle barrier protects reads
from concurrent overwrites; this is not merely three redundant fences.

The scalar checker independently reconstructs group/local indices from
each output's 3-D coordinates. With flattened group `g`, local index `l`
and `p = 64*g + (l ^ 33)`, the result must be
`((p*17 + 23) ^ (p >> 3)) + 101*g`. Every byte outside the first 2,048
must retain the baseline pattern: **63,488 guard bytes** are checked.
The strict wrapper also requires the exact grouped-dimensions marker.
Nine additional CPU fixtures cover the grouped oracle's size, mapping,
result/guard corruption and no-dispatch controls, with independent anchors
including results 0, 8, 16, 128 and 511. These are data-oracle tests, not
device-failure injection.

#### Modern-bitcode metadata admission fix

Direct DXC shaders executed correctly, but all four FeMe-re-emitted
grouped cases initially failed SDK validation with
`All metadata must be used by dxil`, naming a `!guid` node.
LLVM's bitcode reader upgrades older bitcode by attaching modern GUID
metadata to definitions for linking/cloning. LLVM DXIL preparation now
removes those attachments from global objects before frozen DXIL emission,
without discarding other metadata or changing non-DXIL targets. The portable
[`strip-guid-metadata.ll`](../../llvm/test/CodeGen/DirectX/strip-guid-metadata.ll)
regression failed before the fix and now verifies GUID removal from both
a function and a global, while retaining the function's debug scope/location.

The HLSL compiler regression compiles both spaces, re-emits through FeMe,
re-imports/verifies the actual payload, and checks shared-memory accesses,
three ordered barriers, group/flattened IDs, bindings and dimensions.
It uses `system-dxc-dxil`/`%dxil_dxc`, independently of the existing
SPIR-V-capability-gated `system-dxc` feature. Without DXC the HLSL test is
Unsupported, not a pass; the GUID regression remains portable.

#### Validation and reproduction

The same VM, compiler, SDK and runtime versions as the preceding oracle
were used. All automated coverage runs through LIT, not CTest.

| Configuration | LIT outcome |
|---|---|
| Native ARM64 inbox, FXC/DXC/FeMe enabled | 59/59 |
| Emulated x64 inbox, FXC/DXC/FeMe enabled | 59/59 |
| Native ARM64 Agility 619, FXC/DXC/FeMe enabled | 59/59 |
| Native ARM64 DXC/FeMe enabled, no FXC | 49/49 |
| Default native ARM64, no optional shader tools | 39/39 |
| Targeted LLVM DXIL preparation and FeMe export/raising regressions | 59/59 |

The full matrices retain the preceding 40 cases and add eight actual grouped
dispatch successes (two spaces, direct-DXC/validated-FeMe input and both
adapter paths), nine CPU controls and two invalid-workload controls.
The default matrix runs no optional shader dispatches. SDK validation and
runtime module paths remain visible in the workflow diagnostics.

Enable grouped coverage alongside the existing configuration:

```powershell
cmake -S feme\utils\windows-adapter-probe -B $build `
  "-DFEME_PROBE_DXC=$sdkTools\dxc.exe"
cmake --build $build --target check-feme-windows-probes --parallel 2
```

DXC can be supplied without FXC. FeMe re-emission still requires the explicit
FeMe executable and matching-architecture SDK validator directory; omitting
FeMe runs only direct-DXC reference cases. The owned device is unchanged.
This measures a 64-thread grouped workload, not an exact wave size or
partial-wave policy. Broader barriers, repeated execution, concurrent owned
PSO/context lifetimes remain open.

### W1(b) legacy grouped compute follow-up (VM, 2026-11-20)

The same original grouped HLSL now runs through real SDK FXC `cs_5_0`
and `cs_5_1`, both as original DXBC and as SDK-validated/stamped FeMe DXIL.
The SM5.0 profile uses `u3` in space 0; SM5.1 uses space 7. Each profile
and input kind runs through default WARP and explicit software-reference
entry paths. These eight additional cases preserve all preceding checks:
512 scalar results, all 2,048 output bytes, all 63,488 guard bytes and
strict dispatch/copy/fence/readback completion.

DXBC translation now declares raw/structured shared regions as aligned
32-bit arrays in address space 3, without resource handles. It preserves
structured strides, byte offsets, load masks, view/source swizzles and
float/integer bit patterns. Shared modules carry DXIL's data layout before
optimization so GEP indices stay 32-bit. Duplicate regions, a combined
allocation above 32 KiB, undeclared/mismatched accesses, invalid registers
or stages, statically misaligned offsets, invalid store masks and mapping
feedback produce explicit diagnostics.
The shared DXIL raiser also reconstructs scalar i32/f32 bitcasts needed
when typeless shared words feed floating-point arithmetic.
The portable mixed-region export passes public SDK `IDxcValidator`
validation (`S_OK`), including both directions of bit reinterpretation.

All eleven nonempty, nonconflicting DXBC synchronization combinations
translate to the exact DXIL barrier bits. Standard HLSL barrier modes,
including the oracle's group-memory/thread synchronization mode 9, use
existing raising/lowering. The remaining thread-only/group-UAV modes
(1, 4, 5, 12, 13) are not yet raised for export or CPU execution; DXIL
export reports unsupported unraised operations instead of reaching the
backend assertion. No stronger fence or CPU synchronization semantics are
silently substituted.

The new portable LIT tests cover raw/structured regions, nonzero byte
offsets and 20-byte strides, swizzles, load/store masks, bit reinterpretation,
the exact 32-KiB boundary, diagnostics and all eleven synchronization modes.
[`feme-fxc-grouped-compute.test`](../test/Tools/feme/feme-fxc-grouped-compute.test)
checks actual SM5.0/5.1 import/export, shared storage, all three barriers,
register spaces and `(8,4,2)` thread dimensions. The existing DXC fixture's
separate register-space and thread-dimension checks are restored.

Measured LIT outcomes:

| Configuration | LIT outcome |
|---|---|
| Native ARM64 inbox, FXC/DXC/FeMe enabled | 67/67 |
| Emulated x64 inbox, FXC/DXC/FeMe enabled | 67/67 |
| Native ARM64 Agility 619, FXC/DXC/FeMe enabled | 67/67 |
| Native ARM64 FXC/FeMe enabled, no DXC | 59/59 |
| Native ARM64 FXC only, no FeMe/DXC/validator directory | 48/48 |
| Default native ARM64, no optional shader tools | 39/39 |
| FeMe DXBC import/translation, DXIL transforms and CLI regressions | 199/199 |

With SDK FXC/DXC directories removed from `PATH`, all four new portable
tests pass and the two real-compiler grouped fixtures are **Unsupported**,
not counted as passes. Reconfiguration removes stale optional LIT cases.

The existing opt-in FXC/FeMe configuration automatically includes the
legacy grouped cases; no additional test runner or CTest registration is
needed. This is still reference-WARP execution, not an owned FeMe device
pass. W1(b), full legacy-stage coverage, actual wave policy, partial waves,
repeated execution and concurrent owned PSO/context lifetimes stay open.
Owned `CreateDevice` remains deliberately `E_NOTIMPL`.

### W1(b) partial-wave policy and repeated compute oracle (VM, 2026-11-20)

The new original
[`feme-dxc-partial-wave-compute.hlsl`](../test/Tools/feme/feme-dxc-partial-wave-compute.hlsl)
executes SM6.0 compute with **30 threads per group**, `(5,3,2)`, across
`(3,2,1)` groups. Each of its 180 threads writes an eight-word record:
a deterministic shared-memory neighbor value after a group barrier, the
flattened 3-D dispatch ID, wave size/lane index, first active lane's local
index, active count, sum of local indices plus one, and first lane's group.
The fixture uses eight scalar raw-buffer stores per record; it does not
add multi-component raw-store import support.

[`PartialWaveValidation.h`](../utils/windows-adapter-probe/PartialWaveValidation.h)
checks all 5,760 payload bytes and all **59,776 guard bytes**. Scalar
values and dispatch IDs are independently reconstructed. Wave membership
is grouped by reported first-local identity within each thread group,
not an assumed correspondence between local thread index and lane index.
It checks unique in-range lanes, consistent sizes/active counts/reductions,
complete membership, the first member's lowest active lane index, and
group isolation. Sizes must be powers of two in the public 4--128 range
and inside the queried runtime bounds. Thirty threads cannot fill an
integer number of such waves, so each group must contain a partial wave.
The public [WaveGetLaneCount contract](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/wavegetlanecount)
counts inactive lanes too; active count is measured separately.

The probe queries `D3D12_FEATURE_D3D12_OPTIONS1` and rejects unsupported or
invalid wave bounds. Each partial-wave test reuses one device, queue, PSO,
root signature, heap and upload/default/readback buffers for **three
completed dispatches**. It resets the allocator and command list only
after completion. Every iteration copies the baseline into the output
buffer before dispatch, preventing stale shader output from validating a
missing dispatch. The default buffer's next transition accounts for
[decay to COMMON after batch completion](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12).
All records and guards are validated after every iteration, and the
wrapper requires all three completion markers. Existing linear/grouped
workloads retain single-dispatch behavior. Submitted-failure retention
is unchanged. The wait helper still creates a separate fence per
iteration; this is not monotonic reuse of one fence.

#### DXIL admission and independent controls

The real shader initially exposed a missing import mapping for
`dx.op.waveReadLaneFirst` (opcode 118). The table-driven raiser now maps
it to `llvm.dx.wave.readlane.first`, reusing existing export/lowering.
[`dxil-raise-wave-read-first.ll`](../test/Transforms/DXIL/dxil-raise-wave-read-first.ll)
checks i16/i32/i64 and f16/f32/f64 raising and LLVM verification without
DXC. The HLSL regression checks both register spaces, re-export/re-import,
wave operations, shared storage, barrier, bindings and thread dimensions.
Re-emitted runtime inputs require successful public SDK validation.

The standalone LIT matrix adds 24 CPU fixture scenarios and eight
reference dispatch cases: spaces 0/7, original DXC/validated FeMe DXIL,
and `EnumWarpAdapter`/explicit software paths. Synthetic success data
covers wave sizes 4, 8, 16, 32, 64 and 128, both direct and permuted
local/lane mappings, and partial waves whose first active lane is not
lane zero. Controls reject bad readback size/null data, scalar results,
IDs, wave ranges/consistency, duplicate lanes, missing/wrong first members,
active counts, reductions, group markers, guard corruption, untouched
baseline output and unsupported/incompatible runtime policies.

#### Measured results and reproduction

The inbox D3D12/core/WARP files are `10.0.26100.9818`; DXC is
`1.9.0.5399`, SDK FXC/validator files come from `10.0.26100.0`, and
Agility is the existing ARM64 619 core `1.619.5.0.20260730.3`.
Diagnostics verify the inbox module paths and application-local Agility
core path. All three shader-enabled configurations report `WaveOps=1`, min/max
**4/4**, and observes four-lane waves. Each iteration reconstructs
**48 waves, six partial**, including one two-active-lane tail per group.
These measurements are reference-runtime facts, not a selected owned
FeMe wave policy.

| Configuration | LIT outcome |
|---|---|
| Native ARM64 inbox, FXC/DXC/FeMe enabled | 99/99 |
| Emulated x64 inbox, FXC/DXC/FeMe enabled | 99/99 |
| Native ARM64 Agility 619, FXC/DXC/FeMe enabled | 99/99 |
| Default native ARM64, no optional shader tools | 63/63 |
| DXIL transforms and FeMe CLI regressions | 52 passed, 2 unsupported |
| Complete rebuilt FeMe suite | 3,996 passed, 15 skipped, 13 unsupported; zero failures; 69.29 s |

Reconfiguring the full native matrix without optional tools removes its
stale shader tests. All automated tests use LIT, including the CPU
fixtures; no CTest registration is present. Existing DXC/FeMe probe
configuration automatically includes these partial-wave tests.

For direct reproduction with a built probe and a compiled/validated shader:

```powershell
& "$build\feme-windows-adapter-probe.exe" --warp-compute-shader `
  $shader 7 partial
& "$build\feme-windows-adapter-probe.exe" --software-compute-shader `
  "$env:SystemRoot\System32\d3d10warp.dll" $shader 7 partial
```

The Vulkan ICD and all FeMe LIT prerequisites were rebuilt. Loader/graphics
smoke, Vulkan unit tests and inventory-generator regressions pass in the
complete suite. The capability-manifest gate also reproduces both
committed tables using their pinned Vulkan-Docs registry `f84d432d5b89`.
No Vulkan advertisement changes are made. No real CTS run is claimed:
this environment has no `deqp-vk` binary/checkout at the documented path.
See [the scoped regression note](VulkanCTSReport.md#w1b-reference-partial-wave-oracle-regression-scope-2026-11-20).

W1(b) and owned W0(g) execution remain open: owned `CreateDevice` is still
deliberately `E_NOTIMPL`. This does not establish requested `[WaveSize]`
support, owned PSO compilation/context/code concurrency, owned resource
allocation, or all-stage D3D12 compatibility.

### W1(b) FeMe CPU partial-wave execution (VM, 2026-11-20)

The preceding partial-wave reference shader now executes through FeMe's
own DXIL import, CPU compiler and `feme-run` executor. Original DXC
SM6.0 input and FeMe-re-emitted DXIL are each tested at widths
**4, 8, 16 and 32**, in register spaces **0 and 7**: sixteen CPU dispatch
cases using the same `(5,3,2)` threads and `(3,2,1)` groups as WARP.
This is actual FeMe CPU execution, not a reference-only validator result,
but it is still an internal CLI path rather than an owned D3D12 device.

[`ExpectFeMePartialWave.cmake`](../utils/windows-adapter-probe/ExpectFeMePartialWave.cmake)
compiles the original shader, optionally re-emits DXIL, generates a heap
initialized with the same 64 KiB baseline, executes the CPU dispatch and
passes the complete binding dump to the existing strict
[`PartialWaveValidation.h`](../utils/windows-adapter-probe/PartialWaveValidation.h)
oracle. Each run checks all 180 eight-word records and all 59,776 guard
bytes. Scalar shared-memory/3-D-ID results have the same expectations as
WARP; wave-dependent fields are checked against the requested CPU width,
not forced to match WARP's measured four-lane policy.

| CPU width | Observed waves per dispatch | Partial waves per dispatch |
|---|---|---|
| 4 | 48 | 6 |
| 8 | 24 | 6 |
| 16 | 12 | 6 |
| 32 | 6 | 6 |

The completion wrapper requires these exact counts as well as the register
space, 180 records and 59,776 guard bytes. CPU widths 64/128 remain covered
by synthetic validator fixtures, not by this bounded real-execution matrix.
These CLI width selections are not HLSL `[WaveSize]` attribute support or
advertised owned-D3D capabilities.

#### First-active-lane CPU support

The initial real CPU pilot failed with `unsupported divergent call to
'llvm.dx.wave.readlane.first.i32'`. The DXIL importer already raised
opcode 118, but the CPU pipeline did not classify or lower its dedicated
intrinsic. It now classifies the result as wave-uniform, represents it
as `feme.cpu.wave.readfirst` with a widened value and explicit active mask,
and extracts the lowest active lane's value without inventing a lane-index
operand. Vector values are decomposed component-wise. Linearization
preserves the call's operands and attaches the region's divergence mask;
widening combines that with the entry mask. Empty masks clamp the
extraction index and return zero, rather than introducing poison.

Portable LIT regressions check i16/i32/i64, f16/f32/f64 and Boolean
lowering, floating-point negative-zero bit preservation, inactive poison
values, empty masks and vector widening. A real DXC divergent-region
shader checks first-active lanes 2 and 6, not a hardcoded lane zero.
The named `WaveCallsTest.ReadFirstLaneIsScalarAndHasNoLaneIndex` helper
test also runs through LIT. No separate rasterizer, Vulkan-command
translation or D3D COM implementation is added.

#### Strict interchange controls

[`BufferIO.h`](../utils/windows-adapter-probe/BufferIO.h) provides
the baseline heap writer and exact runner-dump parser. Parsing accepts one
complete `binding[space:3][0]` dump with precisely 16,384 unsigned 32-bit
words. It rejects incorrect bindings, missing separators/words, overflow,
negative/non-numeric tokens, extra output and read errors. Partial parses
cannot become zero-filled success-shaped readbacks.

Eleven additional fixture scenarios exercise successful bit-exact parsing,
incorrect headers, truncation, extra words, overflow, negative/invalid
tokens, size/null arguments, and payload/guard corruption. Four CLI
controls reject invalid spaces/widths and missing output files. These
fifteen cases run even without shader tools.

#### Validation and reproduction

The VM, SDK and reference-runtime versions are unchanged from the
preceding measurement. All automated testing uses LIT, not CTest.

| Configuration | LIT outcome |
|---|---|
| ARM64 oracle, inbox WARP, all shader tools and CPU runner enabled | 130/130 |
| x64 oracle, inbox WARP, all shader tools and CPU runner enabled | 130/130 |
| ARM64 oracle, Agility 619 WARP, all shader tools and CPU runner enabled | 130/130 |
| Default ARM64, no optional shader tools/CPU runner | 78/78 |
| Complete rebuilt FeMe suite | 4,000 passed, 15 skipped, 13 unsupported; zero failures; 75.58 s |

The FeMe compiler/CPU runner is **native ARM64 in all three matrices**.
The x64 configuration exercises an emulated x64 validator/reference
harness, not an x64 FeMe backend. Agility applies to the reference D3D12
probe, not to the CPU executor process. Reconfiguration removes stale
optional CPU/shader tests.

Enable the CPU comparison alongside the existing probe configuration:

```powershell
cmake -S feme\utils\windows-adapter-probe -B $build `
  "-DFEME_PROBE_DXC=$dxc" `
  "-DFEME_PROBE_FEME_RUN=$llvmBuild\bin\feme-run.exe"
cmake --build $build --target check-feme-windows-probes --parallel 2
```

With `FEME_PROBE_FEME` also supplied, both original and re-emitted input
cases run; without it, only original DXC CPU cases are generated. The
existing public-runtime re-emission matrix still requires its matching
SDK validator. CPU execution imports FeMe's bare re-emitted container
directly; it does not claim that this unstamped file is admitted as a PSO.
For bounded parallel validation, the same generated suite can be run
through LIT with `-j2 --timeout=30`.

The rebuilt Vulkan ICD passes the complete FeMe unit/loader/graphics
suite. Both capability tables reproduce unchanged against pinned
Vulkan-Docs registry `f84d432d5b89`; no advertisements change.
Real CTS remains unavailable and is not counted as passing coverage.
The [scoped regression note](VulkanCTSReport.md#w1b-feme-cpu-first-active-lane-regression-scope-2026-11-20)
keeps that limit separate from the passing tests.

Owned `CreateDevice` remains deliberately `E_NOTIMPL`. Owned resource
allocation, D3D12 PSO/context/code lifetime and concurrency, and owned
repeated dispatch remain open under W0(g)/W1. This milestone proves
portable compute behavior needed by that future frontend; it does not
close those device gates.

### W1(b) retained CPU dispatch and compilation-context lifetimes (VM, 2026-11-20)

The [preceding CPU comparison](#w1b-feme-cpu-partial-wave-execution-vm-2026-11-20)
now exercises retained code and resources rather than only one dispatch
per fresh process. `feme-run --repeat=N` compiles the JIT shader or loads
the AOT object once, runs N completed dispatches, and prints a complete
heap snapshot after **each** dispatch. The same executable, JIT worker
pool and buffer/image/sampler storage stay alive. The positive default
is 1, preserving existing single-dispatch output. Zero is rejected with
an explicit diagnostic before input loading. Resource contents are not
reset between iterations; `--reference` and `--object` use the same
repeat contract.

`ExpectFeMePartialWave.cmake` requests **three** dispatches in every
existing CPU case: original/re-emitted SM6 DXIL, spaces 0/7 and widths
4/8/16/32. It requires exactly three binding dumps and invokes the strict
oracle independently for every snapshot, not merely the last. Each
snapshot verifies 180 records, six partial waves, the exact
48/24/12/6 wave count for its selected width, and all 59,776 guard bytes.
The full-buffer baseline is initialized once and retained; unlike the
reference command-list probe, this CLI does not copy it again before each
dispatch.

Two stateful regression fixtures make actual replay observable:

- [`repeat-dispatch.ll`](../test/Tools/feme-run/repeat-dispatch.ll)
  increments six independent buffer words over two partial-wave groups.
  It checks three distinct full output lines and unchanged guard words,
  as well as default/explicit single-dispatch output and invalid zero
  repetition. The same fixture runs through normal JIT, scalar reference
  execution and the AOT object loader.
- [`repeat-partial-wave.test`](../test/Tools/feme-run/HLSL/repeat-partial-wave.test)
  compiles real DXC SM6.0 HLSL with seven threads in each of two groups,
  four-lane waves, group-shared storage, a group barrier, wave reduction
  and first-active-lane reads. Every iteration publishes its previous
  output into shared memory, then rotates it across full/partial waves.
  All fourteen results follow a checked three-step recurrence, with two
  guard words unchanged. The barrier separates all old-output reads from
  new writes. Skipped dispatches, stale snapshots, implicit resets and
  stale shared-memory phases cannot reproduce the expected sequence.

[`CompiledStageTest.ConcurrentCompilationAndRepeatedExecutionOutliveContexts`](../unittests/Target/CPU/CompiledStageTest.cpp)
adds a separate portable ownership test. Two independent compilation
contexts concurrently create stages at widths 4 and 8; both contexts and
their source modules are destroyed before execution. Each retained stage
then builds one prepared dispatch and reuses its arguments for three
rounds of four group invocations, concurrently with the other stage.
Per-round buffer reinitialization requires fresh stores, and both bounds
guards are checked. Errors from worker threads are captured and asserted
after joining. This tests independent contexts, not concurrent use of
one mutable LLVM context.

All tests run through **LIT**, never CTest. On the same Windows VM:

| Configuration | LIT outcome |
|---|---|
| ARM64 inbox reference/oracle + native ARM64 FeMe runner | 130/130, including 48 CPU dispatch readbacks |
| Emulated x64 inbox reference/oracle + native ARM64 FeMe runner | 130/130, including 48 CPU dispatch readbacks |
| ARM64 Agility 619 reference/oracle + native ARM64 FeMe runner | 130/130, including 48 CPU dispatch readbacks |
| Default ARM64 configuration after removing optional tools | 78/78 |
| Complete FeMe suite | 4,003 passed, 15 skipped, 13 unsupported; zero failures; 74.05 s |

The full suite discovers 4,031 tests. The three strengthened exact-output
fixtures also pass a focused rerun. Test-count changes are two new
source fixtures and one helper unit case; the existing AOT test receives
additional commands. The Windows matrix test count is unchanged because
each existing CPU case now performs three dispatches rather than one.
Reconfiguration still removes stale optional tests. LIT's standalone
per-test timeout needs `psutil`; it was installed in a task-local Python
environment after the system interpreter reported that missing dependency.

The [CPU CLI contract](FeMeCPUDesign.md#command-line) documents the option.
No shared compiler/runtime implementation, ABI or Vulkan advertisement is
changed by this follow-up; the existing ICD/graphics regression suite
passes. The [CTS scope note](VulkanCTSReport.md#w1b-retained-cpu-execution-regression-scope-2026-11-20)
does not claim external CTS coverage.

This remains internal portable-executor evidence. The x64 matrix does
not exercise an x64 FeMe backend, and Agility still applies only to the
reference D3D12 process. Owned `CreateDevice` is unchanged at `E_NOTIMPL`.
Real D3D12 PSO compilation/context lifetime, teardown with pending work,
resource retention across recorded commands, command-list replay and
fence semantics remain open under W0(g)/W1. The contexts in the unit test
are compiler contexts, not runtime-owned D3D12 command contexts.

### W1(b) legacy DXBC CPU execution (VM, 2026-11-20)

The [legacy shader compatibility audit](W0DirectXTestCorpusClassification.md#legacy-shader-compatibility-audit-vm-2026-11-18)
establishes the SM5.1 input obligation, but the earlier raw/grouped FXC
oracles executed only on reference WARP. They now also execute through
FeMe's own CPU compiler/executor, as **original FXC DXBC** and
**FeMe-re-emitted DXIL**. This is measured legacy compute execution, not
merely import/export success.

#### Shared import and arithmetic normalization

`feme-run` previously sent every `DXBC`-magic container to DXILImporter,
so real FXC input could not reach execution. It now shares
[`containsDXBCShader`](../include/feme/Import/DXBC/DXBCImporter.h) with
`feme::Driver`: inspect SHEX/SHDR parts, safely handle zero-part containers
and propagate malformed-container errors. Recognized legacy input goes
through DXBCImporter and DXSAToLLVMIRTranslator, followed by the same
DXIL operation/metadata raising as DXIL input. No second bytecode parser
or translation pipeline is introduced. The DXIL, SPIR-V and raised-LLVM
paths remain available.

The first real pilot then failed with `unsupported divergent call to
'llvm.dx.imad.i32'`. FXC's integer multiply-add raises to a DirectX
intrinsic that the CPU JIT did not normalize. Both the normal
[`CPU pipeline`](../lib/Target/CPU/Pipeline.cpp) and
[`scalar-reference path`](../lib/Target/CPU/CompiledStage.cpp) now run the
existing shared DXIL intrinsic-expansion pass before resource lowering
and widening. Signed/unsigned integer multiply-add becomes LLVM
`mul`/`add` without no-overflow assumptions; no alternate arithmetic
implementation is added. Context-free floating-point math expansion is
also shared with the existing non-DXIL export path. Context-dependent
wave/resource/derivative operations remain for their existing lowerings.

[`dxil-integer-mad.ll`](../test/Tools/feme-run/dxil-integer-mad.ll) checks
signed/unsigned overflow, negative operands and partial-wave guards in
normal and scalar-reference execution.
[`fxc-legacy-input.test`](../test/Tools/feme-run/HLSL/fxc-legacy-input.test)
checks real SM5.0 space0 and SM5.1 space7 inputs with three retained
dispatches and exact output lines. Importer unit coverage distinguishes
SHEX/SHDR from unrelated parts without parsing bytecode, checks malformed
input and safely declines empty/non-container input.

#### Real CPU matrix

[`ExpectFeMeLegacyCompute.cmake`](../utils/windows-adapter-probe/ExpectFeMeLegacyCompute.cmake)
compiles the existing LLVM-owned HLSL fixtures with SDK FXC `/WX` and
executes:

| Input profile/space | Workloads | Input encodings | CPU widths |
|---|---|---|---|
| SM5.0 / space0 | Raw and grouped | Original DXBC and re-emitted DXIL | 4, 8 |
| SM5.1 / space0 | Raw and grouped | Original DXBC and re-emitted DXIL | 4, 8 |
| SM5.1 / space7 | Raw and grouped | Original DXBC and re-emitted DXIL | 4, 8 |

This is **24 CPU cases**, each compiling once and validating **three**
completed dispatches with retained code/resources: 72 legacy readbacks
per full configuration. SM5.0 nonzero-space cases are not generated.
The two workload oracles are unchanged from reference WARP:

| Workload | Threads per group | Dispatch groups | Checked scalar results | Checked guard bytes |
|---|---|---|---|---|
| Raw UAV | `(8,1,1)` | `(32,1,1)` | 256 | 64,512 |
| Grouped UAV/shared memory | `(8,4,2)` | `(2,2,2)` | 512 | 63,488 |

The grouped shader has three group barriers, cross-wave shared-memory
exchange and flattened 3-D dispatch IDs. Every snapshot is a complete
65,536-byte binding dump, parsed and compared byte-for-byte with the
scalar expectations; validating only the last dispatch or only the
payload prefix is insufficient.

The former wave-only interchange is extracted as
[`BufferIO.h`](../utils/windows-adapter-probe/BufferIO.h), retaining its
exact register3/space0-or-7, unsigned-word, size, overflow and trailing-data
checks. Partial-wave fixtures continue to exercise all protocol-negative
controls. Raw/grouped validators reuse it rather than introducing a
second parser.
[`ValidateFeMeBufferOutput.cmake`](../utils/windows-adapter-probe/ValidateFeMeBufferOutput.cmake)
shares the exact-three-dumps/per-snapshot completion gate with the SM6
partial-wave matrix. Four new CLI controls reject invalid heap/output
spaces, an unknown workload and a missing output file; all existing
payload/guard-corruption controls remain passing.

#### Validation and reproduction

The reference runtimes and SDK FXC/validator versions remain those of the
preceding VM measurements. The native ARM64 FeMe compiler/runner is used
in **all** configurations; the x64 case exercises an emulated x64 oracle,
FXC and reference runtime, not an x64 FeMe CPU backend. Agility changes
the reference D3D12 process, not the CPU executor.

| Configuration | LIT outcome |
|---|---|
| Native ARM64 inbox, all shader tools | 158/158 |
| Emulated x64 inbox oracle/reference, all shader tools | 158/158 |
| Native ARM64 Agility 619, all shader tools | 158/158 |
| Native ARM64 FXC + CPU runner only, no DXC/exporter/validator | 103/103 |
| Native ARM64 default, no optional shader tools/runner | 82/82 |
| Complete rebuilt FeMe suite, native SDK FXC on PATH | 4,010 passed, 15 skipped, 10 unsupported; zero failures; 74.44 s |

The complete suite discovers 4,035 tests. Four new tests account for
two detection unit cases and two execution fixtures; explicitly enabling
FXC also makes three previously Unsupported legacy source tests pass.
Those infrastructure-dependent counts are not new conformance claims.
The rebuilt Vulkan ICD and existing unit/real-loader/graphics coverage
pass. The pinned Vulkan-Docs `f84d432d5b89` capability check runs through
LIT and reproduces both inventory tables unchanged. No advertisements
change, and no external CTS result is claimed; see the
[regression scope](VulkanCTSReport.md#w1b-legacy-dxbc-cpu-regression-scope-2026-11-20).

FXC-only CPU execution no longer requires DXC. From the LLVM checkout:

```powershell
cmake -S feme\utils\windows-adapter-probe -B $build `
  "-DFEME_PROBE_FXC=$fxc" `
  "-DFEME_PROBE_FEME_RUN=$llvmBuild\bin\feme-run.exe"
cmake --build $build --target check-feme-windows-probes --parallel 2
```

Adding `FEME_PROBE_FEME` enables re-emitted CPU cases alongside the existing
reference export matrix, which still requires its matching SDK validator.
The CPU imports bare re-emitted DXIL internally; this does not claim stock
runtime PSO admission without SDK validation. Optional-test removal was
verified by reconfiguring through FXC-only and default matrices. Every
automated result above is **LIT**, not CTest.

Owned `CreateDevice` remains `E_NOTIMPL`, and no runtime-owned allocation,
PSO/device, command-list or fence implementation is added. This bounds
W0(c)'s legacy progress to the two named compute workloads: other bindings,
CBVs, graphics stages and the wider legacy instruction corpus still need
coverage. W0(c)/W0(g)/W1 remain open.

### W0(g) public GPU VA reservation boundary (VM)

The 2026-11-18 follow-up tests a different public runtime-owned callback
boundary, not another separate-device allocation. The default-off
`FEME_PROBE_GPU_VA` variant calls
`pKTCallbacks->pfnReserveGpuVirtualAddressCb(hRTDevice.handle, ...)`
inside owned `CreateDevice`, requesting 65,536 bytes of **unmapped address
space**, not memory. It uses zero `hAdapter` so the runtime supplies its own
kernel adapter handle, zero base/minimum/maximum addresses so VidMm chooses
the range, and zero reserved fields. It neither supplies an obsolete paging
queue handle nor interprets a GPU address as a CPU pointer.

The public
[reserve callback](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_reservegpuvirtualaddresscb),
[reservation structure](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dukmdt/ns-d3dukmdt-d3dddi_reservegpuvirtualaddress)
and
[free callback](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_freegpuvirtualaddresscb)
define the experiment. Only exact `S_OK` establishes reservation ownership.
A nonzero returned address is checked for 64 KiB alignment and range
overflow, then freed with the same size, including malformed successful
outputs. A failed reservation is never freed; its raw address/result are
retained in telemetry. Callback exceptions, non-`S_OK` success statuses,
missing outputs and failed cleanup cannot satisfy the success gate.

**Measured result: reservation is rejected, not a working reserve/free
lifecycle.** With SDK/WDK 10.0.26100.0 on the existing Windows 11 ARM64 VM,
all three configurations below returned `E_INVALIDARG` (`0x80070057`) at
DDIs 0010, 0022, 0072 and 0110:

| Runtime configuration | Reserve result | Address / free |
|---|---|---|
| x64 inbox, emulated on ARM64 | `E_INVALIDARG` | Zero / not attempted |
| Native ARM64 inbox | `E_INVALIDARG` | Zero / not attempted |
| Native ARM64 Agility 619 | `E_INVALIDARG` | Zero / not attempted |

The entry counters are `Open=1 Size=1 Versions=2 Caps=1 Optional=0 Fill=0
Create=1 Close=1 Destroy=0`; negotiated DDI and owned-module identity still
match exactly. The callback returns normally without an exception. Its
failure propagates to `D3D12CreateDevice`, rather than being replaced with
the usual `E_NOTIMPL`. DDIs 0070/0071 still reject before `CreateDevice` and
never attempt this probe. Agility's recorded core path is executable-local
`AgilitySDK\D3D12Core.dll`; no reference forwarding module is loaded.

A separate, one-off native public KMT diagnostic opened the same asserted
WARP LUID (`00000000:0000875d`) through `D3DKMTOpenAdapterFromLuid`.
`D3DKMTQueryAdapterInfo(KMTQAITYPE_WDDM_2_0_CAPS)` returned exact success
and `Value=0x5`, `GpuMmuSupported=0`, `IoMmuSupported=1`.
`D3DKMTReserveGpuVirtualAddress` with that adapter, size 65,536 and otherwise
zero inputs returned `STATUS_INVALID_PARAMETER` (`0xc000000d`), address
zero; adapter close succeeded. This diagnostic is not an automated control
or a runtime-device bridge. The public
[GpuMmu and IoMmu models](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-virtual-memory-in-wddm-2-0)
distinguish separate GPU page-table management from shared CPU address
space. These observations support investigating the selected WARP
CPU-memory contract rather than assuming GpuMmu reservations are a
prerequisite. They do not prove the exact internal cause of rejection or
that a public runtime-owned allocation path is impossible.

The runner has two deliberately different strict expectations:

- `--expect-gpu-va` requires exact successful reserve/free, a valid range
  and the usual deliberate `E_NOTIMPL` device result. It **fails** on every
  measured configuration above.
- `--expect-gpu-va-rejected` requires enabled/attempted/returned reservation,
  exact `E_INVALIDARG`, zero address, no free attempt and no exception,
  alongside exact device-result, negotiation, module and cleanup checks.
  This is a negative boundary measurement, not a resource pass.

`FEME_PROBE_GPU_VA_EXPECT_INVALIDARG=ON` explicitly selects the latter
expectation in the matrix; it is not an automatic fallback. It requires
`FEME_PROBE_GPU_VA=ON`. GPU VA and paging-queue probes are mutually
exclusive, and both require an explicit DDI matrix.

LIT validation, Debug assertions, disabled PCH and `/W4 /WX`:

- The six-DDI exact-rejection matrix passed 20/20 on each of x64 inbox,
  native inbox and native Agility, each repeated three times. These counts
  include wrong-stage, disabled-paging and wrong-GPU-VA-outcome controls;
  they do not represent successful reservations.
- Native and x64 bootstrap suites each passed 31/31: the direct adapter
  regression, 14 existing paging fixtures and 16 new GPU VA fixtures.
  New fixtures cover reserve/free success and failure, missing
  device/table/callbacks, zero/misaligned/overflowing addresses, exceptions,
  unexpected positive statuses, and `E_INVALIDARG` with zero or invalid
  nonzero output. Successful reservation/free remains mock-only evidence.
- Reconfiguration to default-off passed 24/24 x64 negotiation/disabled
  controls; switching to paging passed 20/20, without stale GPU VA tests.
- All 15 native Agility reference-WARP/buffer-copy controls still pass.

To reproduce the negative boundary matrix, use the matching developer
environment and Python with LIT timeout support, as above:

```powershell
$repo = 'C:\Users\cbieneman\dev\llvm-project\feme'
$build = 'C:\Users\cbieneman\dev\warp-gpu-va-probe'
$versions = @('0010', '0022', '0070', '0071', '0072', '0110')
$ddi = ($versions | ForEach-Object { "D3D12DDI_SUPPORTED_$_" }) -join ';'
cmake -S "$repo\utils\windows-warp-interposition" -B $build -G Ninja `
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=cl.exe `
  -DCMAKE_SYSTEM_VERSION=10.0.26100.0 `
  "-DCMAKE_CXX_FLAGS_DEBUG=/Z7 /Ob0 /Od /RTC1" `
  -DFEME_PROBE_DDI_MATRIX_ONLY=ON -DFEME_PROBE_GPU_VA=ON `
  -DFEME_PROBE_GPU_VA_EXPECT_INVALIDARG=ON `
  "-DFEME_PROBE_DDI_VERSIONS=$ddi" `
  "-DFEME_PROBE_DDI_EXPECT_UNSUPPORTED=D3D12DDI_SUPPORTED_0070;D3D12DDI_SUPPORTED_0071"
cmake --build $build --target check-feme-windows-probes --parallel 2
```

For the measured native Agility matrix, use a separate native build and
add `-DCMAKE_CXX_FLAGS=/DFEME_PROBE_AGILITY_VERSION=619` when configuring.
Build the executables first, then stage the matching ARM64 core before
running LIT:

```powershell
cmake --build $build --parallel 2
foreach ($version in $versions) {
  $dir = "$build\pinned-version-custom-$version\AgilitySDK"
  New-Item -ItemType Directory -Force $dir | Out-Null
  Copy-Item C:\Users\cbieneman\dev\llvm-project\build-rel\bin\D3D12\D3D12Core.dll $dir
}
cmake --build $build --target check-feme-windows-probes --parallel 2
```

Keep W0(g) open: no real owned device, runtime-owned allocation,
residency or mapped-resource lifecycle follows from this rejection.
No private WARP ABI, system binary replacement or kernel-driver change
was used.

### W0(g) runtime-owned monitored-fence CPU lifecycle (VM)

The next 2026-11-18 follow-up proves an independent synchronization service
through the runtime-owned KT device callbacks, without creating a separate
KMT device, submitting GPU commands or supplying private WARP data.
It does not bypass the unresolved allocation contract. In particular, the
public [IoMmu model](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iommu-model)
still requires the UMD to allocate through VidMm for residency, resource
sharing and primary-surface visibility. Shared CPU/GPU address space is not
permission to substitute a bare `VirtualAlloc` region for that contract.
The inspected legacy and 0022 allocation callback structures still have no
documented size/standard-allocation input bridging the earlier KMT control.

The default-off `FEME_PROBE_MONITORED_FENCE` variant:

1. Requires the real runtime device handle and all four public KT
   create/destroy/CPU-wait/CPU-signal callbacks before doing any work.
2. Calls `pfnCreateSynchronizationObject2Cb` with
   `D3DDDI_MONITORED_FENCE`, initial value zero, engine affinity 1 and
   otherwise-zero flags/inputs. A nonzero sync handle and an aligned
   read-only CPU mapping are required. No GPU address is dereferenced.
3. Creates a fresh nonsignaled auto-reset event, requires the initial mapped
   value to be zero, then registers an asynchronous
   `pfnWaitForSynchronizationObjectFromCpuCb` wait for fence value 7.
4. Requires an immediate event poll to return `WAIT_TIMEOUT`: the wait
   must actually be pending before signaling, not an already-satisfied
   wait mistaken for progress.
5. Calls `pfnSignalSynchronizationObjectFromCpuCb` with value 7. Waits up to
   10,000 ms for the event and requires the mapped fence value to equal 7.
   The probe only reads the mapping; it never writes the read-only page.
6. Closes the completed event and destroys the sync object through
   `pfnDestroySynchronizationObjectCb`. Every successfully created object
   with a valid handle is offered to destroy, including incomplete
   mapping/initial-value and later wait/signal failure cases.

Only exact `S_OK` is accepted from each callback. Exceptions, early wakeup,
timeout, incorrect mapped values, missing outputs and failed cleanup
cannot satisfy `--expect-monitored-fence`. If an attempted asynchronous
wait may still be registered, the failure path explicitly retains its event
until process exit rather than closing a potentially live registration.
The telemetry records each attempted/returned stage, HRESULT, mapped
values, pending/completed state, retained event, exception and Win32 error.
See the public
[sync object structure](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dukmdt/ns-d3dukmdt-_d3dddi_synchronizationobjectinfo2)
and [CPU wait callback](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_waitforsynchronizationobjectfromcpucb).

Measured results with SDK/WDK 10.0.26100.0 on the existing ARM64 VM:

| Runtime configuration | DDIs 0010 / 0022 / 0072 / 0110 |
|---|---|
| x64 inbox, emulated on ARM64 | All four callbacks `S_OK`; pending wait, completion and mapped 0 -> 7 verified |
| Native ARM64 inbox | Same |
| Native ARM64 Agility 619 | Same; executable-local `AgilitySDK\D3D12Core.dll` verified |

No event is retained on success. Entry counters remain
`Open=1 Size=1 Versions=2 Caps=1 Optional=0 Fill=0 Create=1 Close=1 Destroy=0`,
with exact pinned DDI, WARP identity and owned-module provenance checks.
The **device** result remains deliberate `E_NOTIMPL` after successful sync
cleanup; the object-destroy callback above is not `DestroyDevice`.
DDIs 0070/0071 still return `DXGI_ERROR_UNSUPPORTED` before device creation,
with no monitored-fence attempt. No reference forwarding module is loaded.

LIT-only validation, Debug assertions, disabled PCH and `/W4 /WX`:

- The six-DDI matrix passed 24/24 on x64 inbox, native inbox and native
  Agility, each repeated three times. This includes wrong-stage and
  disabled paging/GPU-VA expectation controls.
- Native and x64 bootstrap suites each passed 57/57: 26 new monitored-fence
  scenarios plus the existing 31 controls. New cases cover successful
  lifecycle, missing callbacks/device/table/outputs, misaligned mapping,
  incorrect initial/completed values, early event, wait timeout, and
  failure, unexpected positive status and exception at each callback.
  The timeout fixture exercises the actual 10-second bound.
- Reconfiguration of the x64 matrix passed default-off negotiation and
  disabled-probe controls (28/28), paging (24/24), and exact GPU VA
  rejection (24/24), without stale generated tests.
- All 15 native Agility reference adapter/buffer-copy cases still pass.

To reproduce, use the matching developer environment and Python with LIT
timeout support:

```powershell
$repo = 'C:\Users\cbieneman\dev\llvm-project\feme'
$build = 'C:\Users\cbieneman\dev\warp-monitored-fence-probe'
$versions = @('0010', '0022', '0070', '0071', '0072', '0110')
$ddi = ($versions | ForEach-Object { "D3D12DDI_SUPPORTED_$_" }) -join ';'
cmake -S "$repo\utils\windows-warp-interposition" -B $build -G Ninja `
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=cl.exe `
  -DCMAKE_SYSTEM_VERSION=10.0.26100.0 `
  "-DCMAKE_CXX_FLAGS_DEBUG=/Z7 /Ob0 /Od /RTC1" `
  -DFEME_PROBE_DDI_MATRIX_ONLY=ON -DFEME_PROBE_MONITORED_FENCE=ON `
  "-DFEME_PROBE_DDI_VERSIONS=$ddi" `
  "-DFEME_PROBE_DDI_EXPECT_UNSUPPORTED=D3D12DDI_SUPPORTED_0070;D3D12DDI_SUPPORTED_0071"
cmake --build $build --target check-feme-windows-probes --parallel 2
```

For native Agility, use the same separate-build compiler definition and
matching-core staging procedure as the GPU VA section above. The
standalone `windows-adapter-bootstrap` project runs the 57 fixture/direct
controls through `check-feme-windows-probes`. Monitored-fence probing
requires explicit DDI versions and cannot be combined with paging or
GPU VA probing in one variant; other variants remain default-off.

This establishes a live public runtime-owned CPU fence service, not an
`ID3D12Fence` implementation, GPU queue execution, runtime-owned allocation/
residency or a real FeMe D3D12 device. W0(g) and W1(a) remain open.

### Reproduce the B investigation

In the Windows development VM's x64 developer shell, use an SDK/WDK with the
required public DDI macros, CMake >= 3.29 and the existing `lld-link` on PATH.
The previously tested forwarding build used SDK/WDK 28000.
`CMAKE_LINKER_TYPE=LLD` selected the linker; setting `CMAKE_LINKER` alone did
not.
MSVC-link forwarding attempts failed with unresolved exports; their exact
cause was not established.

```powershell
cmake -S C:\dev\llvm-project\feme\utils\windows-warp-interposition `
  -B C:\dev\warp-interposition -G Ninja -DCMAKE_BUILD_TYPE=Debug `
  -DCMAKE_CXX_COMPILER=cl.exe -DCMAKE_LINKER_TYPE=LLD `
  "-DCMAKE_CXX_FLAGS_DEBUG=/Z7 /Ob0 /Od /RTC1" `
  -DCMAKE_CXX_COMPILER_LAUNCHER=sccache `
  -DFEME_WARP_REFERENCE=C:\dev\llvm-project\build\bin\d3d10warp.dll
cmake --build C:\dev\warp-interposition
cmake --build C:\dev\warp-interposition --target check-feme-windows-probes
```

Use the VM's paths and toolchain. A previous host required a typed
manifest-tool override (`-DCMAKE_MT:FILEPATH=...`), described below; do not
carry that workaround into the VM unless its compiler check reproduces the
same manifest-tool launch failure. Explicitly select the MSVC compiler if
prepending LLVM's directory to PATH, so CMake does not accidentally choose
GNU-style clang with MSVC-only flags.

For Agility, build `windows-adapter-probe` separately with the existing
`FEME_PROBE_AGILITY_CORE`/`FEME_PROBE_AGILITY_VERSION=619` options below,
then run that executable with `--warp-shim <bare DLL>`,
`--warp-bootstrap <negotiation DLL>` and `--stub <bare DLL>`.
The harness's explicit load permits those DLLs to reside in the other build's
directories. Check the reported AgilitySDK core path and reference-module
absence; an Agility build option alone is not runtime-selection evidence.

### Windows development VM starting point

Use the VM's x64 developer shell, selected SDK/WDK, CMake, Ninja, and sccache.
The historical container had no `CMAKE_MT` issue; on the VM use its matching
manifest tool, and only select a different `CMAKE_MT` path if the configured
tool cannot launch.

```powershell
cmake -S C:\dev\llvm-project\feme\utils\windows-adapter-probe `
  -B C:\dev\adapter-probe -G Ninja -DCMAKE_BUILD_TYPE=Debug `
  -DCMAKE_CXX_COMPILER_LAUNCHER=sccache `
  -DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON
cmake --build C:\dev\adapter-probe
cmake --build C:\dev\adapter-probe --target check-feme-windows-probes
```

The four cases are reference WARP, software-reference WARP, pre-DDI stub
rejection, and explicit missing-module failure. Historical container results
for these cases are recorded above; run them again in the VM for current
validation. For the Agility-core matrix rows, reconfigure into a second build
directory with `-DFEME_PROBE_AGILITY_VERSION=619` and
`-DFEME_PROBE_AGILITY_CORE=<path to a VM-local D3D12Core.dll>`, then
run that build's four LIT tests and `feme-windows-adapter-probe.exe` directly
with no arguments, `--software <WARP path>`,
or `--stub <path to feme-adapter-rejection-stub.dll>`.

## Historical host probe workaround

This command records the workaround used on the earlier host, not the current
VM setup. Start with the VM's matching SDK/WDK manifest tool; use the
`CMAKE_MT` override only if the same launch failure occurs there. Choose an
out-of-tree build directory; the standalone project has no FeMe/LLVM library
dependency.

```powershell
cmake -S C:\Users\cbieneman\dev\llvm-project\feme\utils\windows-adapter-probe `
  -B C:\dev\adapter-probe -G Ninja -DCMAKE_BUILD_TYPE=Debug `
  -DCMAKE_CXX_COMPILER_LAUNCHER=C:\Users\cbieneman\.cargo\bin\sccache.exe `
  "-DCMAKE_MT=C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\mt.exe"
cmake --build C:\dev\adapter-probe
cmake --build C:\dev\adapter-probe --target check-feme-windows-probes
C:\dev\adapter-probe\feme-windows-adapter-probe.exe --software `
  C:\Users\cbieneman\dev\offload-test-suite\build\bin\d3d10warp.dll
```

For a separate Agility build, also supply:

```powershell
-DFEME_PROBE_AGILITY_VERSION=619 `
-DFEME_PROBE_AGILITY_CORE=C:\Users\cbieneman\dev\offload-test-suite\build\agility-sdk\build\native\bin\x64\D3D12Core.dll
```

The project copies only the explicitly supplied, existing Microsoft core into
that executable's `AgilitySDK` subdirectory. It does not download dependencies
or add binaries to the source tree. Repeat `--software` with an inbox or NuGet
WARP path to vary WARP independently of the D3D12 core.

On this host, SDK 28000 `mt.exe` fails to launch with `0xc0000135` during
CMake's compiler check. Its import table includes `MidlrtMd.dll`, which is
absent from the checked x64/x86 SDK 28000 tool directories. Selecting the
existing SDK 26100 manifest tool fixes that check while retaining SDK/WDK
28000 headers, libraries and resource compiler. Selecting SDK 26100 wholesale
is not equivalent: the required DDI headers are absent in that kit here.
This is a local probe-build workaround, not a change to the supported product
kit pairing or an instruction to mix kits for a production driver build.

### W0(g) allocation callback table assertions and device-only experiment (VM, 2026-11-26)

The native ARM64 strict DDI matrix was rerun on Windows 11 Enterprise build
26300 with SDK/WDK 10.0.26100.0 and inbox D3D12 runtime 10.0.26100.9818.
The six tested public versions (`0010`, `0022`, `0070`, `0071`, `0072`, and
`0110`) passed all 28 LIT tests, including wrong-stage negative controls.
The harness now checks that `0010` exposes the legacy KT allocate/deallocate
callback pair and that `0022` and later expose the core-layer allocation
callbacks instead. The tests inspect pointer presence only; they do not call
allocation callbacks or demonstrate a resource lifecycle. The established
`0070`/`0071` rejection before device sizing remains unexplained.

An isolated DDI `0010` experiment advertised the 11_0 pipeline level and
returned `S_OK` from `CreateDevice` after initializing its driver-private
storage. The runtime then returned
`DXGI_ERROR_DRIVER_INTERNAL_ERROR` from `D3D12CreateDevice(11_0)`. Telemetry
showed `CreateDevice=1`, `FillDDITable=0`, and `DestroyDevice=1`; the runtime
rejected the attempted device before requesting its DDI table and did invoke
cleanup. Initial capability variants either failed before `CreateDevice` or
produced the same driver-internal error. The experiment was removed because it
did not create a device and its incomplete table could not establish the
public device contract. This is not evidence that the public route is
impossible or that private ABI is required.

The public
[`PFND3D12DDI_CREATEDEVICE_0003` contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_createdevice_0003)
describes this callback as creating a graphics context referenced in later
calls. The experiment only initialized opaque driver-private storage; it did
not implement that context. Its rejection therefore says nothing about whether
a complete public DDI implementation can create the required context.

W0 remains open: no owned D3D12 device, runtime-owned allocation, residency,
or mapped-resource lifecycle has been demonstrated. No allocation callback,
private WARP ABI, system binary replacement, or kernel-driver change was used.

### W0(g) WARP-private adapter-info query (VM, 2026-11-27)

Following the user's explicit approval to align with the WARP ABI and reuse
the existing WARP kernel driver, a separate native ARM64 LIT probe now queries
the WARP-private adapter-info payload through the runtime's
`pfnQueryAdapterInfoCb`. The FeMe-owned probe defines only the 12-byte
wire-layout needed to receive the version, WDDM value, and capability mask;
it does not include or copy Microsoft implementation code.

On Windows 11 Enterprise build 26300 with SDK/WDK 10.0.26100.0 and inbox
D3D12 runtime 10.0.26100.9818, the query returned `S_OK`, version `2`,
WDDM value `12800`, and capability mask `0x00000001`. The OS-routed
`D3D12CreateDevice(11_0)` still returns the deliberate `E_NOTIMPL` from the
bootstrap's `CreateDevice`; `FillDDITable` remains uncalled. The passing
`os-routed-warp-private-info` test establishes the adapter query path and
response layout only, not a graphics context, D3D12 device, resource
allocation, residency, or mapped-resource lifecycle. W0 remains open.

### W0(g) WARP-private context lifecycle (VM, 2026-11-27)

The next opt-in native ARM64 probe supplies the WARP private context-buffer
layout to `pKTCallbacks->pfnCreateContextVirtualCb`, then destroys the
returned context through `pfnDestroyContextCb`. Both callbacks returned
`S_OK`; the runtime returned a non-null context, preserved the private-data
output pointers, and filled a 4096-byte command-buffer size and nonzero
command-buffer address. The probe verifies cleanup even when output validation
fails and reports SEH faults rather than hiding them.

This is a runtime-owned kernel context create/destroy round trip under the
selected WARP identity, but the bootstrap still returns `E_NOTIMPL` from
`CreateDevice`; `FillDDITable` is not reached. It therefore demonstrates the
private context ABI only, not an owned D3D12 device, a resource allocation,
residency, or mapped-resource lifecycle. The `os-routed-warp-context` test is
part of the `check-feme-windows-probes` LIT suite.

### W0(g) Persistent device-context attempt (VM, 2026-11-27)

The follow-up gives `CreateDevice` aligned driver-private storage and retains
both the WARP paging queue and context until `DestroyDevice`. It advertises
DDI 0072, matching the version supported by official WARP, creates the paging
queue before the context, and supplies an engine affinity of 1. On Windows 11
Enterprise build 26300 ARM64, both kernel create callbacks return `S_OK` and
provide valid handles, sync objects, fence mapping, and a 4096-byte context
command buffer. The runtime nevertheless returns
`DXGI_ERROR_DRIVER_INTERNAL_ERROR` before calling `FillDDITable`. It does call
`DestroyDevice`; both `pfnDestroyContextCb` and `pfnDestroyPagingQueueCb`
return `S_OK`. The new LIT case asserts this exact rejection stage and
successful cleanup. The earlier DDI 0010 context-only experiment reached the
same pre-table error.

The device attempt follows WARP's private initialization gates. The private
adapter query returned `DriverCaps=0x00000001`; according to WARP's bit layout,
`FullWddmDevice` (bit 3) and `SupportsVirtualGpu` (bit 4) are clear. The probe
therefore performs the BasicRender version escape (ID 3, expected/returned
version 2), then the preferred-node escape (ID 1). The KMD returns an ordinal
and engine affinity 1; the ordinal varies between runs and is passed through
instead of being hardcoded. Both escape callbacks, paging-queue creation, and
context creation return `S_OK`, but adding the version query does not move the
runtime past the pre-table `DXGI_ERROR_DRIVER_INTERNAL_ERROR`.

### W0(g) follow-up: KMD device initialization and cap negotiation

This is not a successful D3D12 device and does not close W0. The probe now
allocates and locks the 4096-byte DMA buffer through the runtime's D3D12
core-layer callback, creates and destroys a monitored fence, and sends the
WARP `InitDevice` escape; all these operations and their teardown return
`S_OK`. It also answers the observed D3D12-options query with baseline tiers
and the shader-caps query with no optional caps. The probe demonstrates an
internal DMA-allocation and KMD
object lifecycle only—not an application-owned D3D12 resource, residency,
mapping, command execution, or usable device.

A native ARM64 CDB run localized the earlier failure to
`VersionedDeviceData::GetShaderCaps`: zero wave-lane limits are invalid even
when `WaveOps` is false. The probe now provides valid four-lane limits while
keeping optional shader features disabled. The direct regression covers
modern and legacy shader-cap layouts, rejects truncated/null outputs, and
checks the output boundary.

The subsequent shader-model query (cap 1012) now supports the runtime's
count/list enumeration of the diagnostic SM 5.1 input profile. This is not a
shader-execution claim. Missing/truncated queries, missing count pointers,
and insufficient output capacity are rejected; the focused test verifies
that enumeration does not overwrite the output boundary.

The current inbox-runtime attempt observes cap types 1074, 1006, 1004,
1012, and 1012. All five return `S_OK`, with data sizes 8, 92, 44, 16, and
16 bytes. It reaches `GetOptionalDDITables` and then
`FillDDITable(DEVICE_CORE, 936 bytes)`, matching the public
`D3D12DDI_DEVICE_FUNCS_CORE_0072` layout. That callback deliberately returns
`E_NOTIMPL`, which is now the `D3D12CreateDevice(11_0)` result. The earlier
post-create, pre-table `DXGI_ERROR_DRIVER_INTERNAL_ERROR` is resolved.
Counters are `Open=1 Size=1 Versions=2 Caps=5 Optional=1 Fill=1 Create=1
Close=1 Destroy=1`; all KMD cleanup callbacks succeed. The updated
OS-routing test checks this precise boundary, not successful device creation.
All 59 standalone bootstrap tests and 31 OS-routing tests pass with
assertions, object caching, and PCH disabled.
The full `check-feme` target also passes: 4395 passed, 15 skipped, and
10 unsupported. Its Vulkan tests used the verified application-local FeMe
ICD (`FeMe CPU Vulkan Device`); those results are not D3D12 device evidence.

The remaining bring-up boundary is implementing genuine device DDIs and an
application-owned resource/allocation/residency/map lifecycle. Do not return
success for an empty table or treat the internal DMA allocation as that
resource evidence. W0 remains open.

### W0(g) follow-up: 0070/0071 negotiation explained

The narrow version rejection is resolved for the measured inbox runtime
`10.0.26100.9818`. Public SDK constants do not imply that every intermediate
DDI version is accepted by the runtime:

| Public DDI | Interface | Build | Measured runtime map |
|---|---|---|---|
| 0070 | `0x000c0046` | 0 | Absent |
| 0071 | `0x000c0046` | 1 | Absent |
| 0072 | `0x000c0046` | 2 | Present |

In the authorized Direct3D reference checkout at revision
`919641c0bda611d47b1de0d40e6c0fe663b5fc41`,
`src\Common\Inc\DDI12Traits.hpp:1715` defines the runtime version map and
skips directly from 0065 to 0072. Its consumer,
`src\D3DCore\LinkDLL\main.cpp:1167` (`FillAPIVersions`), constructs the
runtime's candidate list from that map. Negotiation at `main.cpp:982`
requires an exact interface/build match; it does not accept any version
merely because its number lies between supported versions.

A native ARM64 debugger confirmed the same gap in the installed runtime,
not just in reference sources. Disambiguating the native
`CCreateDeviceCache::FillAPIVersions` entry at module RVA `0x47760` identifies
the map at RVA `0x4772d0`, with 32-byte entries. Reading all 79 entries
(including the zero/none entry) shows R7 builds 2 through 6, but no build
0 or 1. These RVAs are diagnostic evidence for this exact binary, not
production ABI dependencies or portable debugger offsets. The public
SDK 26100 definitions at `d3d12umddi.h:9009`, `:9172`, and `:9179` decode
0070/0071/0072 to the tuples above.

The OS-routed six-version matrix passes: 0070/0071 return
`DXGI_ERROR_UNSUPPORTED` without size/create/table callbacks, while 0072
reaches the owned device callback. This explains the observed rejection
without private ordinal forwarding or a driver change. Other runtime
versions still require their own negotiation evidence.

### W0(g) follow-up: owned committed-buffer callbacks

`WarpHeap.cpp` now implements twelve typed core-table heap/resource entries:
private-size calculation, creation/destruction, map/unmap, new/existing
allocation information, buffer VA/KMT-handle and subresource information,
and KMD residency/eviction. These entries are tested
directly but **are not published as a complete device table**; stock D3D12
still reaches the deliberate `FillDDITable` refusal.

The implementation allocates through the runtime's core-layer allocation
callback using the existing 96-byte WARP KMD metadata ABI, and locks the
returned allocation through the real KT callback. Its VA is the actual
locked CPU address, and its allocation handle comes from the kernel callback.
Resource descriptions are retained by value, logical
buffer extents remain separate from allocation padding, maps are balanced
and thread-safe, and destruction releases persistently mapped memory.
Upload heaps pass WARP's write-combine flag. Unsupported
textures, placed/protected heaps and unsupported residency objects
are explicitly rejected. Void-DDI validation failures use the runtime error
callback instead of fabricating successful metadata.

The authorized reference's
`src\warp\warp10\UMDriver\TilePool.cpp:649` routes D3D12 heaps through
the kernel-backed path: the UMD cannot distinguish application-requested
sharing and supplies shared-allocation metadata. FeMe matches that ABI,
including aperture/shared/CPU-visible/write-combine flag positions, without
copying the implementation. Residency uses the core-layer paging callbacks
and preserves `E_PENDING` and the returned paging fence. Destruction unlocks
and synchronously deallocates; associated runtime resources and unassociated
allocation-handle lists use their respective teardown forms. Shared-resource
opening, presentation, and larger-than-32-bit allocation metadata remain
unsupported.

The three new callback fixtures cover real allocation/map/teardown,
metadata ownership, concurrent maps, invalid/unsupported inputs, upload
allocation flags, rollback after allocation/lock failure, and synchronous,
pending and failed KMD paging responses.
The standalone suite now passes 62/62, and OS routing remains 31/31.
The OS-routed owned device-context probe also creates a real 64-KiB
kernel-backed buffer heap, maps/unmaps/remaps it, checks writes at the first
and last logical byte of a 4097-byte buffer, verifies its VA and KMT handle,
then unlocks and deallocates it successfully before the table refusal.
The KMD lock mapping is not necessarily 64-KiB aligned (the measured address
has a 4096-byte offset from that boundary). Preserve the returned pointer;
buffer heap-placement alignment is not an absolute CPU-map alignment
guarantee.
This is an internal buffer round trip through stock-runtime callbacks,
not an application-created D3D12 resource. KMD residency is covered by
callback fixtures, not by this internal OS round trip: the runtime must
provide genuine runtime paging-queue handles to application resource DDIs.
W0 still needs the complete core/queue/command-list table
contract and remaining mandatory capabilities, followed by stock-runtime
device/resource/residency/map/teardown and runner-provenance evidence.

### W0(g) follow-up: fail-closed device tables and shader initialization

The separate opt-in `warp-prototype` variant advances beyond the context-only
audit without changing that audit's expected core-table refusal. It supplies
the public 0072 core layout, inherited 0001 queue and 0062 command-list layouts,
and the 0021 extended-feature layout. The inventory is compile-time checked
against the SDK table sizes. Buffer entries reuse `WarpHeap.cpp`; unavailable
operations use their exact callback types and fail explicitly. No working
queue, PSO, dispatch, graphics, or texture-format support is advertised as
implemented. Empty root signatures and null-stage shaders have real private
objects and counted ownership; nonempty roots and executable shaders are
rejected.

The new mandatory responses report coherent UMA system memory, no serialization,
no global-realtime queues or scheduling groups, no device-dependent texture
layouts, and no CPU-page-table false-positive queues. Row-major alignment
queries return the baseline alignment contract without claiming texture
execution. Queries validate exact public structure sizes and required node/layout
inputs; malformed queries leave caller output untouched.

On the same ARM64 VM, SDK/WDK 10.0.26100.0 and inbox D3D12Core
10.0.26100.9818, the measured result is:

| Boundary | Result |
|---|---|
| Negotiated interface/build | `0x000c0046` / `0x00020000` (0072) |
| Required tables | Core 1, queue 1, command list 2, extended features 1; all `S_OK` |
| Capability queries | 14 queries; all `S_OK` |
| Runtime's next required operation | `CalcPrivateShaderSize` with non-null executable bytecode |
| Driver response | Explicit `E_NOTIMPL` through `SetErrorCb`; no shader object published |
| `D3D12CreateDevice(11_0)` | `DXGI_ERROR_DEVICE_REMOVED` (`0x887a0005`) |
| Cleanup | Context, paging queue, DMA fence/unlock/deallocation all `S_OK`; no live root/null-shader objects |

The observed caps are 1074, 1006, 1004, 1012, 1012, 1005, 1062, 1067,
1060, 1002, 1003, 1003, 1003 and 1059. The strict rejection test asserts
owned module selection, all mandatory cap responses, all five table
publications, the exact shader rejection and cleanup. Its default execution
mode still fails: a known rejection must never be reported as successful device
creation.

```powershell
cmake --build C:\Users\cbieneman\dev\warp-w0-current --target check-feme-windows-probes
C:\Users\cbieneman\dev\warp-w0-current\warp-prototype\warp-prototype-harness.exe --expect-shader-rejection
C:\Users\cbieneman\dev\warp-w0-current\warp-prototype\warp-prototype-harness.exe --reference
```

The final reference command explicitly loads system WARP and successfully
creates an upload buffer, maps/writes/unmaps/remaps it, verifies retained data
and VA, evicts/makes it resident, and tears it down without device removal.
This proves the public-API test and host infrastructure, not FeMe execution.
The standalone callback suite passes 64/64 and the OS-routing suite 34/34.

**W0 is still open.** Genuine shader/pipeline initialization is necessary even
for stock-runtime device creation; table publication alone cannot close the
milestone. Application-created FeMe resources, live residency and runner/device
provenance remain unverified. The selected WARP ABI/KMD path is unchanged; no
Microsoft implementation is copied or used for owned execution.
