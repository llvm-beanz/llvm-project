# FeMe WARP implementation log

This log preserves the detailed milestone breakdown, sub-milestone states,
measurement evidence, and historical notes that support the concise
[WARPRoadmap.md](WARPRoadmap.md). Keep new detailed status and evidence here;
update the roadmap summary when milestone status or blockers change.

**Selected direction: a WARP-compatible, application-local user-mode
drop-in using stock Windows D3D12/DXGI and the unmodified WARP kernel-mode
driver.** The user selected this product contract on 2026-11-17, closing
`W0(b)`: FeMe intentionally uses Microsoft's WARP adapter identity (vendor
`0x1414`, device `0x008c`), not a distinct FeMe identity, and does not add or
modify a kernel-mode driver. This is an application-local compatibility path,
not replacement of system WARP binaries or a claim that arbitrary applications
can transparently select FeMe. `W0(f)`'s historical container measurements
and `W0(h)`'s
bounded alternative-B investigation are done. Stock D3D12 reaches owned
`OpenAdapter12`, queries public adapter callbacks and closes the adapter on
host/container inbox and Agility 619 runtimes, without ordinal 199, reference
forwarding or a new/custom kernel driver. These results prove routing and a
narrow callback audit. The compiler-backed continuation below now closes
`W0(g)` with a real device and application WARP-kernel resource path.
The negative public general-provider search
must not be interpreted as routing impossibility. Evidence and limits are in
[W0WindowsIntegrationProbe.md](W0WindowsIntegrationProbe.md#alternative-b-application-local-warp-ddi-routing).
Current development and validation are Windows-VM-first; container references
below describe historical evidence unless explicitly stated otherwise.
`WS0` (image block-geometry + subresource-layout extraction) and `WS1`
(BC decode, view materialization, copy-region-walk, and attachment-view
layer-count extraction into `FeMeImage`) are both done; `WS2` (the
`QueueExecutor` FIFO task-runner extraction and the
`PendingExecutionRefCounted` retained-work-storage extraction into
`FeMeExecution`, `WS2(a)`/`WS2(b)`) is fully done and closed -- its third
original piece, command execution/CPU-draw-worker paths, was evaluated
and found to have no portable kernel left to extract. `WS3` (shared-core
regression gates, `WS3(a)`/`WS3(b)`) is also fully done and closed. `W0(c)`
(classify the local Direct3D test corpus) is complete: its classifications,
redistribution review, SM 5.1 input obligation, and focused public-contract
tests are recorded in
[W0DirectXTestCorpusClassification.md](W0DirectXTestCorpusClassification.md).
Broader legacy/all-stage compatibility remains W2-W4 work. The earlier fixed
raw-UAV and grouped SM6 reference oracles were prerequisites, not owned-device
proof. Owned headless execution now closes W1 as recorded below.

This is the implementation checklist for [FeMeWARPDesign.md](FeMeWARPDesign.md),
not a claim that the diagnostic device is a complete Direct3D adapter. The product remains a
D3D12 software adapter with complete feature level 12_2 behavior,
presentation, and separately negotiated modern options, but it intentionally
uses Microsoft's WARP identity. FeMe must not replace system WARP binaries or
assume `EnumWarpAdapter` selects an arbitrary application-local module outside
the selected, measured compatibility path.

Unstruck milestones below are **pending**. Existing FeMe components are reusable
prerequisites, not completed W milestones. Strike through a milestone only
after its exit evidence is recorded; add remaining work as `W2(a)`-style
entries, never deeper letter nesting. The summary in [Roadmap.md](Roadmap.md)
uses the same W0-W7 meanings.

## W0 closure (2026-11-27)

W0(a), W0(d), and W0(g) are now complete. The `warp-compiler` variant uses
stock D3D12/DXGI and the unmodified WARP kernel services to create a real
application-facing device, not a replacement COM runtime. Its two initialization
shaders compile through DXSA import, DXIL raising, and the shared CPU
`CompiledStage` JIT. Compute pipelines retain that native stage; vertex-only
pipelines own a shared `graphics::GraphicsPipeline`. Immutable blend/depth/raster
state and resettable command-pool objects have validated ownership and teardown.

The strict OS gate verifies WARP vendor/device/software/LUID independently of
the owned UMD/compiler paths and compiler source revision. It requires successful
application `CreateCommittedResource`, two map/unmap rounds with retained bytes
and VA, eviction, and residency through a real runtime paging queue. The audit
counts one application HRTRESOURCE-backed KMD heap created/destroyed, two real
residency callbacks (initial allocation plus explicit residency), one eviction,
two native shader and shared pipeline lifetimes, and no objects left at teardown.
All sixteen observed caps succeed; all five table publications are checked.

The independent system-WARP buffer control and the earlier strict shader-rejection
variant remain separate tests. Callback tests pass 64/64 and OS-routing tests
37/37. The full assertions-enabled `check-feme` passes 4397 tests, with
15 skipped and 10 unsupported; its Vulkan identity check selects FeMe.
Generated compute/vertex fixtures cover native compiler/DDI ownership,
malformed bytecode, stage mismatch, immutable descriptor copies, cross-device
rejection, and pipeline retention after shader-handle destruction.
See [exact evidence and reproduction](W0WindowsIntegrationProbe.md#w0-closure-compiler-backed-device-and-application-buffer).

This was the W0 feasibility checkpoint, before the W1 implementation below.
Its diagnostic FL 11_0 creation and SM 5.1 enumeration are not feature-level
or shader-model compliance claims. This device evidence is native ARM64 on
the current Windows VM; historical container/x64/Agility routing evidence is
not a successful-device matrix.

## W1 closure: owned kernel-ordered headless compute

W1(a), W1(b), and W1(c) are complete for the selected single-adapter,
single-node internal headless scope. W2-W7 and complete FL 12_2 remain open.
The stock D3D12/DXGI runtime owns the public COM objects; FeMe owns the UMD
objects, shader compiler, native code, recorded commands and CPU execution.
No Microsoft implementation/shader fixture, ordinal 199 forwarding, substitute
COM runtime, system-binary replacement or new driver was introduced.

### Acceptance reconciliation

| Step | Owned implementation and passing evidence |
|---|---|
| ~~W1(a)~~ | Optional compiler-backed Windows build, direct/compute/copy queues, allocator epochs, typed lists, heaps/buffers, monitored fence placements, native PSOs and accounting. Native `Tools/warp-compiler-compute.dxasm` exercises invalid sizes/owners, reset/close/replay, retained submissions, partial queue-creation OOM, incomplete positive callback results with returned handles, worker failure and canceled readiness events. `os-routed-warp-compiler-owned-ordered-buffer-commands` exercises pending teardown. Exact exports and same-process DXC/Vulkan coexistence pass. Runtime/DDI handles remain outside portable compiler/execution code. |
| ~~W1(b)~~ | `os-routed-warp-compiler-owned-commands` and `os-routed-warp-compiler-owned-dxil-commands` execute resource-free application compute. The buffer and ordered-buffer gates execute 3-D IDs, partial waves, multi-wave groupshared exchange/barriers, repeated accumulation, copies and completed readback against a scalar oracle. `os-routed-warp-compiler-reference-buffer-commands` runs the same original grouped shader against system WARP as an independent control. Native dispatch/DXIL fixtures test concurrent PSOs, independent compilation contexts and retained code/pipeline lifetimes. |
| ~~W1(c)~~ | CMake generates `warp-compiler/warp-headless-capabilities.json`, schema/profile version 1, from `utils/windows-warp-interposition/WARPHeadlessCapabilities.json.in`. It records SDK/DDI requirements, limits, named evidence, configured DXC/coexistence coverage and exclusions. `complete_product_feature_level` is null. Every owned public probe queries actual wave bounds; native DXIL tests separately accept requested width 4 and reject width 8. Generated evidence configuration is not a passing-test certificate. |

### Capability inventory v1

The inventory is build-generated beside the application-local UMD. Its version
is also compiled into the public probe's diagnostic report. This establishes
the generated subset-profile mechanism, not automatic product certification.
Changing a declared contract requires updating its inventory and behavioral
gates together. A build without DXC or the coexistence dependencies still
generates the inventory but records the corresponding evidence as unavailable;
such a configuration cannot reproduce the complete W1 exit evidence.

| Contract | Normative boundary / implementation limit | Named evidence |
|---|---|---|
| Runtime/ABI | SDK 10.0.26100.0; `D3D12DDI_SUPPORTED_0072`, command-list table `0062`, command-queue table `0001`; WARP identity `1414:008c`, software flag and matching LUID. Application-local routing only. | All `os-routed-warp-compiler-owned-*` probes check device/module provenance and teardown. |
| Exports | Exactly 18 UMD and 13 compiler exports; all addresses belong to their owned image; no ordinal 199. Compiler C ABI version 1; two JIT debugger exports and MLIR's fallback TypeID resolver are explicitly included. | Every owned public probe checks the complete PE export set. |
| Shader inputs | Released SM 5.1/6.0 input profiles, bounded raw-DXBC or DXIL ProgramHeader import, application compute subset and initialization vertex only. Header/stage/model metadata must agree; full shader-model/all-stage conformance is not claimed. | `Tools/warp-compiler-compute.dxasm`, `warp-compiler-vertex.dxasm`, `warp-compiler-dxil.hlsl`; owned commands/DXIL commands gates. |
| Wave policy | `D3D12DDI_SHADER_CAPS_0012` / public OPTIONS1: min=max=total=4, WaveOps=false. Native requested width 4 succeeds; 8 fails without an object. Public SM 6.6 is not advertised. | Every owned public wave query; `Tools/warp-compiler-dxil.hlsl` requested-width cases. |
| Dispatch | `D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION` = 65535; group/wave/reflection validation reuses `FeMeDirect3D` and `CompiledStage`. Sequential groups in the bring-up executor, not a new stage ABI. | `Tools/warp-compiler-dispatch.dxasm`, DXIL fixture and owned buffer/ordered-buffer gates. |
| Roots/bindings | DDI root signature 1.1; raw SRV/UAV root descriptors with namespace/space/register identity and all-stage visibility; 32 descriptors = `D3D12_MAX_ROOT_COST` 64 DWORDs; root GPUVA alignment 16. No constants, CBVs, tables or samplers in this public subset. | Native compute/DDI fixture; owned buffer commands test immutable bindings and malformed/missing/out-of-range bindings. |
| Resources | Committed L0 upload/readback/default-UAV buffers, 64 KiB allocation alignment, maximum aligned allocation `0xffff0000` bytes from the current 32-bit WARP private allocation size. Kernel map/residency/eviction and logical resource bounds excluding padding. | Owned buffer and buffer-command gates; native resource/range and wrong-owner checks. |
| Commands/lifetimes | Direct/compute/copy queue objects, checked list/recorder masks, immutable command snapshots, allocator generations and independently retained native pipelines. Queue destruction drains/joins pending CPU work. | Native compute/DDI replay/epoch/retention cases; owned commands and ordered-buffer teardown. |
| Copies/barriers | Checked buffer ranges and `memmove`; buffer transition/UAV barriers order CPU memory. No split/ranged/aliasing/enhanced barriers or texture copies. | Owned buffer-command scalar/guard oracle; ordered-buffer gate; independent reference-buffer-commands control. |
| Fences/order | Runtime-owned monitored synchronization objects; generic GPU/CPU wait/signal callbacks and per-queue Ready/Done gates. Native fences and implicit multi-GPU are excluded. | Owned fences and ordered-buffer-commands; native fence placement/ownership, callback and worker-failure cases. |
| Error behavior | Invalid arguments/unsupported operations report errors; failed queue creation cleans partial handles; a worker failure latches once, skips later work and attempts Done signaling to release its ordered wait. No forced OS-wide removal test. | Native compute/DDI OOM, S_FALSE-with-handle, failed wait and canceled event cases; all positive public gates require no removal. |
| Coexistence | A live native `IDxcCompiler3`/DXIL blob and real FeMe Vulkan instance/physical device coexist with owned D3D12 execution. DXC compiles and Vulkan identity is queried before and after; no Vulkan logical-device execution is claimed. | `os-routed-warp-compiler-owned-coexistence`; FeMe Vulkan identity verified in its launching shell. |

### Execution and ownership

Each submitted immutable snapshot is queued on an owned frontend worker.
The UMD queues a kernel GPU signal Ready=N after preceding runtime waits,
then a GPU wait Done=N before returning Execute. The worker waits Ready
through the CPU monitored-fence callback/event, executes FeMe's native
dispatch/copy commands and CPU-signals Done=N. Later ordinary runtime queue
signals therefore cannot pass incomplete CPU writes. Public monitored
Signal/Wait go directly through the stock runtime/kernel callbacks; the UMD
does not pretend those operations arrive at its native-fence DDI slots.
The runtime CORE context handle is opaque and is passed to KT callbacks,
not reinterpreted as a raw kernel handle.

No WARP compute DMA packet decoder or reference shader execution is used in
the owned path. The separately selected reference mode is only the control.
The user-authorized reference checkout was inspected to establish callback
and opaque-context ordering semantics, not copied into FeMe.

Queue creation uses checked Win32 thread/event/fence allocation and explicit
partial cleanup. This frontend deliberately does not construct the portable
`feme::execution::TaskExecutor`, whose `std::thread`, `std::function` and
deque allocations do not expose the checked creation/submission failure path
needed at this no-exceptions DDI boundary. Both implement FIFO/drain semantics;
the Windows worker additionally owns the kernel Ready/Done handshake.
Prepared invocation, CPU stage ABI and JIT code still reuse `CompiledStage`.
Windows handles and callbacks do not leak into that portable implementation.

Submitted pipelines survive shader/PSO/list/allocator release or reset.
Resource lookup checks the live owner registry before dereferencing private
handles; shared registry guards hold mappings stable during CPU use. Buffers
must still remain alive through their submitted use, as required by D3D12.
The pending-teardown oracle releases recording objects and the consumer queue
while a delayed separate queue releases its future gate; the buffers remain
valid. An application that never satisfies its own wait can deadlock draining;
no undocumented timeout, global process kill or system device reset is used.

The original grouped oracle uses local `(5,3,2)`, groups `(3,2,1)`, 180 threads
and 16 guard words. Thirty groupshared entries exchange the next local thread's
global index across a barrier; three dispatches accumulate into the same UAV
without reupload. A root UAV mutation after recording proves snapshotting.
Completed readback checks every result and guard. The ordered mode additionally
proves that a future cross-queue gate prevents early writes. Converted legacy
DXIL exposed a groupshared global retained through `llvm.used`; removing only
the transformed globals from both LLVM retention lists, then dead constant
users, repaired shared CPU lowering. The portable regression preserves
unrelated retained globals.

### Commits and validation

Implementation steps: `8c8fe8369498` (owned grouped CPU dispatch),
`57b05d6bf98e` (typed queue/list frontend), `92c347353254` (root buffers and
copy/readback), `2eef5a731515` (owned DXIL and retention-list repair),
`d8f642f7700f` (monitored fence ownership), `31ac6e0896e4` (kernel-ordered
asynchronous execution), and `6a834ae5cfba` (exports, wave inventory and
DXC/Vulkan coexistence).

On the native ARM64 Windows VM (OS 10.0.26300, inbox D3D12/WARP
10.0.26100.9818, standalone SDK 10.0.26100.0):

- Full assertions-enabled, cached, PCH-disabled `check-feme`: **4400 passed,
  15 skipped, 10 unsupported**, 4425 total.
- Native compiler/DDI selectors: **4/4 passed**, also included in the full
  suite; portable retention-list regression included in that suite.
- Callback probes: **64/64 passed**.
- Final stock-runtime probes: **45/45 passed**, including owned original DXIL,
  future kernel waits, delayed pending teardown, exact exports, queried wave
  policy, independent system-WARP compute control and same-process coexistence.
- Generated inventory parsed as JSON; all nine declared OS gates are
  registered, all five native fixtures exist and both optional evidence
  groups are configured. The public wave queries match the inventory.

The main compiler/Vulkan DLLs were rebuilt by the full suite before the final
OS package/gate run. `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` selected the
owned FeMe ICD and `vulkaninfo --summary` confirmed `FeMe CPU Vulkan Device`
in the test-launching shell. The missing `vswhere.exe` and duplicate
driver-sorting-layer warnings were nonfatal.

### Remaining product scope

This closes headless W1, not even a complete FL 11_0 graphics adapter.
The runtime's diagnostic creation profile and released shader-input
enumeration are harness plumbing, not distribution/conformance claims.
General roots/descriptors/CBVs, images/views/placed/reserved/shared resources,
complete barrier/query/indirect semantics and broader buffer operations remain
W2. Graphics, advanced FL 12_2 features, DXR, presentation and conformance
remain W3-W7. Native/implicit-multi-GPU fences, multi-adapter table isolation,
general removal wakeups, and broader OS/architecture/runtime matrices are
not established by this single-node native evidence.

## Evaluation and source baseline

The shared-core architecture is sound. The main changes needed are to refresh
the compute-only assumptions, extract reusable code still under Vulkan, and
turn Windows deployment and test selection into early, measurable gates.
The local sources are an architectural and behavioral reference, not permission
to copy Microsoft's implementation into LLVM.

| Checkout inspected on 2026-11-05 | Revision |
|---|---|
| FeMe, before this documentation change | `ae4574207fa6` |
| `C:\dev\Direct3D` | `1d9469a45630a6114072893da4804511fc179e20` |
| Its `src\D3D12Conf` submodule | `c148818e94859052eb24757bbe7f9ea6c3b3ec16` |

Direct3D paths below are relative to that local checkout. FeMe paths are
relative to this repository. No Direct3D source or test data is vendored here.

| Evidence inspected | Design consequence |
|---|---|
| `src\D3DCore\LowFreq\DXGIDevice.cpp`: runtime loads `OpenAdapter12`, checks adapter callbacks, and obtains OS adapter/thunk services | A UMD export is necessary, not sufficient. W0 must prove the whole runtime/adapter path, including kernel services; a COM implementation is a different frontend. |
| `src\warp\warp10\UMDriver\Adapter.cpp`, `DeviceInitDestroy.cpp`, `CommandQueue.cpp`: adapter-private information and context/queue callbacks | WARP's existing BasicRender/SoftGPU relationship is not a third-party installation recipe. `src\warp\BasicRender` here contains a public header, not a complete miniport implementation. |
| `src\warp\warp10\UMDriver\DeviceDDITables12.cpp` | Pin a DDI version and generate/check its required tables. Do not equate public `ID3D12*` methods with driver callbacks or treat a newer header as implemented support. |
| `src\warp\warp10\HW\CMakeLists.txt`: separate assembly, setup, pixel, tessellation, compute, mesh, ray, and graph units | Preserve these functional boundaries, but use FeMe's own compiler, rasterizer, and runtime. Reusing WARP's JIT/driver internals would not share the Vulkan engine. |
| `feme\include\feme\Target\CPU\CompiledStage.h`, `ResourceHeap.h`, `RuntimeABI.h`, `ResourceInfo.h` | Stage invocation, prepared heaps, image/sampler ABIs, and populated artifact ABI 7 already exist. Reuse them rather than rebuilding the original design's prerequisites. |
| `feme\lib\Graphics` and `feme\lib\Vulkan\GraphicsPipeline.cpp` | Raster, tessellation, geometry, and mesh machinery already have a consumer. Add D3D state/DXIL mapping to that core; neither source comments nor Vulkan pass counts prove D3D completeness. |
| `feme\lib\Vulkan\Format.*`, `Image.*`, `ImageOps.*`, `BC*`, `CommandBuffer.cpp`, `Sync.*` | Image mechanics, decode/preparation, and task scheduling are still entangled with the Vulkan frontend. Extract these in behavior-preserving steps before adding duplicate D3D implementations. |
| `feme\include\feme\Transforms\CPU\RootConstantLowering.h`, `BoundResourceNormalization.cpp`, groupshared regression tests | Root constants are broader than the design's original description; general root-layout-driven CBVs remain a gap. Divergent groupshared indexing exists, but barrier/masking edge cases still need per-phase coverage. |
| `src\D3D12Conf` and `src\warp\tests` CMake files and shared device helpers | Tests are available as source, not automatically executable or adapter-independent. Some select WARP explicitly, use private interfaces, or consume legacy shaders. Classify them before using their results as FeMe evidence. |

Two scope corrections are essential. Direct heap indexing belongs to the
separately negotiated SM 6.6 path, not the FL 12_2 / SM 6.5 minimum.
Also, FeMe already imports DXBC; neither that fact nor D3D11-on-12 proves
legacy shader execution. W0 must resolve mandatory shader compatibility before
the product can claim full D3D12 compliance.

## Sharing contract

Both frontends must lower into the same resource/stage/execution contracts.
Do not link `FeMeDirect3D` against `FeMeVulkanCore`, translate D3D commands into
Vulkan calls, or fork a second SIMD compiler/rasterizer.

| Shared owner | Reuse or extraction | Kept in each API frontend |
|---|---|---|
| Existing `FeMeCore`, transforms, `FeMeTargetCPU`, CPU runtime | Signatures, canonical stage operations, SIMD/waves/barriers, `CompiledStage`, prepared arguments, bounds checks, sampling helpers | DXIL/SPIR-V validation and import policy, root/layout binding maps, shader-model and feature queries |
| Existing `FeMeGraphics` | Normalized pipelines/draws, vertex fetch, clipping, rasterization, interpolation, depth/stencil, output merge, tessellation, geometry, mesh/task assembly | D3D PSO/root signature/IA/OM state; Vulkan pipeline/render-pass/dynamic state; explicit normalization of real semantic differences |
| Proposed small `FeMeImage` library, WS0-WS1 | Checked format/block geometry, subresource storage layouts, conversion/decoding, normalized view preparation and copy/resolve kernels | `VkFormat`/DXGI conversion tables, format capability reporting, D3D footprints/typeless view rules, Vulkan image layouts and copy-region validation |
| Proposed small `FeMeExecution` library, WS2 | Task dispatch/join, execution-owned storage/retention, cancellation/error notification primitives | API command streams, reset/replay rules, queue waits/signals, device-removal codes, residency, state promotion/decay, semaphore/fence semantics |
| Planned ray-tracing core, W5 | BVH build/refit/traversal, intersections, bounded continuations and shader invocation | DXR state objects, shader identifiers/tables/local roots, AS commands; Vulkan AS objects/SBT and synchronization |
| Windows-only boundary | No shared OS object model | DDI/COM ownership, callbacks, LUIDs, handles, DXGI, installation, signing, presentation |

`FeMeImage` must depend only on low-level core/support and the existing runtime
ABI definitions, not on Vulkan, Windows, or `FeMeGraphics`. The graphics and
API libraries can consume it without a dependency cycle. Keep JIT-callable C
sampling helpers in the existing CPU runtime; do not make that runtime depend
on the host graphics executor. Add libraries only with actual migrated users.
The execution library accepts tasks, not a union of Vulkan and D3D commands.

Preserve separate logical D3D resource/sampler heaps even though FeMe uses
separate physical buffer/image/sampler arrays. A common prepared-view structure
must own any decoded texels/layout arrays until execution retires, and retain
the backing allocation through the frontend's legal lifetime rules.

## Dependency order and shared refactoring

```text
WS0 -> WS1 -----------------------> W2
WS2 -----------------------------> W1
W0 -> W1 -> W2 -> W3 -> W4 -> W5 -> W7
W0 + W3 -------------------------> W6 presentation -> W7
W2 ------------------------------> W6 enhanced barriers (if selected)
W5 ------------------------------> W6 later shader/graph profiles (if selected)
WS3 applies at every extraction and feature gate
```

W0 gates Windows-facing product implementation, not portable refactoring.
Vulkan remains the regression consumer throughout; the availability of Windows
sources permits D3D bring-up in parallel with Vulkan conformance work, not
waiting for the entire Vulkan CTS to pass. No API's successful test substitutes
for the other's semantics.

| ID | Bounded change | Exit evidence |
|---|---|---|
| ~~WS0(a)~~ | Extract `formatElementSize`/`blockWidth`/`blockHeight`/`bytesPerBlock`/`isASTCSRGBFormat` out of `feme::vulkan::Format.cpp` into a new API-neutral `FeMeImage` library (`feme/lib/Image`, `feme/include/feme/Image/BlockGeometry.h`); none of them ever depended on `VkFormat`. `Format.{h,cpp}` keep their existing signatures as thin forwarders, so every Vulkan caller and advertised format capability is unchanged. | `FeMeImageTests` (11 cases: ordinary/ASTC-LDR/ASTC-HDR/BC/ETC2-EAC element sizes, block shapes and sRGB); `check-feme` 3,875 Passed/15 Skipped/10 Unsupported, zero failures; bounded 233-case `dEQP-VK.api.smoke.*`/`api.info.format_properties.*` CTS run, 233 Pass/zero Fail; both Vulkan inventories regenerate unchanged. See `VulkanCTSReport.md`. |
| ~~WS0(b)~~ | Separate the checked mip/plane/sample subresource-layout calculations (offsets, strides, overflow/odd-extent/depth-plane handling) from `Image.*` into the same `FeMeImage` library, building on `WS0(a)`'s block-geometry functions. Leave Vulkan creation, allocation binding, layout state, and feature tables in place. | `feme::vulkan::Image.cpp`'s `computeSubresourceLayouts`/`computeSubresourceLayout`/`Image::isInBounds` are now thin forwarders onto `feme::image::computeSubresourceLayouts`/`computeSubresourceLayout`/`isInBoundsSubresource` (`feme/lib/Image/SubresourceLayout.cpp`, `VkImageType` converted to a plain `Is3D` bool). `FeMeImageTests` gained 15 cases (2D/array/3D/block-compressed/multisample layout math, plus mip/extent/array-layer/depth out-of-bounds checks); `check-feme` 3,890 Passed/15 Skipped/10 Unsupported, zero failures; combined bounded CTS run of `dEQP-VK.image.subresource_layout.*` plus a `host_image_copy` array/large-image sample, 3,638 Completed/1,758 Pass/1,880 NotSupported, zero Fail. See `VulkanCTSReport.md`. |
| ~~WS1(a)~~ | Move the BC1-5/BC6H/BC7 (BPTC) block decoders and their shared `BCPartitionTables` out of `feme::vulkan::BCDecode.cpp`/`BC6HDecode.cpp`/`BC7Decode.cpp` into `FeMeImage`; none of them ever depended on `VkFormat` or any Vulkan type. `feme/lib/Vulkan/BCDecode.*`/`BC6HDecode.*`/`BC7Decode.*` keep their existing signatures as thin forwarders so `BCSamplingBridge.cpp` is unaffected; the now-unused Vulkan-side `BCPartitionTables.*` is removed outright. ASTC/ETC2 are not moved -- they do not yet share the extracted path. | `FeMeImageTests` gained 22 cases (10 BC1-5, 6 BC6H, 6 BC7); `check-feme` 3,912 Passed/15 Skipped/10 Unsupported, zero failures; bounded 192-case `dEQP-VK.texture.compressed.bc*` CTS run (the full mustpass BC coverage), 96 Pass/96 NotSupported (sparse-residency, expected)/zero Fail. See `VulkanCTSReport.md`. |
| ~~WS1(b)~~ | Move the portable parts of normalized image-view materialization -- subresource-range clamping/`VK_REMAINING_*`-sentinel resolution and per-mip width/height/depth computation (`materializeImageDescriptor`'s clamping block), plus the compressed-format border-component-mask lookup -- out of `CommandBuffer.cpp` into `FeMeImage` (`feme/include/feme/Image/ViewMaterialization.h`, `feme/lib/Image/ViewMaterialization.cpp`), building on `WS0(a)`/`WS0(b)`/`WS1(a)`. Swizzle resolution (`resolveImageSwizzle`) and the ASTC-decode sRGB-format selection in `materializeImageDescriptor` were evaluated and left alone: both are already one-line wrappers over already-portable `feme::cpu` functions, so there was no further Vulkan-coupled logic in them to extract. `ImageView::resolvedLayerCount()`/`effectiveViewLayerCount` -- a separate, 2D-view-of-3D-image special case used only by `RenderPass.cpp`'s attachment-view resolution, not by `materializeImageDescriptor` -- was intentionally **not** touched; it is carried forward as `WS1(d)` below so this step stays pure code motion. Vulkan's `VkImageView` object creation, descriptor binding, and layout-transition validation stay in place. | `FeMeImageTests` gained 14 cases (whole-image/`VK_REMAINING_MIP_LEVELS`/`VK_REMAINING_ARRAY_LAYERS` sentinel resolution, explicit-count clamping, out-of-bounds base-mip/base-layer/zero-count invalidity, 3D depth-halving, minification floor, and border-component-mask coverage across 1-4-channel BC/ETC2 families) -- 62/62 total; `check-feme` 3,926 Passed/15 Skipped/10 Unsupported, zero failures; bounded 1,062-case CTS run (`dEQP-VK.texture.swizzle.component_mapping.color.r8g8b8a8_unorm_*` + `dEQP-VK.texture.mipmap.3d.*` + `dEQP-VK.texture.filtering.2d_array.*`), 928 Pass/134 NotSupported/zero Fail. See `VulkanCTSReport.md`. |
| ~~WS1(c)~~ | Move `runCopyImage`'s (`feme::vulkan::ImageOps.cpp`; the roadmap's own earlier "`CommandBuffer.cpp`" reference was inaccurate) row/depth/array-layer-vs-3D-depth-slice stride-walking geometry -- block/texel unit conversion, row-byte sizing (including the sample-count fold-in), and the 3D-image/2D-array-image slice-stepping rule -- into `FeMeImage` (`feme/include/feme/Image/CopyWalk.h`, `feme/lib/Image/CopyWalk.cpp`), building on `WS1(b)`'s view materialization. The actual `memcpy` through `Image::texelPointer`/`blockPointer` stays in `ImageOps.cpp`, since it genuinely needs a live `Image`'s backing storage. `runBlitImage`/`runResolveImage` were evaluated for the same extraction and found to have no comparable pure kernel left over: `runBlitImage`'s loop is inseparable from its BC/ETC2/ASTC decode-then-resample pipeline, and `runResolveImage`'s loop is already a direct, un-block-shaped nested walk with no unit-conversion or 3D/array-layer branch to factor out -- only a copy needs one. Vulkan command recording/validation and barrier semantics stay in place. | `FeMeImageTests` gained 9 cases (uncompressed/multisample row-byte sizing, compressed-source block-unit conversion with a differently-shaped uncompressed destination, non-divisible-extent ceiling rounding, and every 2D-array/3D-image slice-stepping combination) -- 71/71 total; `check-feme` 3,935 Passed/15 Skipped/10 Unsupported, zero failures; bounded 126-case CTS run (`dEQP-VK.api.copy_and_blit.core.image_to_image.{3d_images,array,simple_tests}.*` plus `.all_formats.color.2d_to_2d.bc1_rgb_unorm_block.*`), 118 Pass/8 NotSupported/zero Fail. See `VulkanCTSReport.md`. |
| ~~WS1(d)~~ | Move `ImageView::resolvedLayerCount()`/`effectiveViewLayerCount`'s 2D-view-of-3D-image depth-slice-as-array-layer resolution (`RenderPass.cpp`'s attachment-view path) into `FeMeImage` (`feme/include/feme/Image/ViewMaterialization.h`, `feme/lib/Image/ViewMaterialization.cpp`'s `effectiveViewLayerCount`/`resolveAttachmentViewLayerCount`), building on `WS1(b)`'s `resolveImageViewExtent`. Decision: the two paths stay **deliberately distinct**, not merged into `resolveImageViewExtent` -- `ImageView::resolvedLayerCount()` does not clamp an explicit (non-sentinel) `layerCount` against the image's remaining layers the way the sampling/storage path does, and this extraction is pure code motion, not a behavior change; converging them would silently change attachment-view validation. `resolveAttachmentViewLayerCount` documents this difference explicitly so a future change that *does* want convergence has to do so on purpose. | `FeMeImageTests` gained 7 cases (non-3D-image pass-through, 3D-image-with-3D-view pass-through, 3D-image-with-non-3D-view depth substitution, explicit-count pass-through, `VK_REMAINING_ARRAY_LAYERS` resolution against array layers and against depth for the 2D-view-of-3D-image case, and the deliberate non-clamping of an explicit count) -- 78/78 total; `check-feme` 3,967 discovered/3,942 Passed/15 Skipped/10 Unsupported, zero failures; bounded 36-case CTS run (`dEQP-VK.renderpasses.renderpass{1,2}.remaining_array_layers.*` + `.suballocation.multisample_resolve.resolve_into_3d_image.*`), 34 Pass/2 NotSupported (expected sample-count unsupported)/zero Fail. See `VulkanCTSReport.md`. |
| ~~WS2(a)~~ | Move the FIFO single-worker task-runner mechanics underlying `feme::vulkan::QueueExecutor` (`Sync.h`) -- its `std::thread`/mutex/condition-variable/`std::deque<std::function<void()>>` enqueue/drain/join loop -- into a new, API-neutral `FeMeExecution` library (`feme/include/feme/Execution/TaskExecutor.h`, `feme/lib/Execution/TaskExecutor.cpp`); none of it ever depended on any Vulkan type. `QueueExecutor` becomes a thin composed wrapper around `feme::execution::TaskExecutor`, supplying only this queue's own Vulkan-specific idle-wait timeout policy (`getQueueIdleSafetyNetTimeoutNs()`); every existing Vulkan caller's `enqueue(...)`/no-argument `waitIdle()` call sites are unchanged. `Fence`/`Event`/`Semaphore` and the actual `vkQueueSubmit`/`vkQueueSubmit2` task-building logic stay in `Sync.cpp`/`Objects.h` -- they are genuinely Vulkan fence/semaphore/queue semantics, not task-dispatch mechanics, and the retained-work-storage half of WS2's original scope (`ExecutionLifetime.h`'s `PendingExecutionRefCounted`, and the actual command-execution/CPU-draw-worker paths) is carried forward as `WS2(b)` below. | `FeMeExecutionTests` (6 cases: non-blocking enqueue, FIFO task ordering, `waitIdle` draining all pending tasks, `waitIdle` genuinely timing out on a still-running task, destructor draining pending tasks before joining, concurrent enqueue from multiple threads); `check-feme` 3,973 discovered/3,948 Passed/15 Skipped/10 Unsupported, zero failures; bounded 490-case CTS run (`dEQP-VK.api.device_init.*`/`api.smoke.*` plus `synchronization.basic.*`/`synchronization2.timeline_semaphore.{wait_before_signal,one_to_n}.*` samples), 490/490 completed, 477 Pass/12 NotSupported/zero unexpected failures (one unrelated `TimedOut` on `create_instance_device_intentional_alloc_fail`, an allocation-failure-injection test with no dependency on queue task execution). See `VulkanCTSReport.md`. |
| ~~WS2(b)~~ | Generalize `feme::vulkan::PendingExecutionRefCounted` (`ExecutionLifetime.h`)'s retain/release-with-deferred-destroy pattern -- presently storing a `const VkAllocationCallbacks *` as its opaque deferred-destroy payload, the only Vulkan-specific detail in an otherwise type-agnostic counter/mutex class -- into `FeMeExecution` (`feme/include/feme/Execution/DeferredDestroyRefCounted.h`, `feme/lib/Execution/DeferredDestroyRefCounted.cpp`), parameterized on the payload type (`DeferredDestroyRefCounted<PayloadT>`). `PendingExecutionRefCounted` becomes a plain type alias instantiating it on `const VkAllocationCallbacks *` -- not a wrapper like `WS2(a)`'s `QueueExecutor`, since no Vulkan-specific policy sits on top of this class's behavior for any of its twelve consumers. This is WS2's "execution-owned storage/retention" half; `Fence`/`Event`/`Semaphore` state and the actual `vkQueueSubmit`/`executeCommandBuffer` task-building logic (command execution/CPU-draw-worker paths) stay Vulkan-specific and are not in scope here. | `FeMeExecutionTests` gains 5 cases (immediate destroy with no pending tasks, deferred destroy released by one/two retains, release-without-a-destroy-request, and a non-Vulkan `int`/pointer payload type) -- 11/11 total; every existing `ExecutionLifetime.h` consumer (`Pipeline`/`RenderPass`/`Framebuffer`/`Buffer`/`Image`/`ImageView`/`DescriptorSet`/`BufferView`/`Sampler`/`Event`/`QueryPool`/`DeviceMemory`/`CommandBuffer`) recompiles with zero source changes; the existing Vulkan-level `ExecutionLifetimeTest` suite (`SyncTest.cpp`, unchanged) continues to pass unmodified; `check-feme` 3,978 discovered/3,953 Passed/15 Skipped/10 Unsupported, zero failures; bounded 490-case CTS run (same case list as `WS2(a)`), 490/490 completed, 477 Pass/12 NotSupported/zero unexpected failures (same one unrelated `TimedOut`). See `VulkanCTSReport.md`. |
| ~~WS3(a)~~ | Add a `check-feme-shared-core` target (`feme/test/CMakeLists.txt`) for FeMe's shared-core, API-neutral library test binaries (`FeMeExecutionTests`, `FeMeImageTests`), reporting named test failures rather than just an aggregate pass count. The target now uses LIT's GoogleTest format with a scoped filter, not a separate direct-gtest runner; `check-feme-fuzz` likewise uses LIT seed-corpus tests. "Move portable tests with their helpers" was already done incrementally: every `WS0`-`WS2` extraction added its new portable logic's tests directly to one of these two binaries, rather than only exercising it indirectly through `FeMeVulkanTests`/CTS. This remains a fast, scoped gate after shared-core-only changes. | Historical validation before the LIT-target migration: both binaries passed, with named failures (none) reported; full `check-feme` 3,978 discovered/3,953 Passed/15 Skipped/10 Unsupported, zero failures. No production code changed, so no CTS re-run was needed. |
| ~~WS3(b)~~ | Build the still-missing half of `WS3`'s original exit evidence ("byte/image comparisons and unchanged capability manifests"). The "capability manifests" piece is new: `feme/utils/check-feme-capability-manifest.py` re-runs `vk_gen_feature_inventory.py`/`vk_gen_extension_inventory.py` with the same inputs `Vulkan14FeatureInventory.md`/`VulkanExtensionInventory.md` were generated from and diffs each against its doc's committed table, naming the specific drifted row(s) rather than only "something changed" -- automating a check every prior session performed by hand and recorded as unverified prose. The "byte/image comparisons"/named-CTS-failure piece turned out to already exist: `vk_cts_reconcile.py`'s `--baseline-qpa` comparison (built well before this roadmap, for `ENV6`-era CTS triage) already diffs two QPA runs' actual per-case statuses, not aggregate totals, and dEQP-VK's own cases already perform the underlying byte/image comparisons -- there was no new mechanism to build there, only to recognize it already satisfies this exit evidence. The new script is not a `check-feme` build target (it needs a real external `vk.xml` not guaranteed present in every build environment); instead it is covered by its own `check-feme` lit test (`run-check-feme-capability-manifest.test`) against a fake-generator fixture, and documented as a manual gate alongside each inventory doc's own "regenerate after changing" instructions. | `check-feme-capability-manifest.py` reports both inventories "unchanged" against their current committed tables; a deliberate single-row edit (reverted before commit) was correctly reported as drifted, naming that exact row. `run-check-feme-capability-manifest.test` passes, exercising both the "unchanged" and "drifted" paths against a fake generator. `check-feme` 3,979 discovered/3,954 Passed/15 Skipped/10 Unsupported, zero failures. No production code changed, so no CTS re-run was needed; `vk_cts_reconcile.py`'s pre-existing `--baseline-qpa` named-diff capability was verified by reading its own source and `.instructions.md`'s CTS-triage notes, not re-tested here. |

`WS2` is now **closed** with no further lettered rows: its third original
piece, command execution/CPU-draw-worker paths (`makeSubmissionTask`'s
wait/execute/signal closure and `Fence`-signal closure in `Sync.cpp`, and
`executeCommandBuffer`'s dispatch loop in `CommandBuffer.cpp`), was
re-examined directly (not just by inference from `WS2(a)`/`WS2(b)`'s own
scope notes) and found to have no portable kernel left to extract after
`WS2(a)`'s task-runner and `WS2(b)`'s retained-work-storage pieces are
both already out: `makeSubmissionTask`'s closure body is built entirely
from Vulkan-specific types (`Device`, `CommandBuffer`, `SemaphoreOp`,
`Fence`, `VkResult`) with no generic task-dispatch mechanics left inside
it, and `executeCommandBuffer`'s dispatch loop is inseparable from bound
pipeline/descriptor-set/push-constant/graphics state -- genuine command
execution semantics, not task-dispatch machinery `FeMeExecution` should
own. This closes the open question `WS2(a)`/`WS2(b)`'s own exit-evidence
notes both carried forward.

`WS3` is now also **closed** with no further lettered rows: `WS3(a)`'s
`check-feme-shared-core` and `WS3(b)`'s `check-feme-capability-manifest`
together cover every piece of the original row's exit-evidence text
("`check-feme`, affected CTS groups, byte/image comparisons and
unchanged capability manifests; compare named failures, not only pass
totals") -- the test-subset/named-gtest-failure half, the
capability-manifest-drift half, and (via the pre-existing
`vk_cts_reconcile.py`) the named-CTS-failure half.

Separate mechanical extraction from new behavior. First preserve the Vulkan
callers and test results, then add a small D3D consumer. Do not combine a file
move, scheduler rewrite, ABI change, and new feature in one commit.

## Direct3D milestones

### W0: Integration and test feasibility

Depends on no shared refactoring. Its output is a written decision and a
throwaway-capable prototype, not an adapter compliance claim.

| Step | Work and acceptance |
|---|---|
| ~~W0(a)~~ | Exact OS/SDK/runtime/DDI configurations and reference controls are recorded. Historical host/container routing plus the native ARM64 compiler-backed device prove opening, negotiation and teardown through the selected WARP identity and unmodified kernel services. Installed-driver qualification is outside the selected contract. |
| ~~W0(b)~~ | ~~Product/compatibility decision.~~ User decision (2026-11-17): select a WARP-compatible application-local UMD drop-in using Microsoft's WARP identity/device IDs and relying on its existing, unmodified kernel-mode driver. Do not add a kernel driver, replace system WARP binaries, or build an application-local COM/DXGI runtime. "Drop-in" is limited to the selected application-local packaging/selection path; the existing probe proves routing but not a working resource/device contract or universal transparent substitution. On 2026-11-27, the user explicitly approved aligning with the WARP ABI to reuse the existing kernel driver. Do not copy Microsoft implementation code, use private ordinal 199, or modify system drivers/binaries. See [decision and limits](W0WindowsIntegrationProbe.md#w0b-decision-warp-compatible-application-local-umd). |
| ~~W0(c)~~ | ~~Classify the local test corpus: public black-box tests, WARP-private/white-box tests, DXBC/DXIL inputs, optional/preview features, display/HLK dependencies. Determine required legacy shader support from the selected contract. Review source/test redistribution permissions before reuse; author LLVM-owned focused tests from public contracts.~~ Completed 2026-11-27: corpus categories and redistribution scope are documented, the required SM 5.1 input obligation is established, and LLVM-owned focused translation/reference tests exercise the public contract. Full implementation coverage remains in W1-W4. See [W0DirectXTestCorpusClassification.md](W0DirectXTestCorpusClassification.md). |
| ~~W0(d)~~ | The strict owned-device runner checks WARP identity/LUID separately from UMD/compiler paths, compiler revision, native artifact lifetimes, application resources and cleanup. Independent system-WARP buffer and prior copy/fence controls pass; reference results remain oracle evidence only. |
| ~~W0(e)~~ | ~~Measure the no-install host integration paths: inbox/Agility runtime and reference-WARP versions, `CreateSoftwareAdapter`, executable-local WARP substitution, and an LLVM-owned rejection stub with DDI entry-point counters. Run an applicable public-API WARP queue/fence test.~~ Completed 2026-11-06; evidence and reproduction instructions in [W0WindowsIntegrationProbe.md](W0WindowsIntegrationProbe.md). This closes measurements only, not FeMe device creation. |
| ~~W0(f)~~ | ~~Container-first user-mode proof: build the standalone probe in the Windows container; run all four CTest cases and record OS/kit/runtime/WARP identities and exact outcomes before implementation. Verify reference WARP and the expected pre-DDI stub rejection; do not substitute host results.~~ Completed 2026-11-06; container evidence, an extended NuGet-WARP/Agility-core matrix, and reproduction instructions are in [W0WindowsIntegrationProbe.md](W0WindowsIntegrationProbe.md#container-measurements). All four CTest cases passed with no discrepancy from the host measurements. This closes the container measurement step only -- it is not FeMe DDI negotiation; `W0(g)` below carries that forward. |
| ~~W0(g)~~ | The supported 0072 boundary and measured 0070/0071 rejection are resolved. Genuine FeMe initialization shaders/pipelines and typed device objects now enable stock-runtime device creation, application KMD buffer allocation/map/residency/eviction, provenance and complete cleanup. [Closure evidence](W0WindowsIntegrationProbe.md#w0-closure-compiler-backed-device-and-application-buffer). |
| ~~W0(h)~~ | ~~Bounded alternative-B investigation: isolate reference forwarding, named-export forwarding, ordinal-199 forwarding, bare owned DDI and owned adapter-table cases; compare WARP selection with generic software-adapter rejection; build/test inside the container and verify inbox/Agility runtime paths.~~ Completed 2026-11-06: owned open/query/close needs neither private ordinal nor forwarding at this stage. Explicit preloading retains diagnostic counters; a debugger also proves executable-local entry without preloading. [Evidence, exact counters and remaining limits](W0WindowsIntegrationProbe.md#alternative-b-application-local-warp-ddi-routing). No real FeMe device or supported DDI is claimed; the selected WARP-compatible product contract does not imply a functioning drop-in yet. |

The following paragraphs preserve the **historical bring-up sequence**, not
the current W0 state. At that earlier point W0(a) and W0(d) were partially done.
W0(e) supplied the host
version/loading measurements, W0(f) supplies the matching container
measurements, and both supply W0(d)'s reference-test evidence. W0(h) adds
OS-routed owned DDI evidence, including version/capability queries and close,
but still under Microsoft's existing adapter identity. W0(b)'s product choice
is closed; its 2026-11-27 private-ABI sign-off now allows the owned prototype
to align with WARP's existing kernel contract. W0(g)'s supported DDI/device/
thunk work remains open.
Answering the two public `D3D12DDICAPS_TYPE` capability queries truthfully
let `CreateDevice` be reached with both thunk-service pointer families
populated, and one user-mode diagnostic callback was called successfully.
The kernel-routed allocation/residency callbacks remain untested, and the
audit stub is not a working device or proof that WARP's kernel-mode driver
accepts FeMe's resource contract.
The [strict negotiation and versioned callback follow-up](W0WindowsIntegrationProbe.md#w0g-strict-negotiation-gates-and-versioned-callback-audit-vm)
now gates the expected rejection/`CreateDevice` stage, exact negotiated DDI,
owned-module identity, and successful diagnostic callback completion.
The 0070/0071 rejection also reproduces natively on ARM64 with inbox and
Agility 619, so it is not limited to x64 emulation; its exact cause remains
unknown. The public 0022-and-later core-layer callback table supplies
allocation/deallocation entries even when the legacy KT entries are null.
These entries are audited, not invoked; this is not resource-lifecycle
evidence or closure of W0(g).
The 2026-11-26 native ARM64 six-version LIT rerun passes 28/28 tests and
asserts this allocation callback-table split: the legacy pair is present for
0010, while 0022 and later expose the core-layer pair. Pointer presence is
still not a valid resource allocation contract. An isolated 0010 device-only
experiment returned `S_OK` from `CreateDevice` after initializing driver
private storage, but `D3D12CreateDevice(11_0)` returned
`DXGI_ERROR_DRIVER_INTERNAL_ERROR`; `FillDDITable` was never called, and
runtime cleanup called `DestroyDevice`. The experimental path was removed:
it did not establish a working device and is not evidence that the public
contract is impossible or that private ABI is required.
Microsoft's public
[`PFND3D12DDI_CREATEDEVICE_0003` contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_createdevice_0003)
describes the callback as creating a graphics context; the experiment did not
implement one. See the [device-only experiment notes](W0WindowsIntegrationProbe.md#w0g-allocation-callback-table-assertions-and-device-only-experiment-vm-2026-11-26)
for why its failure cannot establish the behavior of a complete public DDI.
The subsequent [public paging-queue lifecycle probe](W0WindowsIntegrationProbe.md#w0g-public-kernel-paging-queue-lifecycle-vm)
does invoke the KT create/destroy paging-queue pair: both return `S_OK`,
with valid queue/sync handles and a fence mapping, on x64 inbox, native
ARM64 inbox and native Agility 619 at DDIs 0010/0022/0072/0110.
The probe is opt-in and has strict outcome and mock failure/cleanup tests.
All standalone Windows probe suites now use LIT through the
`check-feme-windows-probes` build target, with no CTest registrations; see the
[runner correction and current validation](W0WindowsIntegrationProbe.md#w0g-lit-test-runner-correction).
This closes the pointer-only limitation for that pair, not W0(g): buffer/
texture allocation and residency through the runtime-owned device, and a
real owned D3D12 device, are still unproven. The 0070/0071 rejection remains
unexplained.
The separate [public KMT standard-allocation control](W0WindowsIntegrationProbe.md#w0g-public-kmt-standard-allocation-and-residency-control-vm)
now opens the selected WARP LUID, creates a separate KMT device and a 64 KiB
existing-heap allocation without private driver data, makes it resident,
waits for its paging fence, evicts it and tears everything down. This
passes on native ARM64 and x64, with strict status/output checks and mock
failure/cleanup coverage. It establishes a public OS allocation/residency
control, not integration with FeMe's runtime-owned allocation callbacks,
an owned D3D12 heap/resource or closure of W0(g). No transfer between those
devices is implemented; their handles must not be interchanged.
The [reference buffer-copy oracle](W0WindowsIntegrationProbe.md#w0d-public-buffer-copy-and-readback-oracle-vm)
now verifies an ordinary default heap/placed buffer, upload/readback
resources, copy-list submission, fence completion and all 65,536 result
bytes on x64 inbox, native ARM64 inbox and native Agility 619. This supplies
W0(d)'s resource-data reference test for the future W1(a) heap/buffer path,
not FeMe execution or a bridge from the separate KMT device. Both reference
entry paths and nine CPU validation controls run through LIT.
The [public GPU VA reservation investigation](W0WindowsIntegrationProbe.md#w0g-public-gpu-va-reservation-boundary-vm)
does not supply the missing allocation path: a 64 KiB unmapped reservation
through the runtime-owned KT callback returns `E_INVALIDARG` on x64 inbox,
native inbox and native Agility 619. A separate public KMT diagnostic reports
`GpuMmuSupported=0`, `IoMmuSupported=1` and also rejects the reservation.
Strict LIT gates distinguish this measured rejection from successful
reserve/free; only mocks exercise successful free and its failure paths.
Do not substitute GpuMmu address-space management for an audited WARP
CPU-memory/resource contract or infer that all public integration is blocked.
The [runtime-owned monitored-fence lifecycle](W0WindowsIntegrationProbe.md#w0g-runtime-owned-monitored-fence-cpu-lifecycle-vm)
now succeeds on all three configurations at DDIs 0010/0022/0072/0110:
create an initially-zero fence, register a pending CPU event wait, signal
value 7 through the CPU callback, observe event completion and the read-only
mapped value, then destroy the object. Strict LIT checks and 26 mock
scenarios cover this independent synchronization service, not a real FeMe
fence/device or allocation. The public IoMmu contract still requires VidMm
allocation; shared CPU addresses do not justify bypassing it with
`VirtualAlloc` alone. W0(g)'s resource/device gate remains open.
The [WARP-private adapter-info query](W0WindowsIntegrationProbe.md#w0g-warp-private-adapter-info-query-vm-2026-11-27)
now succeeds through the runtime callback on the ARM64 VM (version 2,
WDDM value 12800, driver-capability mask `0x1`). This verifies only the
private adapter-info query ABI. A separate opt-in probe also creates and
destroys a WARP context through the runtime's kernel callbacks using the
private context-buffer payload; the returned context handle is valid, its
private pointers remain intact, and the kernel returns a nonzero command
buffer size. This verifies context lifecycle compatibility, not a D3D12
device: the default bootstrap still returns `E_NOTIMPL`; the opt-in persistent
device attempt returns `S_OK` from `CreateDevice`, but the runtime rejects it
before `FillDDITable`. Runtime-owned resource allocation/residency remain
unimplemented. W0 is still blocked.
The negative public general-provider search and the successful WARP-specific
route are different findings; do not classify all further research as blocked.
Installed-path evaluation remains separate. No driver installation, signing
changes, system-DLL replacement or reboot was performed on host or container.

The persistent-context follow-up returns `S_OK` from the prototype's
`CreateDevice` after creating and retaining a WARP context in aligned
driver-private storage. The initial DDI 0010 attempt was rejected before
`FillDDITable`. The follow-up advertises WARP's DDI 0072 and also retains a
kernel paging queue. Its `DriverCaps=0x1` has `FullWddmDevice` and
`SupportsVirtualGpu` clear under WARP's published bit layout, so the probe now
matches WARP's non-SoftGPU path: the version escape returns version 2, then the
preferred-node escape returns a runtime-selected ordinal and engine affinity
1. The selected node and effective affinity are supplied to context creation.
The probe then sends `InitContextVirtual2` (escape ID 7) with the returned
kernel context handle and command-buffer mapping. It allocates and locks the
returned 4096-byte DMA buffer through the D3D12 core-layer allocation callback,
creates and destroys a monitored fence, and sends the `InitDevice` escape;
each call and its teardown returns `S_OK`. It also answers the subsequently
observed D3D12 options and shader caps with baseline/no-optional-feature
values. Shader-model count/list negotiation now also succeeds. The direct
harness observes cap types 1074, 1006, 1004, 1012, and 1012, followed by
`GetOptionalDDITables` and `FillDDITable(DEVICE_CORE, 936 bytes)`. That table
is not implemented: its explicit `E_NOTIMPL` is the device-creation result.
The `os-routed-warp-device-context` test verifies the KMD
initialization/cleanup path and this precise table boundary.
This advances private KMD and internal allocation lifetime evidence, not a
D3D12 resource or usable device. A native debugger identified and verified the
fix for invalid zero wave-lane limits in the shader-cap response, even with
`WaveOps` disabled. Two-pass enumeration of the diagnostic SM 5.1 input profile
resolves the subsequent shader-model failure; this is not a shader-execution
claim. The genuine DDI tables and application resource lifecycle remain the
bring-up boundary. The focused shader-cap/model regressions and callback
fixtures pass (59/59), as does the
OS-routing suite (31/31); these are not a working-device claim.

The subsequent committed-buffer callback step implements twelve typed heap
and resource DDIs using WARP KMD allocations, retained descriptions,
thread-safe maps, kernel residency callbacks and explicit error paths. Its three fixtures
bring the standalone suite to 62/62; OS routing remains 31/31. These entries
are not yet published through the incomplete core table. The OS-routed
context probe additionally demonstrates a real internal 64-KiB KMD buffer
allocation/map/remap/teardown, but not an application-created resource. Stock-runtime
device/resource creation, execution and runner provenance remain open;
direct callback fixtures do not close W0. See
[owned-buffer evidence](W0WindowsIntegrationProbe.md#w0g-follow-up-owned-committed-buffer-callbacks).

The opt-in `warp-prototype` continuation negotiates the required 0072 table
layouts (117 core entries, 67 command-list entries, queue and extended-feature
tables) and all fourteen observed capability queries. Typed unavailable
operations report errors; no queue or command execution is claimed. Empty
root signatures and null-stage shader objects have owned, counted lifetimes.
Stock D3D12 then requests a non-null executable shader during device
initialization. That request is deliberately rejected through `SetErrorCb`,
yielding `DXGI_ERROR_DEVICE_REMOVED`; it is not bypassed with an opaque shader
handle or reference execution. The strict OS test requires this exact failure,
table publication, successful caps, owned-module/lifecycle counters and complete
KMD/object teardown. The unchanged context-only variant still verifies the
earlier core-table refusal. The callback suite passes 64/64 and the OS suite
34/34; the latter also includes an independent reference-WARP upload-buffer
allocation/map/remap/eviction/residency test. These are diagnostic and oracle
results, not a usable FeMe device. W0 remains open: shader/pipeline initialization
is now a measured prerequisite of its device/resource/provenance exit gates.
The full `check-feme` gate passes 4,395 tests (15 skipped, 10 unsupported) after
verifying the application-local FeMe Vulkan ICD in the launching shell.
Assertions/caching remain enabled and precompiled headers disabled.

`W0(c)`'s test-corpus and compatibility-scope work is **complete**, recorded in
[W0DirectXTestCorpusClassification.md](W0DirectXTestCorpusClassification.md):
the local test corpus is classified into the five named categories (public
black-box, WARP-private/white-box, DXBC/DXIL-input, optional/preview-feature,
display/HLK-dependency), and source/test redistribution permissions are
reviewed and recorded there. The DXBC/DXIL-input category's one-by-one
triage is now complete (2026-11-06): of the ten candidate files, nine
(`BasicAPI.cpp`, `GBVExecuteIndirect.cpp`, `Library.cpp`, `MultiGPU.cpp`,
`PipelineStateObject.cpp`, `Raytracing.cpp`, `ResourceBinding.cpp`,
`ShaderRootSig.cpp`, `util.{cpp,h}`) are confirmed DXBC-input (hardcoded DXBC
blobs, `D3DCompile` calls with legacy `vs`/`ps_4_0`/`5_0`/`5_1` profiles, or
direct DXBC-container parsing); only `pch.hpp` is merely DXBC-adjacent (a
header include, no blob or parsing logic of its own).
`ResourceBinding.cpp`'s explicit `bTestDXBCShaders` flag is the strongest
evidence that WARP's own suite treats DXBC shader-model support as a
first-class, deliberately dual-tested compatibility surface rather than an
incidental one. The [public-contract and real-FXC audit](W0DirectXTestCorpusClassification.md#legacy-shader-compatibility-audit-vm-2026-11-18)
now establishes the SM 5.1 input obligation and tests original HLSL compiled
as `cs_5_0`/`cs_5_1`, including a nonzero register space. Import/translation
passes and the audit fixed dropped compute thread-group metadata, with
portable LIT regression coverage. The
[legacy raw-buffer export follow-up](W0DirectXTestCorpusClassification.md#legacy-raw-buffer-dxil-export-follow-up-2026-11-20)
fixes the unraised legacy resource call and unused-coordinate encoding
behind the legalization failure. Both FXC profiles now export DXIL, with
LIT payload re-import/LLVM verification and arithmetic, binding and
thread-group assertions; 171 related regressions pass. The
[reference compute oracle](W0WindowsIntegrationProbe.md#w0d-legacy-compute-dispatchreadback-oracle-vm-2026-11-20)
now executes both profiles as FXC DXBC and SDK-validated FeMe DXIL,
checking 256 scalar results and the entire 64 KiB output/guard buffer.
It fixed leaked private metadata and validator/PSV version mismatch;
bare DXIL export is still rejected and requires public SDK validation.
The ARM64 inbox, x64 inbox and ARM64 Agility 619 LIT matrices each pass
40/40. Owned-DDI/PSO execution, broader bindings and all-stage coverage
remain under the existing W1/W2/W3/W4 gates. This closes W0(c)'s inventory,
redistribution, scope, and focused-test acceptance; it does not claim complete
legacy compatibility or an owned FeMe device pass.
LLVM-owned reference tests now exist in the
standalone probe, but owned-DDI FeMe execution tests still need the prototype/runner
from `W0(g)`/`W1(a)`. The W0(b) product choice is closed, but these
implementation dependencies still block execution evidence, not a
blanket host/VM blocker. Device-execution and full-stage-coverage dependencies
remain in W0/W1 and W3/W4; they do not leave W0(c)'s corpus classification or
compatibility-scope decision open.

`W0(d)`'s future-runner WARP-identity and FeMe-module-provenance assertion
is also recorded in that document. The strict owned-shim audit now checks
adapter identity, loaded-module handle identity and absence of reference
forwarding, but no real FeMe device/build-provenance pairing exists yet.
W0(e)/W0(f)'s
standalone runner implements reference-WARP identity checking and the
public queue/fence oracle test in both the host and the container. The VM
follow-up adds the byte-exact buffer-copy/readback oracle described above. It cannot
yet verify a real FeMe module/device pairing; the selected WARP-compatible
path is no longer blocked on a product-choice gate.

### Direct3D shared-plan implementation progress (2026-11-26)

The portable `FeMeDirect3D` library now contains checked plans for root
signatures, descriptor heaps, texture/buffer resource layouts, legacy and UAV
barriers, graphics PSO/raster/OM state, Feature Level 12_2 advanced options,
DXR 1.1 bounds, presentation/shared-fence contracts, and FL 12_2 capability
gating. These plans compile in the in-tree Windows build and are covered by
65 passing `FeMeDirect3DTests` unit cases. W1-specific progress adds checked
direct/compute/copy queue policy, requested wave-size bounds, thread-group/
dispatch overflow arithmetic, repeated dispatch, buffer-copy ranges and
monotonic fence targets, typed object close/reset/replay and pending-work
rules. W2 adds heap alignment, placed-resource bounds, residency budgets and image
copy-region validation;
W3 adds indexed/indirect draws, viewport/scissor, and IA layout validation;
W4 adds mesh/amplification dispatch; W5 adds
BLAS/TLAS build and compaction/update policies; W6 adds enhanced split/barrier
subresource ranges; W7 adds conformance release gating. These remain plan
contracts, not a working D3D12 device or queue.

This is implementation progress, not milestone closure: it does not create a
D3D12 device, heap/resource, command queue, PSO, renderer, ray dispatcher,
swap chain, or conformance result. W1 remains blocked on a real owned D3D12
UMD/device contract and W3-W7 remain blocked on their API/device and execution
frontends. The existing public-D3D matrix remains audit evidence only.

### ~~W1: Objects and first headless compute~~

Depends on the selected W0 integration proof (W0(a)/W0(g)) and WS2; reuses
existing `CompiledStage` and artifact reflection. Pending installed-driver,
display or HLK evaluation does not block
user-mode headless W1 once the selected boundary is proven.

| Step | Work and acceptance |
|---|---|
| ~~W1(a)~~ | Complete: optional build/export target, owned headless objects, checked errors/lifetimes, pending teardown and DXC/Vulkan coexistence. See [closure evidence](#w1-closure-owned-kernel-ordered-headless-compute). |
| ~~W1(b)~~ | Complete: owned resource-free and grouped DXIL/DXBC compute, raw-buffer accumulation, scalar/WARP controls, copies, fences, concurrent native PSOs and retained code. |
| ~~W1(c)~~ | Complete: generated v1 internal inventory, SDK/test mapping, actual four-lane wave queries and separate native requested-width tests. No complete lower feature level is claimed. |

The dated prerequisite entries below are historical. Their open-milestone
and `CreateDevice = E_NOTIMPL` statements describe those checkpoints, not
the current compiler-backed W0/W1 implementation.

W1(b) prerequisite progress (2026-11-20): the
[grouped SM6 oracle](W0WindowsIntegrationProbe.md#w1b-grouped-sm6-compute-oracle-vm-2026-11-20)
executes original DXC and SDK-validated FeMe-re-emitted DXIL with
`(8,4,2)` threads across `(2,2,2)` groups, 3-D IDs, shared-memory exchange
and three group barriers. It verifies 512 results and every byte of the
64 KiB output/guard buffer. LLVM DXIL preparation now removes the modern
GUID metadata added when reading older bitcode, with a portable regression
that preserves debug information. The three reference-runtime LIT matrices
passed 59/59 at that checkpoint. The
[legacy grouped follow-up](W0WindowsIntegrationProbe.md#w1b-legacy-grouped-compute-follow-up-vm-2026-11-20)
now translates raw/structured TGSM declarations and accesses plus DXBC
synchronization flags. Original FXC `cs_5_0`/`cs_5_1` shaders and their
SDK-validated FeMe DXIL execute the same grouped oracle through both public
adapter paths; all three expanded reference-runtime LIT matrices pass 67/67.
Nonstandard group-UAV/thread-only barrier modes translate to LLVM IR but
remain explicitly unsupported for DXIL export rather than asserting.
The [partial-wave follow-up](W0WindowsIntegrationProbe.md#w1b-partial-wave-policy-and-repeated-compute-oracle-vm-2026-11-20)
now queries the public runtime's wave bounds and executes a 30-thread
`(5,3,2)` group across `(3,2,1)` groups. All three reference runtimes report
and produce four-lane waves, with six partial waves per dispatch. The
oracle reconstructs membership without assuming local-thread/lane ordering,
checks wave reductions/first-lane identity and every output/guard byte,
and verifies three dispatches using the same PSO/resources and reset
allocator/list, reinitializing output before each dispatch.
DXIL import now raises `WaveReadLaneFirst`; the expanded reference LIT
matrices each pass 99/99. This establishes reference-only wave-policy,
partial-wave and sequential reuse evidence, not an owned wave policy or
requested-wave-size support. Concurrent owned PSO/context lifetimes and
owned execution remain unproven. The
[FeMe CPU follow-up](W0WindowsIntegrationProbe.md#w1b-feme-cpu-partial-wave-execution-vm-2026-11-20)
now runs that same original DXC and re-emitted DXIL shader through
`feme-run` at widths 4/8/16/32, using the identical wave-membership,
scalar-value and full-buffer guard oracle. It fixes dedicated
`WaveReadLaneFirst` CPU uniformity/widening/lowering, including vector
operands, divergent-region masks and empty masks. Six partial waves are
verified at every selected width. The combined reference/CPU LIT matrices
pass 130/130 each; the rebuilt complete suite passes 4,000 tests with zero
failures. This proves FeMe's portable compiler/executor behavior, not an
owned D3D12 PSO/device, requested D3D wave-size attributes or concurrent
owned lifetimes. W1(b) stays open, and owned `CreateDevice` remains
deliberately `E_NOTIMPL`.

The [retained CPU execution follow-up](W0WindowsIntegrationProbe.md#w1b-retained-cpu-dispatch-and-compilation-context-lifetimes-vm-2026-11-20)
adds `feme-run --repeat=3`: each of those sixteen CPU cases now compiles
once and validates all three completed dispatches, keeping code, the
worker pool and resource storage alive. Stateful JIT/reference/AOT tests
reject skipped dispatches, stale snapshots and implicit resource resets;
a real DXC seven-thread shader checks previous-output exchange across
full/partial waves with a load-bearing group barrier. Independent stages
also compile concurrently at widths 4/8, outlive their compilation
contexts, and reuse prepared arguments for concurrent guarded execution.
All three Windows LIT matrices still pass 130/130, now including 48 CPU
dispatch readbacks each; the full suite passes 4,003 tests with zero
failures. These are portable compiled-stage lifetime/reuse prerequisites,
not concurrent D3D12 PSO compilation, pending-command teardown or owned
command-list/fence replay. W1(a)/W1(b) and owned `CreateDevice` remain open.

The [legacy CPU follow-up](W0WindowsIntegrationProbe.md#w1b-legacy-dxbc-cpu-execution-vm-2026-11-20)
now accepts original FXC DXBC in `feme-run`, sharing container detection
with `feme::Driver` and reusing DXSA translation plus DXIL raising. The
real pilot exposed missing CPU integer multiply-add normalization; both
SIMD and scalar-reference paths now reuse the shared DXIL intrinsic
expansion, with wrapping-overflow regression coverage. Twenty-four CPU
cases execute raw/grouped SM5.0/5.1 originals and re-emitted DXIL at widths
4/8, including SM5.1 spaces 0/7. Every case validates three complete
64 KiB readbacks with the same scalar/grouped WARP oracle. All three
expanded LIT matrices pass 158/158; FXC-only and default configurations
pass 103/103 and 82/82. The rebuilt full suite with FXC enabled passes
4,010 tests with zero failures, and both capability inventories reproduce
unchanged. This advances W1(b)'s legacy compute implementation,
not general legacy/all-stage compatibility or owned D3D12 execution.
W0(g), W1(a) and W1(b) remain open.

### W2: Binding, resources, and synchronization

Depends on W1 and WS0-WS1. General CBVs and unbounded/non-uniform binding are
compiler prerequisites, not work that a DDI wrapper can hide.

| Step | Work and acceptance |
|---|---|
| W2(a) | Root Signature 1.0/1.1 parsing and immutable binding plans: register class/space/range, visibility, offsets, constants, root descriptors, tables and static samplers. Replace use-inferred cbuffer promotion with an explicit root-layout mapping; test multiple CBVs, overlapping register numbers of different classes, arrays, dynamic indices and non-32-bit accesses. |
| W2(b) | Descriptor creation/copies, execution-time preparation, volatility/static promises, unbounded and per-lane non-uniform ranges, UAV counters/atomics, and GPU-VA-to-bounded-allocation lookup. Keep bounds checks; never treat an arbitrary GPU VA as a trusted CPU pointer. Test updates after recording, heap rebinding, null/OOB descriptors, aliasing and allocation retention. |
| W2(c) | Committed/placed/reserved resources, residency/budgets, typeless view compatibility, planes/subresources, texture copy footprints and shared image/sampler preparation. Test D3D row/placement alignment separately from internal storage; exercise BC, sRGB, integer, depth/stencil and multisample operations individually. |
| W2(d) | Queue-ordered copies/dispatch/indirect commands, legacy transitions including promotion/decay and split/alias/UAV barriers, queries/predication, and host/queue fence events. Preserve the dependency model needed by enhanced barriers. Test cross-queue progress, decreasing fence values, replay, timeout/removal wakeup, and indirect argument overflow. |

#### Static sampler filter-mode acceptance decision (2026-12-02)

The user accepted option 2: for the application-local UMD using unmodified
D3D12, static-sampler filter-mode mismatches are outside W2's clean-refusal
guarantee. This applies to regular shaders with comparison static filters and
comparison shaders with regular static filters, for Root Signature 1.0/1.1.
It supersedes the unresolved acceptance decision in the historical
runtime-policy investigation below.

Correct execution of supported matching configurations remains required.
Other root-validation and clean-refusal requirements are unchanged. Retain
the eight isolated mismatch diagnostics and their measured outcomes: stock
WARP admits the PSOs, while FeMe rejection produces device removal. Device
removal is not clean rejection; the diagnostics do not establish supported
mismatched execution or reference parity, and these PSOs are not dispatched.
No implementation or diagnostic expectation changes accompany this decision.

The mismatch clean-refusal gate is removed from W2 acceptance, not counted as
an implementation success. W2 remains in progress: other binding,
descriptor/counter/atomic, resource/sharing/residency and synchronization
acceptance gates still need completion.

#### MIN/MAX descriptor diagnostic capability contract (2026-12-07)

The debug-layer follow-up supersedes the earlier attribution of native
MIN/MAX descriptor removal to an unresolved UMD execution path. FeMe's
public D3D12_OPTIONS query reports TiledResourcesTier0; stock reports
Tier3. Both 2D/array owned diagnostics finish initial copies, three
barrier maps/transitions and completion signaling successfully. The
first MINIMUM_ANISOTROPIC CreateSampler immediately sets the public
device-removal reason to DXGI_ERROR_INVALID_CALL (0x887a0001). The debug
layer explicitly requires TiledResourcesTier2+ for MINIMUM/MAXIMUM
filters. Neither invalid MIN/MAX call enters the FeMe sampler DDI;
only the initial two point-sampler calls do. The next Ready fence
becomes UINT64_MAX after these invalid calls, causing the later
queue-level 0x887a0005.

The existing Tier0 advertisement is unchanged. This workload is outside
the capability-compliant public contract, not a new exclusion from
valid-operation clean refusal. Static-root admission/execution observed
earlier does not establish support for a feature the device does not
advertise. The separate shared-runtime reduction unit tests remain
valid internal evidence, not public MIN/MAX acceptance. Do not advertise
tiled Tier2 without implementing its full resource obligations.

Stock Tier3 creates all sampler descriptors successfully, but its
footprint still disagrees with the proposed scalar oracle; that remains
an independent limitation, not measured output to bless as expected.
Retained logs: `build-rel\w2-minmax-debug.log` and
`build-rel\w2-minmax-capability-{2d,2d-array}-{owned,reference}.log`.
The reproducer patch is
`build-rel\w2-minmax-capability-diagnostic.patch`; the causal/count
audit is `build-rel\w2-minmax-contract-audit.log`. Expected-invalid
diagnostic audit success is not passing acceptance.

All production/probe instrumentation and debug-layer setup are restored
byte-for-byte. Only documentation and this capability-scope clarification
persist; no new profile, capability, registration or acceptance gate.
No new full suite is needed for this documentation-only result; existing
profile207 evidence remains pinned to its validated code. W2 remains
incomplete on its existing foreign-sharing, isolated-host residency and
remaining admitted-operation prerequisites.

#### Checkpoint292 reusable admitted worker supervisor

Move the actual HRESULT transaction into FeMeWarpCompilerSupervisor. Its
caller supplies an admitted artifact, explicit worker path/private-transfer
adapter and scoped completion/packet/ready callbacks. Keep owner creation,
native default identity, executable-relative worker discovery, fixture
execution/oracles, missing-symbol injection and diagnostic mode interpretation
in the test facade. Startup image ownership now captures caller callbacks/
transfer/cleanup accounting, including inspection extensions and nested
dependency references. Shared typed native retirement preserves query errors
and deadlines; the legacy test wrapper delegates to it.

Keep per-job cleanup accounting even without an external counter. Otherwise
successful work returns E_FAIL after cleanup failure; earlier primary failures
win, and native diagnostics remain explicit. Merge local counts into an
optional caller counter after all job resources retire. Artifact completion
may consume ownership; shared reply/accounting references remain callback-scoped.
Caller input/path/context/counter lifetimes are explicit. Suspended root-image
identification uses the supplied leaf name with Windows case-insensitive
comparison; loaded image identities are still checked against pinned files.

Six direct invalid requests prove rejection before any callback admission.
Two actual generic caller-owned jobs, without an external counter, prove
cleanup-only E_FAIL and primary E_ABORT preservation under native close
failure; explicitly restore the import, close the captured handle and check
ledger restoration. Existing eleven typed/sealed cases and startup/window
controls pass in the three-file focused run,5.94s. The core and startup
ownership have no bootstrap-ledger/test-global/fixture/compiler dependency.

Reject malformed positive ready/packet callback results with E_UNEXPECTED,
matching the existing exact-S_OK transaction/callback contract. Two further
real counter-free jobs exercise both callback paths under native cleanup
failure, preserving the primary error and restoring imports/handles/charges.
Focused three files pass5.31s.

Clean44e1883e56d1 passes native16/211.90s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Exact runtime-only links now include
FeMeWarpCompilerSupervisor, without compiler/IR/ORC/Object; the window link
and compiler exports remain unchanged. Standalone controls and matching
main/package DLL hashes/source provenance pass. Actual same-shell FeMe
check-feme passes4595 expanded/1512 physical cases in620.37s,15 skipped/
10 unsupported, exact291 names. Preserve build-rel\w2-v292-* and session292
prepare/audit/validator/extraction artifacts. The later c7181daf626b callback
correction has its own focused three-file5.31s result; do not relabel the
clean44e1883e56d1 comprehensive result as validation of a later revision.

This retains the experimental compute worker policy, not production shader
limits or complete admission. Production packaging, module-relative discovery,
all supported shader stages, actual frontend routing and remaining W2
construction/stack/address/loader/public quota/operation/refusal gates remain
open. No ABI/protocol/profile or selected policy changes.

#### Checkpoint299 shared borrowed serialized-root validation

Add RootSignatureView to FeMeDXILBindingRuntime. Decode validated raw RTS0
bytes on demand without records, scratch or allocated diagnostics; failures
carry static messages and clear output. The owner must retain unchanged source.
Move raw framing and structural rules from RootBindingPlan::parse into this
shared decoder; the owned parser copies all fields through the validated view.
Keep the original strict LLVMObject container reader unchanged.

Preserve 1.0/1.1 parameter/range/sampler enums, flags,64-DWORD cost, visibility,
APPEND and overflow checks, mixed-table and cross-class slot conflicts,
register overlap and static-sampler conflicts. Same-class table-slot aliases,
unbounded ranges with explicit following offsets, noncontiguous/backward data
and sampler-before-parameter storage stay supported. The internal C++ cursor
carries resolved table offset so projection remains linear; pairwise structural
checks do not add prefix rescans. No public/wire ABI or profile changes.

All37 root unit cases pass, including four new borrowed cases: all-field
owned conversion for both versions, borrowed source lifetime and reset,
coverage/sampler/root-descriptor semantics and300-row APPEND traversal with
table reset. Existing error/prefix controls also run the borrowed decoder.
The compiler-free isolation executable directly executes both versions,
complete-coverage acceptance/refusal, all truncated prefixes, unknown flags
and cleared failure output. Focused root/isolation/raw-vertex/DXIL-vertex/
general controls pass5/54.90s. The decoder object's undefined dependencies
are only BinaryFormat enum checks and assertion/security helpers, with no
allocation, compiler/IR or Object entry point.

This is raw decoding, not removal of the public serialized-root export's
container-reader dependency. Production frontend routing, complete
construction/address/stack/loader admission, public quota/operation/refusal
and all remaining W2 acceptance gates stay open.

#### Checkpoint298 compiler-free graphics runtime exports

Extract Pipeline.cpp/ImageFixture.cpp into FeMeGraphicsRuntime, retaining
compiler/IR readers in FeMeGraphics. The new leaf links CPU runtime and LLVM
Support, not FeMeCore/LLVMCore. Move public vertex pipeline creation/destruction
and UAV clear packing from WarpShaderCompiler.cpp into WarpShaderRuntime.cpp.
The existing runtime object remains referenced by compiler construction, so
the public DLL still exports these entry points without whole-archive tricks.

The zero-color-attachment vertex pipeline formerly used the generic
constructor's default one-element blend vector, outside its owner admission.
Pass explicit empty blend storage and retain the owner lease through object
deallocation. No color attachment could consume that unused blend state.
Keep public ABI24, private protocol14, artifact20, signature9 and profile242.

Extend the existing compiler-free stage controls with invalid-descriptor
rejection before admission, original E_ABORT, callback snapshots and native
invocation after the shader wrapper and explicit SharedShader reference are
gone: only the public vertex pipeline retains storage. Check clear clamping,
ties-to-even, NaN normalization, untouched input and complete output guards;
an invalid integer/float combination leaves output unchanged and clears size.
Actual raw/DXIL transported vertex controls now also execute with pipeline-only
retained ownership after worker/wrapper retirement. Main build and focused
compute/isolation/raw-vertex/DXIL-vertex/general controls pass5/9.00s.
Production routing, serialized-root runtime extraction, complete admission and
public quota/operation/refusal gates remain open; this is not W2 closure.

Clean a936b3d2276b passes rebuilt main/package targets, native16/202.53s,
the additional DXIL vertex fixture/0.64s, ten compute/ten vertex service
cases, four direct stage cases, six metadata/six stage-kind checks and all32
signature tests. Actual check-feme passes4600 expanded/1513 unique physical
cases in587.75s,15 skipped/10 unsupported, preserving the exact297 names.
The same-shell Vulkan preflight identifies FeMe CPU Vulkan Device.
Static-link/import audits prove the isolation executable adds only
FeMeGraphicsRuntime, without compiler/IR/ORC/Object dependencies. All existing
public exports and matching compiler/worker package source/hash provenance
pass. No tracked changes occurred during validation. Preserve
build-rel\w2-v298-* and session298 validator/auditor artifacts.

#### Checkpoint297 admitted conventional-stage transport

Advance private protocol13 to14 with actual stage/native groups, declared
signature element count and invocation-mutex requirement. Keep public bridge24,
artifact20 and signature9 unchanged. Count-sized signature records and ID
sorting storage are included in the existing admitted metadata backing.
Check framing-derived count bounds and checked aligned extents before native
allocation, preserving original admission HRESULTs. Typed scratch lifetimes
and all backing retire with the artifact; copied wire bytes cannot reach
the scratch tail. Repeated validation re-decodes, not trusts cached views.

Generalize reflection/reply checks without relaxing compute's zero-element
signature, dimensional limits or guard. Match stage against the input program
kind before and after worker retirement, and match retained native groups
against final reflection/compute Info. Keep public noncompute groups zero
and retain actual native groups separately. Conventional noncompute original
requirements stay empty, matching compileStage. The public frontends create
non-reference stages; a nonzero invocation-mutex requirement is explicitly
rejected rather than silently discarded.

compileShaderWorker uses admitted generic adoption; the compute wrapper
rejects vertex input before admission. Reuse existing service failure controls
for original raw/DXIL vertices, executing retained native code with independent
float oracles and complete source/output guards after wrapper destruction.
Cover poisoned request/callback descriptors, E_ABORT/E_ACCESSDENIED admission,
late CloseHandle failure, primary-error precedence and exact retirement.
Six direct metadata cases cover non-OOM refusal, counted borrowed scratch,
duplicate IDs, enum/framing corruption and impossible pre-admission counts.
The admitted scratch crosses a physical allocation boundary even though the
wire metadata fits one block; both backing and callback bytes include growth.
Protocol checks exercise six conventional kinds and strict public Info.

The first vertex run exposed a second compute-only final-retirement check in
the supervisor; update both reply boundaries. Preserve the failing
build-rel\w2-v297-first-focused.log and subsequent successful focused logs.
Final focused compute/vertex/raw/DXIL/general controls pass5/15.92s.
This is actual transported vertex execution, not graphics PSO/rasterization
or production frontend routing. Other conventional-stage execution, complete
admission, public quota/operation/refusal and all remaining W2 gates stay open.

Clean71e02bfe649f is rebuilt in the main assertions-enabled cached/no-PCH
tree and the /W4 /WX package. Native16 pass215.09s; the additional DXIL vertex
case passes0.68s. Ten compute and ten transported vertex service cases,
six signature-storage cases, six stage-kind mappings, four direct stage
cases and all32 signature unit tests pass. Actual check-feme passes4600
expanded/1513 unique physical cases in595.93s,15 skipped/10 unsupported;
the exact296 names remain, with only Tools/warp-compiler-vertex.hlsl added.
The same-shell Vulkan preflight identifies FeMe CPU Vulkan Device.
Runtime-only static links/imports, allocation-free borrowed decoder
dependencies, unchanged public exports, and matching compiler/worker package
hashes/source revisions pass. Evidence remains in build-rel\w2-v297-* and
the session297 validator/auditor. No tracked changes occurred during validation.

#### Checkpoint296 shared borrowed signature decoding

Factor signature framing/enumerator decoding into SignatureReader, sharing
the fixed fields between owned strings and borrowed StringRefs. Keep ABI9
and its27 fixed DWORDs unchanged. The owned parser copies decoded fields;
readSignatureView publishes only after complete decoding into caller storage.
Reject impossible element counts before owned reserve. Borrowed verification
uses caller-owned ID-sorting scratch and shared structural rules rather than
an allocating DenseSet. Keep shared implementation helpers private.

FeMeSignatureRuntime links LLVM Support only. Compute reflection now calls
the borrowed API with zero scratch while retaining the exact eight-byte,
zero-element signature contract. The decoder object's only undefined
dependencies are Twine/raw_ostream output, assertion/security support and
memmove; it references no allocation or compiler/IR entry point.

All32 SignatureTest cases pass, including four new focused cases for borrowed
names/lifetime and sorting, scratch refusal without publication/overwrite,
shared structural rejection and bounded malformed framing/enums. Extend the
rich round trip to both models and compare every field. Native focused
raw/DXIL/general controls pass3/16.82s. The initial dependency rebuild exposed
three pre-existing IRBuilder deprecation warnings in CanonicalizeStage.cpp;
no warning suppression or unrelated source change was made.

Nonempty transported signature scratch still needs explicit admission, and
stage-aware producer/reply validation must precede production routing.
No new graphics transport, public acceptance, ABI/profile or policy claim.
All other W2 gates remain open.
Clean8029863ff7c4 passes native16/211.92s, all32 signature cases, four direct
stage cases and ten standalone raw/DXIL service cases. The audited runtime
link adds only FeMeSignatureRuntime to the existing FeMe closure; LLVM
dependencies and compiler exports remain unchanged. Matching main/package
compiler and worker hashes/source provenance pass. Actual same-shell FeMe
check-feme passes4599 expanded/1512 physical cases in582.85s,15 skipped/
10 unsupported, exact295 physical passing names. Preserve
build-rel\w2-v296-* and session296 prepare/validator/auditor artifacts.

#### Checkpoint295 stage-aware runtime construction

Replace the compute-specific descriptor with RuntimeShaderDesc and factor the
existing admitted construction into adoptShader. Preserve the supplied
conventional stage, resource/group/shared/signature/guard fields and owned
storage. Imported requirements remain compute-only, matching compileStage;
derive HasBindings from the actual stage. Keep adoptComputeShader as a strict
wrapper rejecting noncompute descriptors before admission. Snapshot callback
values before the first construction admission.

Four direct runtime cases execute a retained native vertex after wrapper
destruction, poison original callback descriptors, refuse control-block
admission with E_ABORT and check both strict-compute and unsupported-stage
rejection. Retained reflection belongs to admitted backing and retires once;
Info/output failure contracts and exact callback/ledger recovery hold.
This tests trusted runtime construction, not vertex transport or arbitrary
serialized I/O. Existing compute transport validation remains unchanged.

The initial build caught an ambiguous brace-initialized SharedShader overload;
use an explicit stage-valued constructor parameter rather than another bool.
Also fix the tightly coupled discovery size comparison's signedness warning.
Final focused raw/DXIL/general controls pass3/16.08s.
Clean0f175d5d5149 passes native16/210.19s, four direct stage cases and ten
standalone service cases. Runtime-only link closure, unchanged exports and
matching packaged compiler/worker hashes/source provenance pass. Actual
same-shell FeMe check-feme passes4595 expanded/1512 physical cases in595.01s,
15 skipped/10 unsupported, exact294 passing names. Preserve
build-rel\w2-v295-* and session295 prepare/validator/auditor artifacts.
All-stage wire/signature validation and production routing remain outstanding,
as do the other W2 gates. No public ABI, protocol, profile or policy changes.

#### Checkpoint294 dedicated worker and module-relative discovery

Mechanically select the existing worker and parent preprocessor branches into
separate sources. Build WarpCompilerWorker.cpp as feme-warp-compiler-worker;
remove FEME_WARP_ISOLATION_WORKER and compiler includes from the test facade.
Keep the actual native worker transaction, fault classification, object
transport/reflection and diagnostic controls unchanged. Add --revision for
packaged source-provenance checks, not a new public bridge ABI.

Move sibling-path resolution into the service using the module containing a
caller-supplied address. Explicitly reject invalid inputs and truncated module
or sibling paths with diagnostics. Tests use an actual DLL base to distinguish
module-relative lookup from executable-relative lookup, then exercise actual
service compilation with its containing module. Path storage remains caller-
owned; startup identity admission/pinning remains the supervisor's job.

Compiler-profile packaging now requires the adjacent worker, includes it in
LINK_DEPENDS and copies it beside the compiler DLL, without cross-linking
main/package C++ CRTs. Add the executable to declared lit dependencies/tools.
Focused raw/DXIL/general tests pass3/15.82s; packaged worker hash matches.
Clean38d00ddba87c passes native16/206.67s, ten standalone service cases,
exact runtime-only link closure, unchanged exports and matching packaged
compiler/worker hashes and source provenance. Actual same-shell FeMe
check-feme passes4595 expanded/1512 physical cases in594.72s,15 skipped/
10 unsupported, exact293 passing names. Preserve build-rel\w2-v294-* and
session294 extraction/prepare/validator/auditor artifacts.
The first worker-provenance audit correctly found an empty GUI-subsystem
PowerShell capture. An explicit waited process with redirected stdout/stderr
verifies38d00ddba87c without rerunning the successful native/full suites.
The corrected validator rejects empty output and checks the process ExitCode.
This does not route the production frontend, generalize compute-only stage
validation or change the experimental worker's memory/deadline policy.

#### Checkpoint293 admitted compute service

Compose generic rounded/admitted artifact ownership, actual worker supervision
and runtime compute adoption without the fixture's derived owner. Snapshot
request, Info and callback values before admission. Keep the shader private
until final native cleanup succeeds; late cleanup failure destroys it and
preserves caller Info. Adoption failure remains primary if cleanup also fails.

Raw/DXIL service controls retain only a dispatch workspace, exercise
cancellation/recovery, poison original request/callback descriptors, reject
runtime-header admission with E_ABORT, inject a post-adoption CloseHandle
failure, combine adoption/cleanup failures and reject the first owner admission
with E_ACCESSDENIED. Check exact ledger and native import/handle restoration.
The existing external-symbol controls exposed checkpoint292's overbroad
positive-status rejection: S_FALSE is the protocol's unresolved-symbol reply.
Preserve it only for a zero-address symbol packet with one newly recorded
artifact miss; retain E_UNEXPECTED for other positive results.

The initial focused run rejected the misnested service CLI branch before
execution; after fixing it, the external-symbol regression above failed.
After the protocol correction, all three focused files pass in14.69s.
The final five-case raw/DXIL service tests and general-compute regression
pass all three focused files in16.22s with a warning-free build.
Clean2175aa996e11 passes native16 in283.18s, ten standalone raw/DXIL
service cases, matching packaged DLL/source provenance, unchanged exports
and exact runtime-only link closure (including FeMeWarpCompilerService).
Actual same-shell FeMe check-feme passes4595 expanded/1512 physical cases
in796.41s,15 skipped/10 unsupported, exact292 passing names. Preserve
build-rel\w2-v293-* and session293 validator/auditor artifacts. These results
validate the symbol-miss correction as well as the final service source.
This remains a private compute-only service, not production routing or W2
closure. All-stage validation/packaging/discovery and other W2 gates remain.

#### Checkpoint291 reusable admitted executable artifact

Extract actual executable section/module/reflection ownership into
FeMeWarpCompilerArtifact. The supervisor uses the component through its
fixture-only execution wrapper. Callback snapshots, rounded admission,
opaque-token ownership, failed-release retention, native protections, unwind
registration and pinned imports retain their existing mechanisms.
The component takes caller callbacks/cleanup accounting, not bootstrap-ledger
identity or diagnostic mode selectors. Module inventory storage also uses
explicit callback-owned TransportStorage. Inline section rows are a small
buffer, replaced by counted arena-plan storage rather than a production cap.

Keep fixture identity/execution and missing-symbol injection in the test.
Seal the generic artifact when creating runtime descriptions; reject every
later transfer before allocation, pinning or mutation. Repeated descriptions
do not rewrite converted range storage. Keep the existing packet-count guard
and its control allowance independent of fixture binding counts. No physical
arena/scratch accounting changes.

Extend the direct generic transaction control with a valid post-handoff
symbol request: it must fail without increasing transfer count, then retained
runtime dispatch/cancellation/recovery must still pass after reply destruction.
Focused three files pass12.55s, including actual general-compute adoption and
existing startup/storage/fault/retirement controls.

This extracts artifact ownership, not the complete production supervisor or
frontend. Runtime-only packaging, all supported stage routing and other W2
admission/public quota/operation/clean-refusal gates remain open. No ABI,
protocol, profile or selected policy changes.

Clean5ac464659248 passes native16/253.82s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Standalone sealed handoff and existing
status/info/launch/startup/ownership/window/storage controls pass. Exact
runtime-only supervisor links include FeMeWarpCompilerArtifact; the window
link is unchanged. Exports, rebuilt main/package DLL hashes and source
provenance pass. Actual same-shell FeMe check-feme passes4595 expanded/1512
physical cases in756.26s,15 skipped/10 unsupported, exact290 names.
Retain build-rel\w2-v291-* and session291 audit/validator artifacts.

#### Checkpoint290 typed compiler transaction boundary

Split actual worker transaction HRESULT/ownership from the bool fixture oracle.
The core preserves admission, startup, Win32 creation, transfer, compilation,
unrelated-exit and timeout outcomes. Each native event creation is checked
immediately, preserving the first failure. Explicitly distinguish failed waits,
deadlines and invalid states. Revalidate successful compute/artifact metadata
after retirement. Completion reply/accounting references are callback-scoped;
the admitted artifact owner can move into retained runtime ownership.

Preserve earlier errors when later cleanup fails; otherwise return E_FAIL
rather than success when existing cleanup diagnostics report failure. This
fallback does not replace the logged native cleanup error with fabricated OOM.
Path, job-limit and startup/loader verification helpers now return HRESULT.
Fix the remaining bool-polarity call in the startup-cleanup fault control.

Eleven direct cases cover framing, calibration, compile, invalid program,
unrelated exit, active timeout, bounded worker OOM, generic adoption and
cleanup failure. Generic adoption intentionally disagrees with the fixture
group selector, overwrites the shared reply and executes from retained
runtime ownership after return. Native CloseHandle failure makes a successful
core outcome fail; the test explicitly closes that failed handle afterward.
Existing precreation/callback controls assert exact error codes, including
first-owner E_ABORT, callback snapshots and zero live backing after retirement.
Focused two files pass5.35s.

This is an internal typed boundary, not reusable production supervisor
packaging or frontend routing. Global diagnostics/test controls remain.
Remaining W2 admission/public quota/operation/clean-refusal gates stay open;
no ABI, protocol, profile or selected policy changes.

Cleanb24637f760e4 passes native16/223.21s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Main/package provenance, matching DLLs,
unchanged exports and exact runtime-only supervisor/window links pass.
Standalone11 typed-transaction cases and existing result/info/launch/startup/
ownership/object-buffer/window/inspection/arena/module/metadata checks pass.
Actual same-shell FeMe check-feme passes4595 expanded/1512 physical cases
in946.87s,15 skipped/10 unsupported, exact289 names. Retain build-rel\w2-v290-*
and session290 validator/auditor artifacts; W2 remains incomplete.

#### Checkpoint289 startup and inspection HRESULT propagation

Convert the actual StartupImage read/extent/dependency/inspection/initialize
chain and native reservation queries to HRESULT. Preserve callback denial,
extension admission, private opaque-token transfer and native file/mapping/
query errors. Invalid image metadata/spans return ERROR_INVALID_DATA, not OOM.
For inspection cleanup, preserve the first failure, report subsequent native
cleanup errors and retain the charge whenever retirement fails.

Update all dependent consumers explicitly for S_OK rather than accidentally
using HRESULT as bool. Existing bounded-inspection controls additionally assert
exact E_OUTOFMEMORY admission and ERROR_ACCESS_DENIED cleanup outcomes.
New direct controls preserve E_ABORT at first inspection/final startup
admission and forced inspection growth/transfer. Reentrant source-table
poisoning, repeated initialization, native invalid-handle/malformed-span errors
and complete retirement are checked without process creation or host pressure.
Focused two files pass2.96s.

Startup remains internal to the experiment; the actual supervisor still needs
a generic HRESULT-returning transaction/ownership boundary and production
frontend routing. Other W2 admission, public quota, unknown-layout clean-refusal
and operation gates remain open. No ABI/protocol/profile or policy changes.

Clean5ea9f23ead73 passes native16/195.74s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Rebuilt main/package provenance, matching
DLLs, unchanged exports and exact runtime-only supervisor/window links pass.
New startup-result controls and existing launch/status/info/ownership/
object-buffer/window/inspection/arena/module/metadata checks pass. Actual
same-shell FeMe check-feme passes4595 expanded/1512 unique physical cases
in734.12s,15 skipped/10 unsupported, exact288 names. Keep build-rel\w2-v289-*
and session289 audit/validator artifacts; W2 remains open.

#### Checkpoint288 reusable HRESULT-returning launch storage

Extract the actual process-attribute and shared-mapping owners into
FeMeWarpCompilerLaunchStorage. Initialization/release return HRESULT instead
of losing callback/native failures through bool. The supervisor uses these
same owners, with explicit caller memory and cleanup accounting; no bootstrap
ledger identity or test globals belong to the component.

Preserve callback snapshots before native allocation, rollback on failure,
allocation-rounded shared extents and charge-through-cleanup. Delete process
attributes before freeing their backing. Failed free/unmap/close and unverified
worker retirement retain their admitted charge. Repeated initialization
returns E_INVALIDARG without replacing a live owner.

Four direct cases check E_ABORT denial, reentrant source-callback poisoning,
rounded active charges, repeated initialization and retirement for both owners.
Existing native injection controls now assert exact allocation/cleanup HRESULTs
as well as their original call counts, rollback and retained-failure accounting.
Keep Win32 ERROR_NOT_ENOUGH_MEMORY distinct from callback E_OUTOFMEMORY and
cleanup ERROR_ACCESS_DENIED. Focused two files pass3.10s; actual external-DXIL
transport passes all controls, retained workspace dispatch, unwind and recovery,
with unchanged552730704 fault/946536568 precreation baselines.

Startup/inspection and whole-transaction HRESULT propagation, production
frontend routing and remaining W2 gates remain open. No public ABI, protocol,
profile, selected policy or milestone-status change.

Clean8db012d053c9 passes native16/206.54s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Main/package source provenance, matching
DLLs, unchanged exports and exact runtime-only supervisor/window links pass.
The supervisor gains only FeMeWarpCompilerLaunchStorage; window links are
unchanged. Four direct launch-storage callback cases and all existing native
fault/retirement/storage/status controls pass. Actual same-shell FeMe
check-feme passes4595 expanded/1512 unique physical cases in726.79s,
15 skipped/10 unsupported, exact287 names. Keep build-rel\w2-v288-* and
session288 audit/validator artifacts; W2 remains open.

#### Checkpoint287 generic successful compute-info validation

Extract successful cross-process compute-info validation into the existing tiny
FeMeWarpCompilerProtocol component. The actual supervisor calls it, then checks
fixture group sizes through a separate test-only predicate. The reusable
predicate has no fixture selector and allocates no storage. Match active bridge,
artifact and wave versions, compute stage, exact native-entry marker and absent
input-only callback pointer. Check nonzero logical dimensions against Direct3D
1024/1024/64 axis and1024 total-thread limits using bounded division before
multiplication.

The former inline test accepted any nonzero artifact version/entry marker.
Reject incompatible versions and nonbinary native-entry flags at the shared
boundary instead. Preserve all supported fixture dimensions and partial waves;
general validation additionally admits legal unseen groups.

Twenty-seven focused cases cover those accept/reject boundaries, zero axes,
total-thread and overflow cases, wrong stage/versions/wave, native entry and
cross-process callback pointers. Focused four files pass54.84s, including actual
general compute, native image/sampler-heap transports and retained adoption.
The supervisor still needs a genuine HRESULT-returning production transaction
boundary; this does not route WarpTables::createShader to an isolated worker or
close the other W2 admission/public-operation/refusal gates. No public ABI,
protocol version, profile or selected policy changes.

Clean71f07dd746aa passes native16/207.31s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries. Main/package provenance, matching DLLs, unchanged exports and exact
runtime-only supervisor/window links pass. Standalone27-case compute-info and
17-case terminal-result controls pass alongside the existing storage, ownership
and stopped-window checks. Actual same-shell FeMe check-feme passes4595
expanded/1512 unique physical cases in565.37s,15 skipped/10 unsupported,
exact286 names. Keep build-rel\w2-v287-* and session287 audit/validator
artifacts; W2 remains open.

#### Checkpoint286 reusable worker HRESULT classification

Extract the actual supervisor's joined-worker result classification into
FeMeWarpCompilerProtocol, with no compiler/IR/ORC dependencies. Preserve native
negative compile errors, parent transfer errors, matching tagged actual worker
OOM, unrelated exits and confirmed timeout termination. A successful HRESULT
classification is not validation of a successful shader reply or artifact.

The reusable boundary additionally rejects malformed protocol/binary status
markers and a returned successful record carrying an allocation-failure marker.
Normalize positive nonzero native compile, transfer and calibration statuses
to E_UNEXPECTED; none is success or fabricated OOM. The supervisor uses this
same function for every actual transaction. Existing standalone startup test
now checks17 focused status cases, while actual resource-free/external-DXIL
workers verify compilation, quota OOM, transfer, timeout, invalid input and
unrelated-exit behavior through it.

Focused two files pass3.15s. Actual external-DXIL transport passes all controls,
retained workspace dispatch, unwind and recovery, preserving552730704 fault/
946536568 precreation baselines. Generic successful-reply/transaction validation
and production frontend routing remain outstanding, as do the other W2 gates.
No public ABI, protocol version, profile, policy or milestone-status change.

Clean9b12c61f1201 passes native16/201.68s and the full exact transport audit:
nine original transports/90 plans, twelve owned transports/72 cases/plans,
all12 fixture-independent native-entry controls and complete retirement.
Main/package source provenance, matching DLLs, unchanged exports and exact
runtime-only supervisor/window links pass. Standalone17-case result
classification and existing ownership/object-buffer/window/inspection/arena/
module/metadata controls pass. Actual same-shell FeMe check-feme passes4595
expanded/1512 unique physical cases in601.20s,15 skipped/10 unsupported,
exact285 names. Retain build-rel\w2-v286-* and session286 audit/validator
artifacts; evidence does not close W2.

#### Checkpoint285 reusable protocol and fixture-independent admission

Move the existing Windows compiler protocol into WarpCompilerProtocol.h so
future supervisor/worker consumers do not depend on test translation-unit
declarations. Both peers use this header. A mechanical comparison verifies
unchanged control/request enums and all three wire records; protocol13,
native field types/defaults and the public ABI remain unchanged.

Separate complete canonical artifact reflection validation from
matchesFixtureReflection. Generic transport admission must not reject a valid
shader merely because its bindings differ from a test fixture. Keep fixture
shape checks at both legacy import and owned execution oracles. Before owned
adoption, change only the fixture selector: the actual retained native entry
must remain valid while the fixture oracle rejects, then restore it. This
includes the real native image/sampler-heap transports and their unchanged
pre-execution refusal. Counted metadata checks fixture-independent admission,
incomplete-transfer rejection and recovery without new storage.

The initial build exposed three remaining metadata-test calls to the old
predicate signature; preserve w2-v285-initial-build-failure.log and update those
dependent call sites without changing their expected framing results.
Final focused four files pass48.89s, including actual general/native-heap
retained execution/adoption and standalone metadata controls.

Clean-source validator w2-v285-validation exits0 for defecf21a588. Native16
passes202.56s; rebuilt main/package provenance, matching DLLs, unchanged exports
and exact runtime-only supervisor/window links pass. Nine original transports
verify90 plans; twelve owned transports pass72 cases/plans and all12
fixture-independent native-entry controls with complete retirement. Private
windows and standalone ownership/object-buffer/inspection/arena/module/metadata
controls pass. Actual same-shell FeMe Vulkan-preflight check-feme passes4595
expanded/1512 unique physical cases in569.50s,15 skipped/10 unsupported,
exactly284's physical names. Retain build-rel\w2-v285-* and session285
prepare/validator/auditor artifacts.

The worker transaction still returns a bool test oracle and hardcodes fixture
reply expectations. Generic HRESULT propagation, production frontend routing
and other W2 admission/operation/refusal gates remain outstanding. No public
ABI, protocol version, profile, policy or milestone-status change.

#### Checkpoint284 caller-admitted startup and inspection storage

Migrate StartupImage's retained image/initial-stack charge and temporary bounded
inspection mappings to CompilerMemoryLease. Capture callbacks and the matching
private transfer adapter. Growth reserves a separate extension, transfers only
its payload to the mapping reservation and keeps its token charged through
destruction; no discarded token padding remains in the retained mapping.
Failed native unmap/close and unverified worker retirement preserve full
backing/token liabilities. Existing file/module pins remain unchanged.

The supervisor automatically selects the native transfer adapter only for an
exact native callback identity. A custom caller must provide its matching
private adapter explicitly; reject a missing adapter before any reservation.
Expand existing callback controls to deny the first inspection and final
startup admission with E_ABORT before process creation, preserve reentrant
callback snapshots, recover and verify window retirement after process exit.
Update exact-fill/growth/failed-unmap and startup close/join/precreation math
for actual token storage. Focused three files pass4.12s; actual external-DXIL
transport passes all controls, retained workspace dispatch, unwind and recovery,
with552730704 fault/946536568 precreation baselines.

Generic production supervisor extraction and frontend integration remain
outstanding, along with general loader/additional-stack/address lifetimes,
public quota phases and remaining W2 operation/refusal gates. No public ABI,
protocol, profile, policy or milestone-status change.

Clean-source validator w2-v284-validation exits0 for9d4c7dd0646d. Native16
passes201.66s; rebuilt main/package provenance, matching DLLs, unchanged exports
and exact runtime-only supervisor/window links pass. Nine original transports
verify90 plans; twelve owned transports pass72 cases/plans with complete
retirement. Private windows and standalone ownership/object-buffer/inspection/
arena/module/metadata controls pass. Actual same-shell FeMe Vulkan-preflight
check-feme passes4595 expanded/1512 unique physical cases in569.99s,
15 skipped/10 unsupported, exactly283's physical names. Retain build-rel\
w2-v284-* and session284 prepare/validator/auditor artifacts. W2 remains open.

#### Checkpoint283 caller-admitted worker launch storage

Migrate the actual supervisor's worker allowance and shared transport to
CompilerMemoryLease. Reuse TransportStorage for process-attribute backing,
keeping DeleteProcThreadAttributeList before native free and callback release.
All three use the artifact's initially captured caller identity, including
reentrant mutation of the original callback struct. Preserve the enforced
worker limit and mapping extents; account separately for each actual8-byte
native token. Failed native release or worker retirement retains full backing/
token liabilities. Exact native denial, rollback, cleanup and precreation
controls include the new costs.

New controls deny window/transport/attribute admission with E_ABORT before
CreateProcessW, check copied identities and complete rollback, then successfully
launch and retire a real worker. Its captured process must be signaled before
the caller's window-release callback executes. Focused three files pass3.49s;
actual external-DXIL transport passes all controls, retained workspace dispatch,
unwind, recovery and exact552730688 fault/946536544 precreation baselines.
Startup/image-inspection callbacks and generic production supervisor/frontend
integration remain outstanding, as do the other W2 admission/operation/refusal
gates. No public ABI, protocol, policy or milestone-status change.

Clean-source validator w2-v283-validation exits0 for4730f6564d3e. Native16
passes204.33s; rebuilt main/package provenance, matching DLLs, unchanged exports
and exact runtime-only supervisor/window links pass. Nine original transports
verify90 plans; twelve owned transports pass72 cases/plans with complete
retirement. Private windows and standalone ownership/object-buffer/inspection/
arena/module/metadata controls pass. Actual same-shell FeMe Vulkan-preflight
check-feme passes4595 expanded/1512 unique physical cases in763.42s,
15 skipped/10 unsupported, exactly282's physical names. Retain build-rel\
w2-v283-* and session283 prepare/validator/auditor artifacts. W2 remains open.

#### Checkpoint282 caller-budget stopped-worker partitioning

Extract CompilerMemoryLease into FeMeWarpCompilerMemory without LLVM/compiler/
IR/ORC dependencies. TransportStorage uses this small component directly.
Add a private transfer callback, leaving the public Reserve/Release ABI and
lease layout unchanged. The native adapter splits/moves opaque reservations
without changing the global charge, includes destination-token storage, merges
whole-source tokens without leaking their owners, and leaves ownership unchanged
on failure. Full-budget controls cover E_ABORT, invalid extents, identity mismatch,
split, rollback merge and whole-token moves with complete retirement.

Move the actual stopped-worker window to caller leases. Lower its OS ceiling
before transferring arena bytes plus the native8-byte token. Preserve the global
full-budget charge through allocation/rollback and retained guarded execution;
normal/cancel/delayed retirement restore the ledger after the65544-byte arena/
token owner retires. The first window run revealed Windows page-floor rounding:
requested16711672 is queried as16707584. Preserve the initial failure and
diagnostic logs, floor before checking current private usage, reject zero and
retain the4088-byte residue in the worker window until join. Do not invent
destination padding. Codify the measured process rule in .instructions.md.
Final focused five files pass8.10s. General production worker and public W2
admission/operation/refusal gates remain outstanding.

Clean-source validator w2-v282-validation exits0 for92c9eca38da1. Native16
passes205.75s; main/package source provenance, matching DLLs, unchanged exports
and exact runtime-only supervisor links pass. The standalone window has exactly
one FeMe link dependency, FeMeWarpCompilerMemory, and no LLVM/compiler/IR/ORC
libraries. Nine original transports verify90 plans; twelve owned transports
pass72 cases/plans with complete retirement. Private windows and standalone
ownership/object-buffer/inspection/arena/module/metadata controls pass. Actual
same-shell FeMe Vulkan-preflight check-feme passes4595 expanded/1512 unique
physical cases in885.02s,15 skipped/10 unsupported, exactly281's physical names.
Retain build-rel\w2-v282-* and session282 prepare/validator/auditor artifacts.
No production compiler admission or W2 completion is claimed.

#### Checkpoint281 caller-admitted artifact owner and executable backing

Replace artifact self-owner and code-arena raw reservations/allocations with
TransportStorage using the artifact's copied callbacks. Factory snapshots precede
the first callback. A local owner holds the self mapping before placement
construction and after destruction. Preserve failed native free/unwind retention
and genuine callback/native errors. Owned runtime accounting includes all four
possible backing tokens: self, code, metadata and imports.

New controls reject owner/arena admission with E_ABORT before OS allocation,
mutate the caller's callback struct reentrantly during owner reservation, recover,
and verify two exact charged-through-free releases and full ledger restoration.
Existing map/free/unwind/quota/arena controls include real token costs. Initial
focused failures exposed worker precreation/calibration expectations missing the
self token; retain w2-v281-initial-focused-failure.log and correct all four
dependent expectations. Final focused four files pass6.51s. Actual owned
external-DXIL transport passes six adoption cases and zero final ledgers.
Observed retained-fault baseline552730648 and precreation946536480 include the
new retained/live tokens. Process/worker/transport/startup and production frontend
integration remain outstanding; W2 is not complete.

Clean fb735c2f6adb passes native16/200.60s, main/package provenance, identical
compiler DLLs, unchanged exports and exact compiler/IR/Object/ORC-free supervisor
links. Nine original transports verify90 plans, including retained owner65544,
owner/arena16842768 and failed-unwind33619992 charges. Twelve owned transports
verify72 cases/plans with zero final ledgers. Both private-window controls and
standalone object-buffer/inspection/arena/module/metadata checks pass. Actual
same-shell FeMe Vulkan-preflight check-feme passes4595 expanded/1512 physical
cases in812.50s,15 skipped/10 unsupported, exactly280's physical names. Keep
build-rel\w2-v281-* and session281 validator/auditor. W2 remains incomplete.

#### Checkpoint280 caller-admitted import and module-inventory backing

Use the artifact's copied caller callbacks for retained import-reference backing
and temporary EnumProcessModules storage. Both use TransportStorage. Module
growth reserves replacement backing before copying live handles and retiring the
old view; failed admission preserves the old view, while failed native retirement
retains its charge and reports the native failure. Include both callback tokens
during overlap, and each retained token in owned-runtime retirement accounting.
Other fixture input arrays, code/owner and process/worker reservations stay on
their existing paths.

New callback controls reject initial/growth/inventory admission with E_ABORT,
preserve old references, recover and retire through copied identities after the
caller's callback struct changes. Existing native allocation/free/quota and
70-symbol lookup controls include actual token costs. One failed65536-byte
mapping retains65544 bytes; two retain131088. Focused three-file tests pass4.54s.
Actual owned external-DXIL transport passes all six adoption cases, scalar/
workspace/unwind/recovery execution and zero final ledgers. This is not general
loader admission, production compiler integration or W2 completion.

Clean aee0e775917a passes native16/205.01s, main/package provenance, identical
compiler DLLs, unchanged exports and exact compiler/IR/Object/ORC-free supervisor
links. Nine original transports verify90 plans; twelve owned transports verify72
cases/plans with complete retirement. Both private-window controls and standalone
object-buffer/inspection/arena/module/metadata checks pass. The initial auditor
still expected70 symbol markers; preserve w2-v280-initial-audit-failure.log and
correct it to71 for the new callback recovery lookup. All native commands passed;
audit retained logs instead of rerunning them. The resumed actual same-shell
FeMe Vulkan-preflight check-feme passes4595 expanded/1512 physical cases in
738.26s,15 skipped/10 unsupported, exactly279's physical names. Keep session280
validator/resume/auditor and build-rel\w2-v280-* logs. W2 remains incomplete.

#### Checkpoint279 caller-admitted transport metadata backing

Extract TransportStorage with allocation-rounded, caller-admitted mapped backing
and copied lease callbacks. Native failed deallocation retains both backing and
its reservation token; release succeeds through the captured identity even if
the caller later changes its callback struct. Preserve actual allocation/free
HRESULTs and non-OOM admission failures. Metadata artifacts accept injectable
callback identities; other artifact/import/worker storage remains on its current
ledger path.

Native callbacks also admit their8-byte token owner. Adjust metadata quota
calibration and final owned-retirement accounting rather than dropping that
real cost: failed cleanup now retains131080 bytes for131072 mapped bytes.
Callback denial/recovery/identity/rounding checks and existing failure injection
controls pass. Focused four files pass15.85s; final metadata and general owned
execution pass2/2.04s. Full W2 production worker/admission integration remains
outstanding; public/private protocol and residency/refusal policies do not change.

Clean0c9d19df54f4 passes rebuilt main/package provenance, identical compiler
DLLs, unchanged exports and exact compiler/IR/Object/ORC-free supervisor links
including FeMeWarpTransportStorage. Native16 passes293.34s. Nine original
transports retain90 plans; twelve owned transports pass72 cases/plans with zero
final ledgers. Both private windows, object-buffer regression and standalone
inspection/arena/module/metadata controls pass. Actual same-shell verified FeMe
Vulkan-preflight check-feme passes4595 expanded/1512 physical cases in719.11s,
15 skipped/10 unsupported and exactly278's physical names. Retain the clean-source
revision, logs build-rel\w2-v279-* and session279 validator/auditor. This is
caller-admitted metadata storage, not W2 completion.

#### Checkpoint278 reusable canonical compute reflection

Move pointer-free reflection records, checked wire layout and retained views into
FeMeWarpCompilerReflection, independent of compiler/IR/Object/ORC. Protocol13
canonically orders declarations and requires exact counted-view agreement.
Linear allocation-free validation checks signature/spans/flags, original record
classification, finite register and physical heap bounds, unique nonoverlapping
ranges, dense heap prefixes and variable-range table indices. Merge original
requirements with ranges without quadratic supervisor work. Retain duplicate
requirements and their individual original helper names.

The new DXIL fixture has two noinline functions sharing a12-byte structured SRV,
a typed SINT SRV, CBV, raw UAV, nontrivial spaces/registers and2x2x1 threads.
Six actual owned-adoption cases retain real production pipeline/workspace
execution with scalar data, guards, descriptor rebinding, resource denial,
cancellation, unwind and recovery. Normalize duplicate root identities only in
the test's root reader; preserve all original requirements for runtime queries.
The65-row native metadata fixture checks exact counts, row order, heap overlap,
invalid classes, variable ranges and valid/overflowing register endpoints with
no additional allocation. Focused canonical five-file tests pass84.13s; final
metadata ordering controls pass1/0.79s. W2 stays open on production integration
and its unchanged admission/public acceptance prerequisites.

Clean03014ee23dfc passes native16/207.18s, main/package provenance with matching
compiler DLLs, unchanged exports and exact compiler/IR/Object/ORC-free supervisor
links including the shared reflection component. Nine original transports retain
90 plans; twelve owned transports verify72 cases/plans and zero final ledgers.
The helper object has packed9252/656/0 bytes,16 sections and a262144-byte admitted
arena. Native startup/precreation/transport/owner/fault allowances stay unchanged.
Both private windows and object-buffer/inspection/arena/module/metadata controls
pass. Actual verified FeMe Vulkan-preflight check-feme passes4595 expanded/
1512 physical cases in583.36s,15 skipped/10 unsupported, preserving277's exact
names plus Tools/warp-compiler-general.hlsl. Retain build-rel\w2-v278-* and the
session278 validator/auditor. W2 remains incomplete.

#### Checkpoint277 transported native-heap capability metadata

Preserve the compiler's independent UsesNativeImageOrSamplerHeap classification
in private protocol12, checked retained reflection and the owning adoption
descriptor. Bound image/sampler heap counts are not a substitute for this flag.
Reject wire values above1 and native flags in ordinary executable fixtures.

Real ResourceDescriptorHeap texture and SamplerDescriptorHeap sampler DXIL
fixtures each run six owned adoption cases. The final retained production
pipeline must still have the native-heap flag and refuse dispatch with the
existing E_INVALIDARG before code execution. Negative metadata controls exercise
non-boolean flags, shape mismatch and true descriptor projection. Focused sampler,
isolation and worker-startup files pass3/58.82s. This does not claim support for
executing direct native heaps or general production transport. W2 stays open.

Clean-source10c605b93d59 validation passes native15/195.30s, matching rebuilt
main/package DLL provenance, unchanged exports and exact runtime-only supervisor
dependencies. Nine original transports retain90 plans, nine prior owned
transports retain54 cases/plans, and two native-heap transports add12 with zero
final ledgers. Both private windows and object-buffer/inspection/arena/module/
metadata controls pass; existing admission measurements remain unchanged.
Same-shell verified FeMe Vulkan-preflight actual check-feme passes4594 expanded/
1511 physical cases in699.83s,15 skipped/10 unsupported, with276's exact names.
Retain build-rel\w2-v277-* and the session277 validator/auditor.

#### Checkpoint276 owned bound/mixed/wide production dispatch

Extend --owned transport to raw-UAV/groupshared, resolved-CRT,
image/sampler/CBV and wide65-SRV compute. Reuse existing independent data,
padding, input-immutability, live rebinding, point/linear/null, resource-denial,
cancellation, generated-unwind and recovery oracles. Direct controls keep their
original execution path; owned controls use actual production pipeline/workspace
dispatch with reflection-derived capacities. Production return HRESULTs supply
their actual failure observations rather than pretending to call direct guards.
The workspace is the remaining wrapper owner before any of these dispatches.

Imported nonempty requirement queries/root addresses and normalized-root
match/mismatch/reader-error/recovery now use production APIs backed by the
retained private owner. Each of the nine transports runs the original six
adoption cases, preserving quota rollback, non-OOM errors, malformed callbacks,
complete code/metadata/owner retirement, import release and zero final ledger.
The wide native fixture replaces direct heap/binding arrays with two actual
counted input mappings,131072 bytes total, while separately retained production
workspace heaps use their own existing admission.

Initial seven-file lit execution encounters a FileCheck prefix collision:
OWNED-EMPTY is interpreted as the built-in EMPTY directive under OWNED.
Rename only that shape prefix to OWNED-ZERO; preserve the failed log.
Corrected seven-file validation passes117.20s with all native owned controls.
Strengthen the mixed denial oracle to require an executed access; both mixed
DXBC/DXIL fixture files then pass2/91.52s.
No compiler warnings or production ABI/policy changes. Production UMD worker
integration, general shader/signature and complete lifetime accounting, unknown
foreign-layout refusal and remaining W2 operation gates stay open.

Clean implementation19b8b2e5a867 passes rebuilt main/package provenance,
matching compiler DLL hashes and unchanged exports, native14/151.28s,
both standalone windows and all object-buffer/inspection/arena/module/metadata
controls. Nine existing exact transports verify90 object plans; nine owned
transports additionally verify54 adoption cases/plans, complete final retirement
and zero ledgers. Active deadlines handle10356-10999 requests and stop at1000ms.
Static/PE compiler/IR/Object/ORC-free dependencies and existing native allowance
measurements remain unchanged. Actual same-shell FeMe Vulkan-preflight full
check-feme passes4594 expanded/1511 physical cases in763.60s,15 skipped/
10 unsupported, preserving275's exact physical name set
(build-rel\w2-v276-*). This is not a new complete public acceptance sweep.

#### Checkpoint275 owned transported compute-stage adoption

Add private admitted compute-artifact adoption to the shared production runtime.
A separately allocated ExecutableStage owns the whole mapped transport artifact,
not an alias to its embedded optional stage. Its storage deleter retires code,
unwind registration, imported module references, private metadata and the
artifact owner. Imported original requirements remain a counted borrowed view
into that same owner; runtime queries and both root-check paths consume it.
Existing compiler-owned bindings and bridge24 exports remain compatible.
An EH-contained runtime-only helper reuses the admitted shared allocator without
linking FeMeTargetCPU or compiler libraries into the supervisor.

The --owned empty DXBC/DXIL controls transfer the fixture owner before creating
production pipelines/workspaces. Release the shader and caller pipeline refs,
then verify retained entry name/signature after shared overwrite, execution,
generated-frame unwind, cancellation and recovery with only workspace ownership.
On final release verify all three mappings are free, unwind lookup is gone and
all runtime/backing charges retire. Deny header, wrapper and control-block
admission independently; preserve E_ABORT from control-block admission and
reject malformed callback size without calling Reserve. Failure consumes the
incoming artifact and preserves null output/unchanged info; fresh workers
recover. Actual adoption payloads are704 header/stage,64 wrapper and96 shared
control-block bytes on this build. No host memory pressure is induced.

Focused root-compatibility/DXIL/isolation/vertex passes4/45.87s; direct DXBC
verifies all six adoption cases. The native builds have no compiler warnings.
Bound/mixed/wide production dispatch, general worker/callback integration,
complete lifetime admission and the other W2 acceptance gates remain open.

Clean implementation67a19927d2c6 passes main/package rebuild/provenance and
matching compiler DLL hashes, unchanged bridge24 exports, native14/126.79s,
both standalone private windows and all inspection/arena/module/metadata
controls. Nine existing exact transports verify90 object plans; active timeout
controls handle10375-10892 requests and stop at1000ms. The two owned standalone
transports additionally pass all six cases each, with zero final ledgers.
Compiler/IR/Object/ORC-free static/PE audits include the runtime-only ownership
helper. Existing native owner/transport/startup/precreation/retained-fault
measurements remain unchanged. The new auditor initially over-escapes its
owned-case regex; correct that pattern against the preserved successful native
logs, without rerunning native commands. Resume the actual full suite at the
same clean source. Same-shell FeMe Vulkan-preflight check-feme passes4594
expanded/1511 physical cases in556.34s,15 skipped/10 unsupported, preserving
274's exact physical name set (build-rel\w2-v275-*).

#### Checkpoint274 compiler-free production compute runtime

Mechanically extract production compute runtime code from WarpShaderCompiler.cpp
into a compiler-free static library, with shared private shader/lease/wrapper
layouts. Keep DXBC/DXIL import, LLVM/JIT construction, serialized-root parsing,
vertex pipelines and clear packing in the compiler frontend. Wrapper publication
uses the same pre-admitted allocation and info fields through a shared helper.
The DLL still exports the same bridge24 API. An explicit static-consumer
annotation avoids compiler-DLL imports in the supervisor.

Execute actual retired-worker empty DXBC/DXIL entries through production retained
pipeline and prepared workspace APIs. Release the shader and caller pipeline
references before dispatch, leaving the workspace as runtime wrapper owner.
Check generated-frame unwind, cancellation, recovery and exact restoration
of admitted wrapper/workspace storage. The test deliberately borrows the stage
from an outer artifact that remains live throughout; no control block is created
for that alias. Do not infer general artifact adoption or lifetime independence.
Other transported shapes retain their existing direct runtime execution.

The initial extraction build misses declarations for two format helpers moved
with their neighboring function. Correct their shared/private placement;
preserve w2-v274-initial-build.log as a failed build, not native test evidence.
Corrected build has no compiler warnings; the existing CMake benchmark
exceptions warning is unrelated and unchanged. Focused root-compatibility/
DXIL/isolation/vertex passes4/48.74s and a direct DXBC run verifies both
production-runtime dispatch/allowance markers. Measured owner/transport/
startup/precreation/retained-fault allowances remain unchanged.
Token comparison verifies all12 moved production API/dispatch function bodies
are unchanged. Static-link inspection retains only LLVM BinaryFormat,
TargetParser, Support and Demangle; the added FeMe runtime/image/compute-plan
libraries introduce no IR, compiler, Object or ORC dependency.

Cleanec8a7476fe7c passes rebuilt main/package provenance with matching compiler
DLL hashes, unchanged public exports and no compiler warnings, native14/124.36s,
both standalone windows and all object-buffer/inspection/arena/module/metadata
controls. Nine exact17/19/21-control transports verify90 object plans and
unchanged admission arithmetic. Timeout controls handle3542-10694 real
requests and terminate at1000ms. Static/PE audits require the six FeMe runtime
libraries and exactly the four LLVM support libraries above, with no compiler
DLL import. Both empty shapes verify production pipeline/workspace ownership,
generated-code unwind, cancellation/recovery and restored allowances twice.

The new standalone post-native auditor initially expects zero allocation
calls for the module-storage native-allocation-failure case. Its actual one
failed call is correct and matches the older audit. Correct that expected
count against preserved successful logs, then resume only the full suite at
the same clean source revision. Do not repeat or relabel native results.
Actual same-shell FeMe Vulkan-preflight check-feme passes4594 expanded/1511
physical cases in567.13s,15 skipped/10 unsupported, preserving273's exact
physical names. Logs use build-rel\w2-v274-*; session validate_w2_v274.ps1,
validate_w2_v274_full.ps1 and audit_w2_v274.py retain source/provenance/
accounting/linkage/history/export/exact-name checks.

Full bound/mixed/wide production-runtime
dispatch, counted original-record adoption, complete artifact/worker ownership,
public broker quotas and remaining W2 acceptance gates stay open. The actual
UMD compiler frontend still runs in-process; this extraction is not full
compiler construction admission.

#### Checkpoint273 shared production compute-binding consumer

Move production binding-query and root-buffer address semantics into the
compiler-free root-validation library. A counted borrowed reader projects the
original declaration's root fields and complete public binding classification
from either compiler-owned records or private transported records. Normalized
root validation reads that same projection. Keep the public bridge's existing
stage/handle/input checks, return codes, enumeration sentinel and unchanged
output on failure/end. No product ABI, profile or admission policy change.

Every successful empty/buffer/mixed/wide import checks public binding fields
and applicable root addresses after worker retirement and shared overwrite.
The synthetic65-row control checks all fields, structured stride12, a range
ending at2^32, CBV alignment, invalid namespace/reader/size, empty enumeration
and output preservation. These consumers borrow counted records without an
additional table allocation. Existing native compiler tests cover the actual
production exports, including retained pipelines and root-stride rejection.

Focused startup/wide/root-compatibility/DXIL passes4/106.77s. An unused
MaxBindings fixture constant in the worker build is confined to the parent
branch where it is used; final focused rebuild has no compiler warnings.
Cleanb4330c43d56e passes rebuilt main/package provenance, matching compiler
DLL hashes and a warning-free build, native14/126.85s, both standalone windows
and all object-buffer/inspection/arena/module/metadata controls. Nine exact
17/19/21-control transports verify90 object plans, compiler-free linkage,
unchanged admission arithmetic and the shared binding consumer on0/1/5/65/66
private requirements. Timeout controls handle10233-10568 actual requests and
terminate at1000ms. Owner65536, transport131072, startup125108224,
precreation946536448 and retained-fault552730624 remain measured unchanged.

Actual same-shell FeMe Vulkan-preflight check-feme passes4594 expanded/1511
physical cases in581.39s,15 skipped/10 unsupported, preserving272's exact
physical names. Logs use build-rel\w2-v273-*; session validate_w2_v273.ps1
and audit_w2_v273.py retain source/provenance/accounting/linkage/history/
exact-name and new binding-consumer checks. Compiler-owned requirement ownership,
production worker/adoption and complete lifetime accounting remain open;
this shared consumer is not public compiler isolation or W2 completion.

#### Checkpoint272 wide compiler-reflection execution

Add a finite DXIL shader with65 distinct live raw SRVs in separate register
spaces and one UAV. The parent verifies66 ranges, original requirements,
physical heap rows and static indices after worker retirement and shared
transport overwrite. Each input has a distinct scalar value and weight; the
independent scalar sum detects binding permutations. Guarded first/replacement
banks verify rebinding, input immutability, denied access, cancellation, recovery
and preservation of retired-bank output. Actual generated-code unwind succeeds.

Count-sized admitted native buffer records, logical binding rows and physical
heap rows replace fixed fixture execution storage for this path. All three
rounded mappings total196608 bytes; verify their complete live charge and
restoration. Keep19 existing transaction controls, including real private-window
OOM, invalid input, exit, active timeout, malformed transport/reflection/
original requirements/spans/signatures and successful final re-execution.
This proves actual66-row compute execution, not arbitrary shader acceptance.

Initial unweighted execution passes1/11.63s. Weighted direct execution passes
in w2-v272-initial-wide.log. The first formatted four-test run passes4/29.49s,
but inspection finds clang-format wrapped the wide RUN after env and merged
CHECK lines. That run does not establish wide lit execution. Preserve its log,
protect directives/macros against reflow and codify the hazard in instructions.
Actual protected startup/empty/mixed/wide passes4/35.24s with shown native
commands and complete FileCheck markers (w2-v272-protected-focused-lit.log).

Measured wide object packed50936/256/0, align4/4/1, section bound7, row metadata
65536 and arena262144 pass. Owner65536, transport131072, startup125108224,
precreation946536448 and retained-fault552730624 remain unchanged.

Clean2f6554fb2912 rebuilds main/package provenance with matching compiler DLL
hashes and no compiler warnings. Native14 passes126.66s, both standalone
windows and all object-buffer/inspection/arena/module/metadata controls pass.
Nine exact17/19/21-control transports verify90 object plans, compiler-free
static/PE linkage, zero-member job retirement, metadata/code/import retirement
and unchanged accounting. Timeout controls handle9301-10720 actual requests
and terminate at1000ms. Wide execution verifies all66 rows and restoration
of its196608-byte invocation allowance.

The post-native auditor initially fails on nested Python template quoting.
Correct the harness and audit the preserved successful native logs; do not
repeat or relabel those native runs. Resume only check-feme after verifying
the same clean source revision and same-shell FeMe Vulkan preflight. Actual
check-feme passes4594 expanded/1511 physical cases in854.87s,15 skipped/10
unsupported. Its exact physical set is271's plus
Tools/warp-compiler-wide.hlsl. Logs use build-rel\w2-v272-*; session
validate_w2_v272.ps1, validate_w2_v272_full.ps1 and audit_w2_v272.py retain
source/provenance/accounting/linkage/history/exact-name checks. Normalize
43 preserved CRLF lines in the protected fixture before staging; staged
whitespace validation passes.

Other fixture capacities, general signatures/shaders, multiple objects/common/
synthetic execution, complete lifetime accounting, production/public
integration, honest public broker quotas, unknown foreign-layout clean refusal
and the other W2 gates remain required. This finite compute-only DXIL result
does not establish general shader acceptance or close W2.

#### Checkpoint271 count-sized compiler reflection rows

Protocol11 removes64 inline range/requirement/index records. A shared checked
layout derives aligned row offsets followed by the name/signature bytes.
Worker vectors remain within its private window. The parent snapshots scalar
counts, validates the canonical wire extent and pre-admits that extent plus
aligned native converted-range rows in one mapping. Trivial typed row lifetimes
start before copies; native stage views borrow the private rows and strings.
All views and byte/row extents reset before free or retained cleanup.

Replace the normalized-root fixture's64-row scratch table with a counted
original-requirement reader. A new65-row control checks every wire range,
requirement, static index and native converted range, plus root match,
mismatch, reader-error and recovery. No shader invocation is claimed. Its
65536 wire bytes plus1560 native converted bytes cross the allocation boundary
and require131072 bytes at an exactly full software ledger. This catches a
wire-only charge even though all wire bytes fit one packet. The earlier
65561-byte two-packet byte/name/signature controls remain separately exercised.

Initial standalone validation exposed a test expectation error: UINT64_MAX
bytes alone fits the arithmetic layout, though native allocation rounding
rejects it. The overflow control now includes a real row prefix before that
byte count, exercising actual checked-layout addition overflow. Preserve the
initial failed output in w2-v271-initial-metadata-storage.log.

Startup/empty/mixed passes3/29.25s and3/29.29s after strengthening the native-tail
rounding boundary (build-rel\w2-v271-focused-* and -boundary-*). Direct empty
transport also passes. Measured owner/transport65536/131072, retained-fault
552730624, precreation946536448 and image/startup/object-plan allowances are
unchanged. Cleanf7b441bbb713 passes rebuilt main/package provenance with
matching compiler DLL hashes and no compiler warnings, native13/122.59s,
both standalone windows and all object-buffer/inspection/arena/module controls.
All six metadata cases pass, including the65-row/65536-wire/1560-native
boundary and counted-root validation. Eight exact17/19/21-control transports
verify80 object plans, unchanged image/startup/precreation and retained-fault
accounting, actual job and metadata/code/import retirement, and compiler-free
static/PE linkage. Their timeout controls handle9711-10740 real requests and
terminate at1000ms, exercising pin-table growth.

Actual same-shell FeMe Vulkan-preflight check-feme passes4593 expanded/1510
physical cases in682.08s,15 skipped/10 unsupported, preserving270's exact
names. Logs use build-rel\w2-v271-*; session validate_w2_v271.ps1 and
audit_w2_v271.py retain clean-source/exact-name/accounting/linkage/history
checks. No65-row shader execution, new-DLL mapping or public broker quota is
inferred. Fixture descriptor heaps,
general shader/signature and multiple-object/common/synthetic execution,
complete loader/stack/address accounting and production/public integration
remain; neither synthetic counted storage nor another passing subset closes W2.

#### Checkpoint270 count-sized compiler metadata bytes

The candidate no longer embeds64KiB of name/signature bytes in both transport
and executable owner. Protocol10 carries64-bit spans and the actual byte extent;
the worker stages variable bytes within its enforced window. The compiler-free
parent snapshots the header before allocation, precharges allocation-rounded
native bytes and accepts only consecutive nonempty bounded packet copies.
Incomplete metadata cannot import a stage. Reflection/signature/original-name
validation reads the private header and completed native bytes, never a later
shared-header revision. Malformed controls mutate before transmission.

Stage resource/signature views borrow the private storage through retirement.
Overwrite the shared header and packet after import and check retained fields,
then verify byte backing and views retire with code/imports. Clear views before
free or retained cleanup, including repeated stage/artifact release. Generalize
269's existing admitted native rows only for trivially copyable/destructible
elements and reuse its overlap/native-error/failed-free behavior for bytes.

Five standalone cases verify one-byte-short quota without allocation, native
error8 rollback, unrepresentable extent rejection, actual65561-byte/two-packet
copy at an exactly full software ledger and failed-free retention of131072.
They reject duplicate reserve/copy, out-of-order/oversized chunks, incomplete
bytes, overflowed spans and invalid signatures. Shared overwrite does not change
the private copy; repeated release cannot access or free retired byte storage.
Test-only native cleanup prevents physical leaks without reclaiming retained
software charge. This is storage/protocol evidence, not large-shader execution.

Startup/empty/mixed passes3/31.43s (build-rel\w2-v270-final-focused-*) and
3/30.45s after preserving actual handshake API errors and wait status
(w2-v270-native-errors-*). The initial run selected only two tests
because a guessed mixed test path did not exist; its warning is preserved in
w2-v270-initial-lit.log, not counted as three-test evidence. Standalone metadata
and direct empty transport also pass. Actual owner65536, transport131072,
retained-fault552730624 and precreation946536448 replace269's larger inline
storage accounting; image/startup and object-plan bounds are unchanged.

Cleanc49464329618 passes main/package provenance, matching compiler DLL hashes
and no compiler warnings, native13/126.06s and both standalone windows. All
object-buffer, inspection, arena, module and new metadata controls pass.
Eight exact17/19/21-control transports verify80 unchanged object plans and
image/startup allowances, new owner/transport/precreation arithmetic, actual
zero-member job retirement, metadata/code/import retirement and compiler-free
static/PE linkage. Their active timeout controls process10436-10821 symbol
requests before terminating at1000ms, exercising real module-row growth.

Actual same-shell FeMe Vulkan-preflight check-feme passes4593 expanded/1510
physical cases in709.89s,15 skipped/10 unsupported, with exactly269's names.
Logs use build-rel\w2-v270-*; session validate_w2_v270.ps1/audit_w2_v270.py
retain clean-source, exact-name, accounting/linkage and protected-history checks.
No large-metadata shader, new-DLL mapping, public broker quota or CTS
qualification is inferred.

Range/requirement/index rows and fixture
invocation/root tables still have64-row capacities. Complete those counted
layouts, general signature/shader coverage, loader/stack/address accounting,
production/public integration and the other W2 gates before claiming closure.

#### Checkpoint269 count-sized executor module storage

The compiler-free parent's64-slot import table and256-module enumeration array
are replaced by precharged allocation-rounded native rows. Enumeration queries
actual demand and grows before a subsequent read; pin rows grow from actual
reference demand. Growth admits new backing while old backing remains charged,
preserves used rows and retires old storage before its charge. Failed old-free
publishes the still-valid copied rows but returns the actual failure and retains
the old charge. Ordinary failed free likewise retains backing allowance.

Before lookup, reserve space for both temporary module references in case
cleanup fails. Failed reference cleanup remains tracked, verified pin retirement
precedes metadata free, and unverified unwind/module cleanup retains metadata.
Native failures cannot turn into success-shaped zero-error results. This does
not establish accounting for new DLL mappings.

Symbol handshakes no longer consume a fixed binding-count allowance. A single
elapsed deadline covers the entire candidate transaction, not a fresh wait per
packet. The old sleep-only timeout control now continuously resolves a real
parent symbol, requiring active requests and actual job termination after one
second. Other fixture transactions have30 seconds overall. No production
compiler deadline or resource limit is selected.

Seven standalone storage cases cover short quota, injected native error8
preservation/rollback, exact-full admission/free, overflow, data-preserving growth with
old/new charge overlap, failed free and failed old-buffer free. Test-only native
cleanup after observing retained charge prevents host leaks without reclaiming
those conservative software reservations. A real symbol lookup denies a
one-byte-short row allowance without allocation;70 repeated symbol references
then survive and retire with exact charge through native metadata free.
This does not load70 DLLs. Startup/empty/mixed passes3/31.44s initially,
3/31.28s after preadmission, and3/29.02s after final ownership changes
(build-rel\w2-v269-initial-lit.log, w2-v269-preadmission-lit.log and
w2-v269-final-focused-lit.log).

Public bridge24/profile242/private protocol9 and the residency contract are
unchanged. General reflection/signature/binding transport, multiple objects
and common/synthetic execution, complete loader/stack/address lifetimes,
production worker/callback integration, public quotas, unknown-layout clean
refusal and remaining admitted-operation matrices still keep W2 open.

Cleanaf987af20550 rebuilds main/package provenance with matching compiler DLL
hashes and no compiler warnings. Native13 passes123.10s, including active-RPC
timeouts. Both standalone window paths, the object-buffer regression,
inspection/arena tests and seven module-storage cases pass. The latter retain
65536 then131072 software bytes on the two expected cleanup failures, perform
no allocation on short symbol quota, and retire70 real symbol references.
Eight exact17/19/21-control transports verify80 unchanged calculated object
plans and pinned image/startup/precreation accounting, restore552992768 after
actual job retirement and preserve compiler-free static/PE linkage. Their
timeout controls process10090-10758 symbol requests and terminate at1000ms;
that actual path also grows beyond the first pin-table allocation.

Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in732.56s,15 skipped/10 unsupported, with exactly checkpoint268's physical
names. Logs use build-rel\w2-v269-*; session validate_w2_v269.ps1/
audit_w2_v269.py retain exact clean-source/accounting/linkage/protected-history
checks. No new-DLL mapping proof, production broker quota or W2 closure is
claimed.

#### Checkpoint268 object-derived section storage

The optional COFF memory-manager factory now borrows the prospective object
buffer that RTDyldObjectLinkingLayer already supplies. Update all three
consumers without changing ordinary admitted allocation. The worker parses
that actual object and passes its source-section count plus one possible
common-symbol section in private protocol9. RuntimeDyld's per-object section
map emits each source once; common storage is one extra allocation, while
COFF stubs/import slots remain in sections and no separate GOT/IFunc section
is allocated by these COFF backends.

Replace the actual transport's32-row ceiling with a count-sized section table
inside a separate RW arena tail. Its checked allocation-granularity-rounded
size and object-derived section padding are included before native allocation.
Shared storage remains aligned and separate from rows/code. Release resets
the row view/count before free or retained failed cleanup so a stage deleter
followed by artifact destruction cannot inspect freed metadata. Cleanup-fault
fixtures alone retain32 inline rows. Widen transfer counting consistently.

The CPU recovery regression now verifies a parseable nonempty COFF object at
the factory and passes. Startup/empty/mixed passes3/34.49s. Additional standalone
plan cases reject zero and unrepresentable counts without a native call. The
exact-full-ledger case admits34013184 bytes and allocates/describes/copies/
finalizes65 sections, verifies guards and RW metadata, rejects replacement of
the live arena and stays charged through native free. Seven cases preserve
short-quota/native-error rollback and restore imports. Startup passes again
0.78s (build-rel\w2-v268-initial-lit.log, w2-v268-plan-lit.log and
w2-v268-plan-development.log). This does not execute a65-section or32MiB shader.

No public bridge/profile/capability or residency-policy change is made.
Count-sized imports/reflection/signatures/bindings, multiple objects and general
common/synthetic execution, complete loader/stack/address accounting,
production worker/callback integration, public quotas, unknown-layout clean
refusal and remaining admitted-operation matrices still keep W2 open.

The first clean7066b1b671d4 build passes native13/113.95s, both standalone
window paths, seven-case arena admission and all eight exact-control transports.
Its build reports a format warning: the widened transfer counter still uses
%u. Correct that diagnostic to %llu and interrupt the just-started full suite
rather than accepting a mismatched varargs type. Preserve the interrupted
source/build/full logs under build-rel\w2-v268-before-format-fix-*; these are
not completed or failed full-suite evidence.

Clean30a673ac6232 passes rebuilt main/package provenance with matching compiler
DLL hashes and no compiler format warnings. Native13 passes112.75s; the focused
object-buffer regression, both standalone window paths, four inspection cases
and seven arena-plan cases pass. Eight exact17/19/21-control transports pass80
plans:7 source-plus-common rows for empty,10/11 for buffer/CRT and25 for mixed.
Each metadata tail is65536 bytes; actual capacities are196608 for empty/buffer/
CRT and458752 for mixed. Audit every plan's byte/alignment/count/metadata
arithmetic,115081216 image allowance,946929664 precreation,552992768 baseline,
zero active children, stage retirement and compiler-free static/PE linkage.

Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in726.31s,15 skipped/10 unsupported, with exactly checkpoint267's physical
names. Logs use build-rel\w2-v268-*; session validate_w2_v268.ps1/
audit_w2_v268.py retain exact clean-source/accounting/linkage/protected-history
checks. The interrupted pre-format-fix logs remain separate. No large/many-
section shader execution, production broker quota or W2 closure is claimed.

#### Checkpoint267 declared-size executable arenas

The worker's explicit RuntimeDyld memory manager requests a storage plan before
section allocation. Private protocol8 carries declared code/RO/RW byte counts
and alignments. The compiler-free parent validates the plan and overflow,
computes an allocation-rounded capacity including bounded per-section canaries,
alignment gaps and page rounding plus its existing shared-work slab, and
reserves every byte before VirtualAlloc. Actual code requests no longer have
the old16MiB ceiling. Per-section copies, protections, logical unwind extents
and ownership remain checked within the admitted actual arena.

The added overhead is a proven layout bound for the enforced32-section fixture
capacity, not an estimated compiler scratch multiplier. The16MiB constant now
belongs only to cleanup-fault fixtures. Actual code arenas are admitted when
requested after creation; precreation accounting still includes the full worker
window, measured startup/DLL inventory, shared transport and native parent owner.
The retained-fault baseline remains552992768 and precreation is946929664 on
this host, now independent of whether the mode will transport code.

Standalone --arena-plan tests reject invalid alignment and overflow without
native allocation, reject an actual one-byte-short quota before allocating,
preserve native error8 with exact rollback, then admit33816576 bytes at a full
ledger through the actual native free. A duplicate request leaves the live
arena unchanged. The declared32MiB payload is allocation-only evidence,
not compiled large-shader acceptance. The initial empty/mixed pair passed
27.76s; the new startup/empty/mixed selection passed29.14s
(build-rel\w2-v267-initial-lit.log and w2-v267-plan-lit.log).

No public bridge/profile/capability or residency-policy change is made.
General count-sized metadata, multiple-object/common/synthetic support,
complete loader/stack/address accounting, production worker/callback integration,
public broker quotas and the other W2 gates remain open.

The first clean609e18e2a796 validation passes native13/110.84s, then its
standalone normal window launch sees exit0 but active=1. It correctly retains
both allowances and fails before audit/full check-feme. Preserve
build-rel\w2-v267-window-normal-initial-failure.log, its .err.log companion and
w2-v267-window-initial-failure-source.log. This is not a failed full-suite run.
The forced --retirement-delay regression also fails before the fix with one
accounting query and retained allowance
(w2-v267-window-delay-before-fix.log and .err.log).

Extract the compiler probe's bounded actual-job retirement check into shared
WarpTestJobs.h. The window probe now waits up to two seconds for actual zero
active members after joining, keeping its allowance and checking every query
result; query failure/timeout still conservatively retains it. The injected
first pending read checks the full software ledger at both native query
boundaries, then requires another real read and actual retirement. Restore all
three redirected imports. Startup/empty/window focused3 passes3.83s
(w2-v267-retirement-fixed-lit.log), including normal, cancellation and delayed
accounting window paths. This repairs synchronization, not acceptance by retry.

At clean8ef815a6bcd0, rebuilt main/package source/device provenance and matching
compiler DLL hashes pass. Native13 passes111.62s, including delayed job
accounting. Both standalone window paths pass, followed by the standalone
inspection and five-case arena-plan tests. All eight exact17/19/21-control
transports pass80 object plans: empty/buffer/CRT capacity262144 and mixed458752,
with complete code/RO/RW size/alignment arithmetic independently audited.
Every mode has946929664 precreation bytes; every retired job restores the
unchanged552992768 baseline and zero active children. Compiler-free static/PE
linkage remains exact.

Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in713.51s,15 skipped/10 unsupported, with exactly checkpoint266's physical
names. Logs use build-rel\w2-v267-*; session validate_w2_v267.ps1/
audit_w2_v267.py retain the clean-source, exact-name, plan/accounting/linkage and
protected-history audits. The earlier failed clean window observation and
deterministic pre-fix failure remain preserved. No public quota, complete
transport or W2 closure is claimed.

#### Checkpoint266 bounded native DLL-image admission

Extend the compiler-worker test candidate's startup inventory to pinned static
DLL files and balanced references for already-loaded names/API-set hosts.
Inspect native SEC_IMAGE mappings without invoking mapped code or DllMain.
Every temporary view is precharged and constrained to an actual free high
address range through documented MapViewOfFile3 address requirements. A failed
bounded native mapping can retry only after another allocation unit is admitted
and transferred into that reservation. Verify actual mapping extents; retain
the charge when actual unmap or mapping-handle close fails.

The original header-only dependency attempt correctly rejected KERNEL32:
1495040 header bytes rounded to1507328 did not cover its actual1519616-byte
native hybrid mapping. A bounded1572864-byte native inspection does. Preserve
build-rel\w2-v266-initial-loader.log and the session range probes. The first
new focused run passes the inspection-memory regression but refuses unexpected
apphelp.dll in the child (build-rel\w2-v266-initial-lit.log). Windows may insert
that compatibility image outside the PE import graph. Admit its measured static
closure before creation even when unused; do not disable compatibility handling
or silently bless an unknown image. The corrected two-test run passes in3.44s
(build-rel\w2-v266-apphelp-lit.log).

Before any compilation, ready-child enumeration must match pinned identities,
unique images and actual extents within the inventory. All dependency pins and
the full allowance survive unverified retirement. This host's14 admitted DLLs
require35258368 bytes; root image79822848 plus10027008 initial stack gives
125108224 startup bytes. The two retained startup-fault fixtures increase the
eventual baseline to552992768 bytes. These are observed fixture accounting,
not new product limits or a complete dynamic-loader proof.

The new standalone inspection-memory mode uses admission tokens, never host
pressure. It checks one-byte-short denial with zero native maps, actual native
failure under an enforced insufficient range with extension denied by the full
ledger, exact-full-cap success charged through real unmap, and failed-unmap
retention with test-only backing retirement and restored imports.
Public bridge24/profile242/private protocol7 and residency policy are unchanged.
General loader/stack/address accounting, fallible artifact transport, production
broker integration and the other existing W2 operation gates remain open.

At cleanba5d299b9fc2, main/package builds, owned provenance and matching compiler
DLL hashes pass. Native13 passes113.63s. All eight original17/19/21-control
DXBC/DXIL transports pass exact mode sequences, complete startup admission,
actual pinned loaded-image checks, failed-join pin retention, per-job baseline
restoration and zero active children. Both stopped-worker window paths and the
standalone four-case inspection-memory run pass. Static and PE linkage audits
keep the supervisor compiler-free; onecore adds the documented mapping API.
Actual same-shell-preflight check-feme passes4593 expanded/1510 physical cases
in712.43s,15 skipped/10 unsupported, with exactly checkpoint265's names plus
Tools/warp-worker-startup.test. Logs use build-rel\w2-v266-*; session
validate_w2_v266.ps1/audit_w2_v266.py retain exact audits and protected-history
checks. No CTS qualification, new public registration or full W2 closure is
claimed.

#### Checkpoint265 executable pin through unverified retirement

The isolation candidate retained its startup charge on unverified child
retirement but still closed the executable pin. Keep that pin alive together
with its conservative retained allowance. Strengthen the existing failed-join
fixture: run it before the independent failed-close pin leak, use the original
wait API to finish the real child, close its last captured process handle,
then require a write/delete open to fail with ERROR_SHARING_VIOLATION.
Any unexpectedly successful probe handle closes before subsequent size queries.
This isolates the missing file lifetime rather than observing another leaked
pin or a live child. Normal retirement and the existing charged-through-close
and failed-close controls remain.

The new regression reports startup-pin-retained=0 and exits1 before the fix
(`build-rel\w2-v265-before-pin-fix.log`), then reports1 and exits0 after it
(`build-rel\w2-v265-fixed-pin.log`). Worker startup allowance89849856 and the
eventual482476032-byte retained-fault baseline remain unchanged. This is not
production broker integration or complete startup accounting; W2 remains open.

The first clean focused run atd986f0bc4344 passes the executable's new pin
check but fails two FileCheck consumers because their old cleanup-before-join
ordering had not followed the deliberately changed fixture order. Keep that
failure in build-rel\w2-v265-order-failure.log and its source log; do not
reclassify it. Correct only the dependent check order in6fe9d922cda6.
At that clean revision, main/package builds, owned provenance and matching
compiler DLL hashes pass. Native12 passes112.15s. Both private-window paths
and all eight17/19/21-control transports pass; each transport explicitly checks
the surviving image pin, unchanged startup charge, exact mode order, per-job
baseline restoration, zero active children and compiler-free static/PE linkage.

Actual same-shell-preflight check-feme passes4592 expanded/1509 physical
cases/737.61s,15 skipped/10 unsupported, preserving checkpoint264's exact names.
Logs are build-rel\w2-v265-*; session validate_w2_v265.ps1/audit_w2_v265.py
retain the audit. Public bridge24/profile242 and residency policy are unchanged.

#### Checkpoint264 stopped-worker private-window transfer

Add a nonallocating transfer between exclusively owned admission reservations:
the global charge is unchanged, so another admission cannot steal the
transferred capacity. Its caller must first reduce any native source ceiling.
The compiler-free native window target and declared lit dependency exercise
an actual creation-time16MiB job, guarded4MiB child allocation and background
thread. Documented debug events hold all threads stopped; two counter reads
25ms apart verify the stop before measured private usage controls repartition.
An insufficient residual ceiling rejects before native mutation/allocation.
Native failure leaves ownership unchanged. Injected VirtualAlloc error8
preserves HRESULT80070008, transfers ownership back and restores both limits.
Positive64KiB parent allocation observes both reduced native limits and the
already-full ledger at the real allocation boundary.

Normal completion checks native child denial/recovery and guards. Cancellation
terminates the stopped child and drains outstanding debug events before
verified exit99/zero-active-child retirement. Parent contents survive both
paths, remain charged through actual VirtualFree, then restore the baseline
and allocation imports. The initial focused failure exposed an incorrect
E_OUTOFMEMORY expectation for native error8 and missing debugger-event cleanup;
the initial failure log is retained, not relabeled as passing evidence.

At clean109343a5ae3f, main/package builds pass with matching compiler DLL
hashes and owned native provenance. Native12 passes109.10s. Explicit waited
window launches with stdout/stderr handles pass both normal/cancellation
paths. All eight existing17/19/21-control transports retain their exact order,
semantic rejection controls, zero-active-child retirement, restored imports
and482476032-byte per-job baseline. Parent compiler-free static/PE linkage and
worker79785984-byte main image/10027008-byte initial stack remain unchanged.

Actual same-shell-preflight check-feme passes4592 expanded/1509 physical
cases/723.64s,15 skipped/10 unsupported, with exactly checkpoint263's names
plus Tools/warp-worker-window.test. Retained logs are build-rel\w2-v264-*.
The first standalone audit correctly rejected empty GUI-launch output; it
was a launch/capture failure, not a failed lit/native fixture. Explicit
Start-Process -Wait with redirected stdout/stderr supplies real handles and
checks the actual process exit. The corrected audit reuses the already-passing
clean main/package/native12 and eight-transport evidence before full validation.

This is a private-window primitive, not full startup accounting, production
compiler integration or a product limit. Public bridge24/profile242 and the
selected process-wide residency policy are unchanged. W2 remains incomplete.

#### Checkpoint263 transported compute-signature validation

Validate the retained compute signature before stage import rather than merely
checking its span and comparing copied bytes. Require exactly the canonical
two-word serialized header, the shared Core SignatureAbiVersion and zero
conventional I/O elements; compute system values use the frame ABI. Reading the
shared constant adds no Core/compiler library or allocating deserializer.

Private protocol7 adds two controls to every empty, raw/groupshared, external
and mixed transport. The worker changes either the signature ABI version or
its element count without damaging spans. Both must reject with zero invocation,
retire correctly and leave the final normal execution successful. Six focused
fixtures pass65.03s (`build-rel\w2-v263-initial-lit.log`). Clean30403bffe634
builds main/package with matching DLL hashes and native provenance. Native11
passes154.73s. All eight17/19/21-control transports check both signature
rejections, zero generated-code invocation, exact control order, normal
recovery, zero active children, restored imports and per-job482476032-byte
retained-fault baseline restoration. Static/PE linkage remains compiler-free;
including the shared Core version constant introduces no Core/compiler library.
The79785984-byte main image,10027008-byte initial stack and89849856-byte
startup allowance remain unchanged.

Actual same-shell-preflight check-feme passes4591 expanded/1508 unique physical
cases/860.89s,15 skipped/10 unsupported, preserving checkpoint262's exact names
(`build-rel\w2-v263-*`). No production behavior, bridge24/profile242, resource
classification or residency policy changes. General resource transport,
startup lifetimes and production worker integration still keep W2 open.

#### Checkpoint262 mixed-resource compiler-free execution

Extend the private experiment from empty/raw-only reflection to paired SM5.1
and DXIL execution of the existing mixed root-compatibility shader. Its five
declarations cover a nonuniform two-texture SRV array, texture UAV, sampler,
raw UAV and CBV across independent spaces. The DXBC assembly is generated from
that HLSL using the installed SDK compiler and checked through dxbc-as; tests
do not acquire a new SDK compiler dependency.

Private protocol6 adds the mixed selector while preserving existing empty,
raw/groupshared and external-symbol controls. The parent validates unique
declaration/range coverage, independent2/3/1 buffer/image/sampler prefixes and
complete original resource classifications before importing owned reflection.
Five normalized root bindings reuse the production checker after worker death
and shared metadata overwrite. A duplicate buffer identity with valid disjoint
physical slots and a wrong image dimension reject with zero invocation.

Borrowed preparation executes two groups against independent point/linear/null
oracles, live output/CBV/sampler rebinding, actual access denial, cancellation
without resource access, unwind and recovery. Every source word, unused output
texel, retired output and guard is checked. An initial diagnostic correctly
fails because the fixture supplied ResourceKind::CBuffer to the non-promoted
CBV raw-load ABI; using the existing raw descriptor ABI repairs the fixture
without changing production lowering/runtime semantics.

The strengthened paired fixtures pass52.48s, including native root
compatibility (`build-rel\w2-v262-strengthened-lit.log`). Clean f72d78adbd42
builds main/package with matching DLL hashes and native provenance. Native11
passes104.32s; all eight15/17/19-control transports pass exact control ordering,
zero-active-child retirement, restored imports, retained metadata and per-job
482476032-byte retained-fault baseline restoration. The mixed pair has17
controls each. Runtime helpers resolve parent-pinned __chkstk/powf/sqrtf;
static and PE import/export inspection confirms the parent remains compiler-free.
The79785984-byte main image,79822848-byte image allowance,10027008-byte initial
stack and89849856-byte startup allowance remain unchanged.

Actual same-shell-preflight check-feme passes4591 expanded/1508 unique physical
cases/806.91s,15 skipped/10 unsupported. Exact-name comparison preserves every
checkpoint261 case plus Tools/warp-compiler-mixed.dxasm. Final evidence is in
`build-rel\w2-v262-*`. No production compiler/root/runtime behavior changed;
checkpoint261's separate943 public/278 root controls are not relabeled as
rerun evidence. Production bridge24/
profile242, feature advertisements and residency policy are unchanged.
General signature/resource validation, additional startup lifetimes, production
worker integration and remaining admitted-operation matrices still keep W2 open.

#### Checkpoint261 shared compiler-free normalized root validation

Extract the existing normalized root projection/checker from
WarpShaderCompiler.cpp into WarpRootValidation, a static helper linked by both
the public compiler and the compiler-free supervisor. Requirement readers
project original declarations without constructing duplicate containers.
Retain the shared RootBindingPlanView compatibility algorithm, input/reader
validation, diagnostic details and native HRESULT propagation. The public
opaque-shader wrapper still requires a compute shader with retained bindings.

After worker retirement and shared metadata overwrite, the supervisor projects
its own retained original requirements into that exact helper. Empty and bound
fixtures check compatible roots, wrong-space rejection where a binding exists,
an actual normalized reader returning E_ABORT and subsequent successful reuse.
These checks precede generated-code invocation and do not borrow dead worker
storage or add a new metadata/worker capacity.

Initial six compiler/transport fixtures pass13.09s
(`build-rel\w2-v261-initial-*`). A subsequent guard-order review reproduces
the extraction's malformed-root access violation with an unreadable opaque
shader and a null/invalid-sized root. A shared input predicate restores the
original reject-before-shader-access order without duplicating guard logic.
The new focused regression fails0xc0000005 before the fix; all seven
compiler/root/transport fixtures then pass17.00s. Superseded broad validation
was stopped; `w2-v261-pre-guard-*` and `w2-v261-guard-{repro,fix}*` retain that
history, not final-code acceptance.
Clean guarded3210af44782d builds main/package with matching compiler DLL
hashes/native provenance. Native10 passes57.60s; exact943 public controls
(941 required) pass330.84s; all11 quota phases, three calibrated allocator
probes and278 additional public root controls/198.53s pass. Both native and
normalized root allocation observers pass, with normalized match/rejection/
error/recovery still making zero observed CRT allocations. All six15/17/19-
control transports check retained root metadata, exact reader-error propagation,
recovery and per-job482476032-byte retained-fault baseline restoration.
The worker's79785984-byte main image still fits79822848 admitted bytes;
the10027008-byte stack and89849856-byte startup allowance are unchanged.

The calibrated construction observer still demonstrates unadmitted compiler
work: warmed success583 requests/151356 cumulative bytes before first admission;
first-callback denial585/152444, with genuine E_OUTOFMEMORY, null shader and
restored imports. These are direct-import cumulative requests, not total/live/
peak memory. Actual same-shell-preflight check-feme passes4590 expanded/
1507 unique physical cases/522.84s,15 skipped/10 unsupported, preserving
checkpoint260's exact names. Final logs use `build-rel\w2-v261-*`.

The supervisor adds
FeMeWarpRootValidation/FeMeDXILBindingRuntime and LLVM BinaryFormat/TargetParser
to its existing CPU runtime/Support linkage; it remains free of compiler DLL,
IR, MLIR and ORC dependencies. General metadata/signature fixtures, remaining
image/stack/address/startup lifetimes and production worker integration remain
required. Public ABI/bridge24/profile242 and residency policy are unchanged.
W2 remains incomplete.

#### Checkpoint260 admitted worker executable and initial stack

Pin the actual worker executable with read-only sharing, retaining its file
identity against write/delete while preparing and retiring a child. Read
bounded DOS/PE64 headers without a mapping or compiler linkage; reject invalid,
truncated and overflowing image/stack extents. Reserve complete allocation-
granularity-rounded SizeOfImage and SizeOfStackReserve before CreateProcessW.
Hold both through process/thread retirement and file closure. Failed close
retains the charge; Child's uncertain-retirement path also retains it.

Before ResumeThread, get the actual suspended thread context and walk its
initial stack reservation with VirtualQueryEx. Independently identify the
worker's actual MEM_IMAGE mapping by mapped filename and walk its complete
reservation. Require the image to fit its admitted rounded extent and the
stack to match its complete admitted reserve. On this ARM64 build, the
79781888-byte image fits79822848 admitted bytes; the actual10027008-byte stack
matches its rounded PE10000000-byte reserve. Their89849856-byte allowance is
conservative and separate from the enforced private-commit window, not a
scratch multiplier or a measured resident-memory total.

Controls leave exactly one byte insufficient for startup admission and require
no CreateProcessW call, observe a real write/delete sharing violation without
modifying the executable, extend native creation-failure rollback and actual
failed-join retention, and observe the native file close's prior charge.
One injected close failure retains its allowance and file handle; a fresh
owner recovers and imports are restored. Every ordinary process's creation
charge includes its own startup allowance. Initial four fixtures/all six
paired DXBC/DXIL transports pass8.84s (`build-rel\w2-v260-cleanup-*`).
Clean committed caa227bb8560 builds main/package with matching compiler DLL
hashes/native provenance, passes native9/56.01s and all six15/17/19-control
transports. Every process's own89849856-byte startup allowance precedes
creation and every job restores the482476032-byte explicit retained-fault
baseline. Actual same-shell-preflight check-feme passes4590 expanded/
1507 unique physical cases/518.59s,15 skipped/10 unsupported, preserving
checkpoint259's exact names. Logs use `build-rel\w2-v260-*`.

Additional loader DLLs, additional thread stacks and other address/startup
infrastructure remain unaccounted; this does not establish a general worker
boundary or production integration. Shared-view address reservations, general
metadata/signature fixtures, unknown foreign-layout clean refusal and remaining
admitted-operation matrices remain. Protocol5/bridge24/profile242 and the
selected process-wide residency cap are unchanged. W2 remains incomplete.

#### Checkpoint259 admitted process-attribute storage

Replace uncharged HeapAlloc attributes with a complete pre-admitted,
granularity-rounded committed VirtualAlloc owner. Keep the native size query
and staged initialization; failure publishes no partial owner and rolls back.
Hold the charge through native attribute-list deletion and VirtualFree;
failed free retains it. Reuse the actual allocation-granularity mechanism for
owner/shared/attribute mappings, and reuse the existing executable-local
VirtualAlloc/VirtualFree observer for focused attribute controls.

Controls check no allocation at quota, native null-return rollback, exact
pre-allocation charge, charge-through-free, retained failed-free storage and
fresh recovery. Every process-creation observation includes its actual
attribute charge. Explicit lit markers require the new controls. Four focused
fixtures/all six paired transports initially pass8.27s
(`build-rel\w2-v259-initial-*`). Clean committed c4326f8c60d4 builds
main/package with matching compiler DLL hashes/native provenance, passes
native9/50.54s and all six15/17/19-control transports. Actual attribute
capacity is65536 bytes; per-job pre-creation charges include it and every
job restores the302776320-byte explicit retained-fault baseline. Actual
same-shell-preflight check-feme passes4590 expanded/1507 unique physical
cases/533.28s,15 skipped/10 unsupported, preserving checkpoint258's exact
names. Logs use `build-rel\w2-v259-*`.
This covers caller-owned attribute storage, not unknown OS/kernel bookkeeping,
image/full-stack/address/startup/other infrastructure, general metadata or
production integration. Public compiler behavior and protocol5/bridge24/
profile242 remain unchanged. W2 remains incomplete.

#### Checkpoint258 admitted shared transport backing

Replace the experiment's uncharged pagefile section/view with an owning
Transport. Reserve its complete granularity-rounded message/input/payload/
guard capacity before CreateFileMappingW. Stage native creation/map work in a
temporary owner so failure publishes no partial output and refunds only after
successful cleanup. Keep the charge through parent UnmapViewOfFile and
CloseHandle; failed cleanup retains it. Child's uncertain-retirement path
additionally retains the shared section charge, since inherited mappings may
survive the parent's view/handle.

Actual executable-local observation of CreateFileMappingW, MapViewOfFile,
UnmapViewOfFile and CloseHandle verifies pre-allocation charges, no allocation
at quota, native null-return rollback and charge-through-cleanup. Bounded
unmap/close failures retain their real backing and permit fresh recovery;
all imports are restored. Every actual process's pre-creation expected charge
includes its own section, and failed-join accounting includes both the worker
window and shared backing. Explicit lit markers require these controls.

Initial four fixtures/all six DXBC/DXIL transports pass8.86s
(`build-rel\w2-v258-initial-*`). Clean committed2a42b166ac6e builds
main/package with matching compiler DLL hashes/native provenance, passes
native9/49.12s and all six15/17/19-control transports. Mapping/import/
retention assertions pass with196608-byte sections and a302710784-byte
explicit retained baseline restored by every job. Actual same-shell-preflight
check-feme passes4590 expanded/1507 unique physical cases/523.72s,15 skipped/
10 unsupported; exact checkpoint257 names are preserved. Logs use
`build-rel\w2-v258-*`.
This covers shared physical backing once, not per-view address reservations,
kernel mapping bookkeeping, process attributes, image/full-stack/startup/
other infrastructure, general metadata or production integration. The public
compiler implementation, protocol5/bridge24/profile242 and the remaining W2
gates are unchanged. W2 remains incomplete.

#### Checkpoint257 admitted enforced worker window

Reserve the enforced256MiB private-commit allowance from the existing global
ledger before creating the job/process; transfer it to Child only after
successful creation. Retain it through process join, verified zero active
job members and handle retirement. Reuse one job-retirement helper in normal
and cleanup paths. Uncertain join retains the full charge; the tight-OOM
probe's temporarily lowered job cap does not release the original window early.

Actual executable-local CreateProcessW observation checks exact charges before
every real creation, quota denial without creation and native failure rollback.
Two bounded join failures exercise an actual child and retain its256MiB
allowance. A separately captured process handle proves exit after job closure;
the original owner's conservative retained charge remains unavailable. All
creation/join imports are restored and fresh workers recover. With the earlier
owner/arena/unwind fault controls the explicit retained baseline is302120960
bytes. These are withheld logical allowances, not actual256MiB pressure loads.
The six transport RUN lines explicitly select the existing1GiB override so
fault-control recovery does not depend on host RAM. Production policy remains
automatic min(1GiB, physical RAM/16) or its explicit byte setting, never threads.

Initial three fixtures pass4.80s. With join-failure controls and explicit
fixture configuration, four fixtures/all six DXBC/DXIL transports pass8.80s
(`build-rel\w2-v257-{initial,join}-*`). Clean committed36cadfc75fd7 builds
main/package with matching compiler DLL hashes/native provenance and passes
native9/51.34s plus all six15/17/19-control transports. Every actual creation
has its exact expected prior charge; all jobs restore the explicit retained
baseline. Quota/native-creation failures, uncertain-join retention, confirmed
post-close child exit and restored imports pass. Actual same-shell-preflight
check-feme passes4590 expanded/1507 unique physical cases/564.27s,15 skipped/
10 unsupported; exact checkpoint256 physical names are preserved. Logs use
`build-rel\w2-v257-*`. Job private commit still does not admit shared mappings, mapped
images, complete stack/address reservations or startup/other infrastructure.
General metadata and production integration, the in-process construction
counterexample, unknown-layout clean refusal and other W2 gates remain open.
Protocol5/bridge24/profile242 are unchanged; W2 remains incomplete.

#### Checkpoint256 admitted parent artifact storage

Replace the experiment's uncharged stack artifact with a fallible, stable,
granularity-rounded committed owner, including inline metadata/ranges and the
optional executable stage. Reserve its complete mapping before allocation and
hold its lease outside destruction until actual VirtualFree. Separately reserve
the entire16MiB executable/groupshared arena before allocation. Native failure
rolls back pending leases without modifying an existing owner. Failed frees
retain charges; failed unwind removal retains the referenced mapping/imports.
This closes those experimental storage lifetimes, not production compilation
or worker/startup/image/full-stack/shared-transport accounting.

Share the existing executable import-slot test helper rather than duplicate its
PE traversal. Actual VirtualAlloc/VirtualFree observation checks exact charges
before allocation and through deallocation, no allocator call on quota denial,
unchanged output, bounded native null-return rollback and fresh recovery.
Owner/arena failed-free and registered-unwind failure controls intentionally
leave their backing charged until supervisor exit. On this ARM64 host the
owner is131072 committed bytes and the retained negative-control baseline is
33685504 bytes; each actual compiler job must restore that baseline. The
registered-table control verifies preservation, not synthetic-code execution.
Ordinary transports retain their real generated-code/unwind oracles.

The first launch stopped before building because git-clang-format returned1
after successfully formatting files; the corrected build/native9 pass54.53s.
After adding actual registered-unwind failure coverage, the focused DXBC
experiment also passes (`build-rel\w2-v256-{initial,unwind}-*`). Clean committed
344acfb1a854 then builds main/package successfully, matches compiler DLL hashes
and native provenance, and passes native9 plus all six DXBC/DXIL15/17/19-control
transports. All native allocation, failed-cleanup and per-job ledger assertions
pass; the parent retains CPU-runtime/Support/Demangle-only static linkage.
Actual same-shell-preflight check-feme passes4590 expanded/1507 unique physical
cases/541.66s,15 skipped/10 unsupported, preserving checkpoint255's exact names.
Logs use `build-rel\w2-v256-*`. The public compiler implementation is unchanged
from checkpoint255, so its943 public controls/eleven quota phases are not
relabelled as rerun here. The isolation lit fixture additionally requires the
new admission/cleanup/import-restoration markers explicitly.
Protocol5/bridge24/profile242 and the public compiler path remain unchanged.
W2 remains incomplete.

#### Checkpoint255 reusable process-wide admission ledger

Move the existing policy, reservation and retained-memory callback code into
WarpMemoryBudget.cpp, preserving cap selection, locking, diagnostics, headroom
checks, token allocation/release order and retained-leak behavior. Update every
heap consumer source list so each module has one implementation. The compiler
callback getter delegates to the common provider. The compiler-free supervisor
also compiles that Windows-only source, without heap/DDI/compiler linkage.
Its focused control verifies real ledger charging including token storage,
logical over-cap denial/null output, full release and fresh recovery; no host
pressure or alternate cap is introduced.

Initial main/package builds succeed, including package /W4 /WX. Native9 pass
53.84s (`build-rel\w2-v255-initial-{build,native}.log`). Clean committed source
c3f4e0377fa9 then passes native9/50.07s, exact943 public controls/332.86s
(941 required), all eleven actual quota phases and278 extra public root
contracts/130.22s. Calibrated native/bridge/root/residency/ownership allocator
controls and all six paired transports pass. Each compiler-free supervisor
reports real callback reserve/deny/recovery PASS and retains its previous
CPU-runtime/Support/Demangle-only static linkage plus the direct budget object.
Main/package compiler hashes match. Actual same-shell-preflight check-feme
passes4590 expanded/1507 unique physical cases/544.27s, with15 skipped and10
unsupported; the exact physical names equal checkpoint254. Logs use
`build-rel\w2-v255-*`. Both actual construction probes still observe585
requests/152444 cumulative requested bytes before admission; this extraction
does not repair that counterexample. Actual parent owner/mapping and worker/shared/
startup/image/stack lifetime charges and production callback integration remain
open; this extraction itself admits none of those omitted lifetimes.

#### Checkpoint254 complete-field compute metadata transport

The worker's public binding enumeration loses original function, root flags,
raw-root eligibility/alignment and distinctions needed by later parent
consumers. Add a private borrowed original-requirement getter; no new DLL export
or bridge/profile change. Pointer-free protocol5 retains every original field.
Also retain entry name, root-constant coordinates/minimum offset, sampler-heap
use, static indices, signature bytes and side-effect flags. Bound counts/spans,
reject capacity overflow explicitly and back stage views with parent-owned
metadata, not the shared message. Test ownership by overwriting transport
metadata/indices/requirements after the worker retires, before invocation.

New modes14/15 corrupt original raw-root eligibility and an entry-name offset.
Both reject with ERROR_INVALID_DATA, zero invocations, intact guards and fresh
recovery; empty transports also cover the span failure. Initial paired six
transports pass three lit controls/4.49s; expanded ownership checks pass3.46s.
An actual DXIL buffer run retains flags16, signature8 bytes and one static index
after overwrite; original function name and4-byte raw-root alignment survive.
Evidence: `build-rel\w2-v254-{initial-*,retained-*}.log`.
Clean1dd4c1da5f07 passes native9/50.51s, exact943 public controls/331.13s
(941 required), all11 quota phases, existing actual native/bridge allocator
probes and278 additional public root controls/130.72s. Both15-control empty,
both17-control buffer and both19-control CRT transports pass. Independent
auditing checks two retained-metadata successes/retirements per transport,
malformed modes14/15 as applicable, no invocation on rejection and exact
compiler-free static linkage. Actual same-shell FeMe-preflight check-feme
passes4590 expanded/1507 unique physical in535.54s,15 skipped/10 unsupported,
with every physical name equal253. Original getter is not DLL-exported.
Both actual warmed construction observations remain585/152444 requests/
cumulative requested bytes before admission, not retained/live/peak memory.
Full evidence: `build-rel\w2-v254-{committed-*,check-feme,construction,
supervisor-static-link,full-source}.log`; exact session audits retain source
and selection identities. Fixed64-record/64KiB metadata
capacities remain test-only and unadmitted, not a production policy. General
signature validation/fixtures, fallible charged parent ownership and complete
worker/startup/image/stack/shared lifetime integration still gate W2.

#### Checkpoint253 native normalized-root consumer

Replace native pipeline serialized-root parsing with checked readers over the
retained native owner under RootSignatureLock. Remove serialized fields/leases,
scratch conversion arrays and D3D12SerializeVersionedRootSignature, including
its Blob construction before output-size admission. Native creation explicitly
retains known/local flag constraints and cross-class descriptor-slot overlap;
the bounded4096-combination actual serializer probe previously observed2049
accepted/2047 rejected/zero unexpected flag results.

Add focused native creation/sizing controls for invalid flags/local combinations,
adjacent/APPEND/same-class aliases and unbounded cross-class overlap, plus guarded
failure outputs and recovery. Initial native sweep catches the stale empty-root
minimum (formerly larger because of serialized storage); use the actual owner
size, not a dummy charge. Corrected native9 pass47.68s. The package's /W4 /WX
build catches shadowed Flags; rename RootFlags without weakening warnings.
The exact-export audit also catches the additive252 export; update its explicit
allowlist.

The initial packaged memory control returns overall success but the independent
phase audit correctly rejects it: both intended reflection/control-block windows
hit reflection. Actual query-row delta is16 bytes; the second has693 free before
the708-byte reflection request. Reduce8422 timestamp rows to8419, leaving33
bytes after reflection for genuine104-byte control-block denial. All11 distinct
quota diagnostics then pass with no removal and held replay recovery.
Native PE imports contain no D3D12Serialize entry. Preserve all failed logs;
evidence is `build-rel\w2-v253-{initial-*,root-charge-*,corrected-package-build,
root-memory-admission,export-*,quota-calibration-build,
calibrated-memory-admission,native-imports}.log`.
Clean2b12f9a48172 passes native9/48.50s, exact943 public/327.76s (941 required),
all11 quota phases, ownership/three existing actual allocator probes and all
six paired worker transports with native-stage retirement. Nine actual native
root allocation controls preserve prior statuses and zero requests. The actual
normalized bridge probe again observes legacy1/504 versus normalized zero on
positive/uncovered/malformed/recovery, with calibration4/192 and restored imports.
An additional exact278 public compute-root-validation/indirect-root/unbounded/
large-static selection passes134.42s. Actual same-shell FeMe-preflight
check-feme passes4590 expanded/1507 unique physical in535.47s,15 skipped/
10 unsupported; exact physical names equal251. The independent final audit
checks actual selection names, source identity, counts and allocator results.
Compiler construction remains a counterexample: warmed success observes585/
152444 and first-callback denial583/151356 before admission (requests/cumulative
requested bytes, not retained/live/peak/total memory). Logs:
`build-rel\w2-v253-{committed-*,check-feme,construction,full-source}.log`.
General original
metadata transport, fallible parent ownership, compiler/worker full lifetime
admission, unknown-layout clean refusal and remaining W2 operations stay open.

#### Checkpoint252 normalized-root bridge

Add a checked borrowed private ABI projection into the shared root checker;
retain all existing layouts, bridge24 and the serialized API. Use complete
original retained requirements, not lossy public binding enumeration. Validate
every declared row; preserve callback E_OUTOFMEMORY/E_FAIL, including a failure
after initial validation, and reject S_FALSE as malformed declared input.
Existing compatibility controls compare serialized and normalized paths,
including2033 samplers. Malformed envelopes/readers/overflow/filter and fresh
recovery are covered. Initial test compilation finds an existing local-name
collision; rename InvalidBytes without weakening warnings. Initial corrected
root test passes6.57s; the late-reader control passes15.64s.

The actual compiler CRT-import observer calibrates4 requests/192 bytes, then
observes one504-byte request for equivalent serialized acceptance and zero
requests for normalized acceptance, uncovered rejection, malformed rejection
and recovery. Imports restore successfully. Diagnostics print bounded scalar
requirement/failure data, not allocated LLVM errors or arbitrary function names.
Evidence: `build-rel\w2-v252-{normalized-allocation-probe-build,
normalized-allocations,late-reader-build,late-reader-root}.log`; retain the
initial collision build failure separately. UMD integration, clean public/full
regressions and production worker/lifetime admission remain pending.

#### Checkpoint251 native root-validation scratch

Source review of the next native normalized-root consumer finds original
validateRoot allocating an extent array without a prior reservation. A bounded
actual Debug UMD/PDB function probe, with a forwarded positive CRT allocation-hook
calibration, measures one allocation on accepted CBV, finite/unbounded table,
sampler and2033-sampler roots and on early/late overlap rejection. Empty roots
allocate zero. Preserve both the initial seven-control and expanded nine-control
counterexample logs under `build-rel\w2-v250-root-allocation-*.log`.
The diagnostic's initial /W4 /WX build catches one size_t-to-UINT conversion;
the explicit cast fixes it without weakening flags.

Replay the previously validated original input prefix in the existing overlap
check instead of copying extent records into heap storage. Keep validation/error
order, all native namespace/space/visibility checks and bounded arithmetic.
Quadratic pairwise complexity is unchanged; scratch is constant stack storage.
The same nine actual controls now observe zero allocation requests, with the
positive CRT calibration still one; native9 PASS/49.49s. Evidence:
`build-rel\w2-v251-{initial-build,root-allocation-probe,initial-native}.log`.
Cleanddcda959e45a passes native9, exact943 public controls/348.60s (941 required),
all11 quota phases, ownership/three actual allocator probes and all six paired
stage transports with retirement. The committed native root allocation probe
also passes all nine controls with zero requests and preserved statuses.
Actual same-shell-preflight check-feme passes4590 expanded/1507 unique physical
in521.04s,15 skipped/10 unsupported. Exact physical names match250 completely;
the post-run audit independently verifies expanded/physical counts, source
identity, skips/unsupported, no failed cases and actual root-allocation results.
Both compiler-construction observations remain585/152444 before first admission.
Separate public pipeline root parsing, general compiler construction, worker
lifetime admission and W2 remain open.

#### Checkpoint250 shared normalized-root checker

Extract root coverage/compatibility from the IR-linked root-plan implementation
into a separate BinaryFormat/Support-only runtime library. Callback readers
project actual normalized owner records; they do not allocate/copy binding
containers. Structured failures retain coverage cursor and sampler details,
with existing LLVM diagnostic formatting only in the compiler wrapper.
The existing captured-requirement/IR validation matrix now exercises this shared
algorithm. Two additional flat-layout tests use stack-owned records without
parsing; check complete ranges, visibility, UINT32_MAX, root SRV/UAV eligibility,
static sampler modes and native heap flags, and observe a subsequent owner
record change. Initial root33 PASS/1ms; compiler/native-test targets build.

Cleanaf422e78057a passes native9, exact943 public controls/335.74s (941 required),
all11 quota phases, ownership/actual allocator probes and all six paired stage
transports. Actual same-shell-preflight check-feme passes4590 expanded/
1507 unique physical in547.57s,15 skipped/10 unsupported. Exact-name auditing
preserves every non-DXIL physical name and verifies the complete DXIL partitions.
The outer validator's extra audit was unreachable after its nested scriptblock
exit; run the exact-name audit separately against the successful retained log,
not by rerunning or relabeling the suite. Both the standard full audit and this
separate audit pass. Runtime object undefined symbols are only visibility
validation, assertion and security cookies; visibility validation is a generated
enum switch. No allocator, LLVM Error or IR linkage is introduced in that object.
Production compiler construction still precedes admission: both success/denial
observe585 requests/152444 cumulative requested bytes before the first callback,
not retained/peak/total bytes.
Public native pipeline validation still reparses
serialized roots into an owned RootBindingPlan; next expose checked native
normalized projections and native error reporting. Complete original binding/
reflection/signature transport, fallible parent construction, worker integration/
full lifetime admission and unknown-layout refusal remain. No ABI version,
profile, capability or residency-policy change; W2 remains open.

#### Checkpoint249 runtime-stage public and graphics storage

SharedShader stores shared ExecutableStage ownership; ordinary compiled pointers
convert without allocating a new control block. GraphicsPipeline and patch/
geometry/task/mesh execution use runtime-stage interfaces. Binding helpers borrow
ResourceInfoView and execution callbacks retain a view with dispatch lifetime.
The private worker getter now exposes the runtime interface, not a required
CompiledStage downcast. FeMeGraphics depends on FeMeTargetCPURuntime; tests that
actually compile shaders declare their compiler dependency explicitly.

Signature lookup borrows the stage's signature span instead of copying a full
artifact with resource arrays. Fragment coverage/depth decisions read the same
discard/demote/memory/early-test side-effect bits directly, avoiding another
artifact snapshot. No new public ABI, ownership allocation or admission policy.
The public compilation implementation remains in-process.

The new native vertex case has no JIT/compiler-owned stage: a type-erased owner
holds its signature and actual resource-range storage, the graphics pipeline
retains it after the original shared reference retires, and reflected heap
slot2 feeds three permuted invocations with independent expected outputs.
Metadata ownership retires exactly once after execution.

Initial build and graphics431 pass (12.365s); focused native9 pass52.62s.
The dependency cleanup also exposes an existing ImageFixture.cpp switch warning
for two planar formats; it is not suppressed or incorrectly called warning-free.
Logs: `build-rel\w2-v249-{initial-build,graphics,initial-native}.log`.
Clean committed/full validation is pending. Finish complete original metadata/
binding transport, fallible parent ownership, shared normalized root validation,
production worker integration and all corresponding lifetime charges, plus the
other explicit W2 prerequisites. This consumer migration does not close W2.

Clean16da880dfe9a passes native9/46.97s, exact943 public controls/352.53s
(941 required), all11 quota phases, ownership/trace controls, actual allocator
probes and all six direct transports with stage retirement. The subsequent
required full build catches a Vulkan test's former transitive dependency on
CompiledStage.h: four member calls see only a forward declaration. Add that
test's explicit compiler include, without restoring compiler headers on runtime
graphics consumers. Preserve the failed build as
`build-rel\w2-v249-initial-check-feme.log`; it is not a suite execution.
Public/native evidence remains pinned to16da's identical functional library
sources, not relabeled as fresh runs after the test-only correction.

Clean68a16b69c5dc builds FeMeVulkanTests successfully, relinks main/package with
matching compiler hashes and exact source provenance, then runs the actual
same-shell-preflight check-feme target:4588 expanded/1506 unique physical PASS
in545.78s,15 skipped/10 unsupported. The exact unique physical names preserve
all non-graphics tests and the graphics shard set is complete.
`build-rel\w2-v249-full-corrected-{source,build,provenance,vulkan-preflight}.log`
and `build-rel\w2-v249-check-feme.log` preserve this distinct corrected run.
This closes checkpoint249 validation, not W2 or production admission.

#### Checkpoint248 compiler-free stage ownership and invocation

`ExecutableStage` owns native storage through a type-erased deleter and borrows
typed reflection and signature views. `CompiledStage` retains LLVM/ORC, its
owned metadata and existing metadata API, deriving from this runtime base.
Custom move construction/assignment rebind borrowed views after moving owned
strings and containers; a focused real-shader test destroys the source and
executes through the moved stage's runtime interface.

`FeMeTargetCPURuntime` splits executable invocation and resource preparation
from compiler construction, linking only LLVM Support. Read-only heap
preparation accepts `ResourceInfoView`, preserving ordinary owned callers
through implicit borrowing. The compiler-free transport parent copies actual
range metadata into typed fixed storage, imports a runtime stage, and uses
checked caller-owned descriptor preparation. Rebinding refreshes that prepared
storage rather than relying on raw descriptor aliases. Its runtime storage
owner retires sections, unwind registrations and retained parent-module
references; paired empty/buffer/CRT fixtures require actual retirement after
the existing scalar, denial, cancellation, recovery and unwind checks.

The initial build passes, the real-shader move test passes, and all9 focused
native fixtures pass in50.05s. Logs:
`build-rel\w2-v248-{initial-build,runtime-move,initial-native}.log`.
Clean committed/full validation is pending. Public/shared graphics storage migration,
complete reflection/signature/original-binding transport, fallible parent
ownership, normalized root validation, production worker integration and full
admission remain open. No bridge/profile/registration or policy changes.
The production pre-admission compiler counterexample is not closed; neither
prototype resource capacities nor this runtime split complete W2.

The first committed public sweep catches a coupled test calibration regression:
942/943 pass, but the memory probe reaches reflection rather than the required
control-block denial. The larger real stage adds240 bytes across the two
startup stages and120 bytes for the attempted stage. Its16-byte timestamp
payload windows are recalibrated by23 entries (368 bytes), preserving distinct
reflection/control-block failures. The mandatory phase diagnostic, not merely
clean OOM or the harness exit code, detects and verifies the correction.
The full native quota probe and exact public memory case pass (public4.80s).
Original failing evidence is retained in
`build-rel\w2-v248-initial-committed-public.log` and initial committed native logs;
recovery evidence is `build-rel\w2-v248-calibration-{build,memory,public}.log`.
These are diagnostic test inputs, not production admission constants or a
scratch-size estimate. Clean full validation still remains pending.

Corrected clean implementation `9d3a44afbefe` subsequently passes native9
in47.07s, exact943 public controls in322.25s (941 required plus the existing
two placed-residency diagnostics), all11 native quota phases, both
metadata-limit markers, owner/cell recovery, trace modes, shared allocator
denial/order and three calibrated actual-allocation probes. Both direct empty14,
buffer15 and external17-control DXBC/DXIL runs pass. Each successful transported
stage actually releases its executable mappings, unwind registrations and
retained executor-module references. The parent static dependency graph contains
only FeMeTargetCPURuntime, LLVMSupport and LLVMDemangle plus platform libraries;
PE imports also exclude the compiler DLL. This proves the runtime separation,
not complete process-wide memory admission.

Actual same-shell-preflight `check-feme` passes4587 expanded/1506 unique physical
in535.57s,15 skipped/10 unsupported. The post-run audit initially retained247's
1505 physical count and rejected the successful log. Comparing exact names
shows CPU gtest partitions change from12 to13; all non-CPU physical names are
identical. The corrected audit validates that same successful run without
relabeling or repeating it. Profile242/bridge24 and10955 required/10976 public/
11010 total registrations remain unchanged. No CTS execution is claimed.
The restored compiler observer still sees585 requests/152444 requested bytes
before the first reservation on success; its denied run sees583/151356 before
denial. These are cumulative direct-CRT requests, not retained/peak/total bytes.
The production counterexample remains open.

Logs: `build-rel\w2-v248-{full-source,committed-build,committed-native-*,committed-focused,committed-public,committed-ownership,committed-*-allocations,construction,committed-isolation-dxbc,committed-isolation-dxil,committed-binding-dxbc,committed-binding-dxil,committed-external-dxbc,committed-external-dxil,supervisor-imports,supervisor-static-link,compiler-exports,binary-hashes,vulkan-preflight,check-feme,final-audit}.log`.
Tested compiler/main/package SHA256:
`d809d87923c130af754057859b0d4516ce07e265c0c529ce222f948d999a5d2a`;
shim `186e01f595ddc590c05bdfd141c0b2a3a2260a58f27ac06b39fcf487e1390361`;
worker `c5a50551480b16ef3056e6f2ac563134035ee9728deaec8ba84b2a0ceff3f4fa`;
parent `cf8ea13c7848d1c553694942005751c0091f6bdd8a52a82b7903b594fa2760cf`.
These identify the fully tested implementation, not later provenance relinks.
Finish public/runtime stage storage, complete original metadata transport,
normalized root validation and production worker/full lifetime accounting,
alongside the other explicit W2 prerequisites; W2 remains incomplete.

#### Checkpoint247 parent-resolved external references

A real grouped sine DXIL fixture reproduces the checkpoint246 limitation:
ordinary worker compilation succeeds while transport reports an unsupported
undefined sinf symbol. The new optional COFFSymbolLookup replaces ORC's default
process-symbol generator on explicit linking; it cannot be combined with native
Memory callbacks or used without an alternate memory manager. Ordinary C exports
keep default lookup and existing admission. No public ABI/profile change.

Protocol4 carries bounded external names. The parent enumerates its own modules
and resolves exports, retaining the actual target module through artifact
retirement, including forwarded targets. Missing exports do not silently become
other loader errors, and loader failures are propagated rather than mislabeled
as missing symbols. The worker receives only actual executor addresses. No
parent LLVM/ORC reconstruction or worker-address fallback occurs.

Paired DXBC/DXIL kernels add quantized sine values for all four quadrants to the
existing180-word scalar oracle while preserving groupshared exchange, rebinding,
access denial, cancellation, recovery and Windows unwind checks. External runs
have17 controls: missing parent resolution must fail even though worker sinf
exists, malformed oversized symbol packets reject at Symbol8, and neither case
invokes or reports fabricated OOM. Empty and ordinary buffer runs retain14/15.
Fixed module/symbol capacities are prototype limits, not new product settings.

Pre-change log: `build-rel\w2-v247-libcall-before.log`. Initial warning-free build
and focused5 pass8.46s:
`build-rel\w2-v247-external-{build,tests}.log`.
After preserving actual loader errors separately from absent exports, the final
focused5 pass9.33s in `build-rel\w2-v247-loader-errors-{build,tests}.log`.
These are preliminary, not clean committed/full-suite evidence. Complete
general reflection/signature/ownership transport, import/synthetic/common/multiple
objects, public compilation, full startup/worker/parent/artifact admission,
unknown-layout clean refusal and remaining W2 admitted-operation gates.

Clean implementation `4b3216a384ba` subsequently passes native9 in47.47s,
exact943 public controls in329.74s (941 required plus the two existing
placed-residency diagnostics), all11 native quota phases, both metadata-limit
markers, owner/cell recovery, trace modes, shared allocator denial/order and
three calibrated actual-allocation probes. Both direct empty14-control,
buffer15-control and external17-control DXBC/DXIL experiments pass. Missing
parent symbols fail without child fallback or invocation; malformed names fail
at Symbol8; real CRT math, all180 results, guards, cancellation, recovery,
unwinding and retired jobs pass. The independent restored compiler observer
still measures585 calls/152444 cumulative requested bytes before the first
reservation, including when that reservation denies everything. These are not
retained/peak/total bytes.

The committed build is warning-free; exact native provenance and matching
main/package DLLs pass. Profile242/bridge24 and10955 required/10976 public/
11010 total registrations remain unchanged. Actual same-shell-preflight
`check-feme` passes4586 expanded/1505 unique physical in523.74s,15 skipped/
10 unsupported. The one extra physical test is the genuine external-reference
DXBC fixture; no CTS execution is claimed.
Logs: `build-rel\w2-v247-{full-source,committed-build,committed-native-*,committed-focused,committed-public,committed-ownership,committed-*-allocations,construction,committed-isolation-dxbc,committed-isolation-dxil,committed-binding-dxbc,committed-binding-dxil,committed-external-dxbc,committed-external-dxil,supervisor-imports,compiler-exports,binary-hashes,vulkan-preflight,check-feme}.log`.
Tested compiler SHA256:
`795f514519328e5df93cb62fb162730921d92ccb0d519a3adfb9baa595e3011b`;
shim `dbfa8c4e8206685def1f09edf31e9155812b8c1ba96adf219a8d0eb66f6c5dbf`;
worker `6fa8ae1ca76ccb55376d308661a2dde4bb27abb6a3520a5444d748a5f1eba952`;
parent `ef396ce921b236b1b61922f26c2bf0ab38bde014ebb4a77a02a0496e0ac93f28`.
These identify the fully tested implementation, not later provenance relinks.
W2 remains incomplete on the explicitly listed production/admission gates.

#### Checkpoint246 parent-bound buffer transport

The test worker now transports pointer-free CPU bound-range assignments,
physical heap prefixes, groupshared size/alignment and existing C-ABI binding
requirements. The compiler-free parent validates the fixture's raw-u0 contract
and bounds, then places its descriptor at the actual reflected heap slot.
Groupshared storage occupies a dedicated64KiB slab inside the existing16MiB
arena; sections cannot overlap it. Fixed64-entry reflection capacity and the
single-UAV fixture are test limits, not new product admission settings.

The existing paired DXBC/DXIL grouped shaders execute after worker retirement:
six5x3x2-thread groups exchange neighboring values through shared storage and
read/write180 words. Independent scalar oracles check every result and outer
canaries. Descriptor rebinding targets a second parent buffer without changing
the first; real executed-access denial and execution cancellation leave storage
unchanged, and fresh data/dispatch recover. Shared and section canaries are
checked after invocation. Table-driven Windows unwinding remains required.
Fifteen buffer controls add invalid reflected heap-slot rejection after successful
native compile with zero invocations; empty fixtures retain their14 controls.

Object undefined symbols fail explicitly in the worker instead of allowing
child-process addresses into parent execution. External resolution is still
unimplemented; this is a test safety boundary, not a new approved public
clean-refusal exception. A review also closes a parent fail-open condition:
compound boolean assignment evaluated invocation even when an earlier envelope/
retirement invariant had failed. Invocation now short-circuits on all prior
checks and rechecks section canaries afterward.

The initial focused4 pass7.66s. A worker-only unused SharedCapacity constant is
moved into the parent branch; the subsequent build is warning-free and both
direct fifteen-control buffer experiments pass, reporting180 words,1 range/
requirement,1088 actual executed-access callbacks, unwind1 and recovery1.
Logs: `build-rel\w2-v246-binding-transport-{build,tests}.log` and
`build-rel\w2-v246-guarded-bindings-{build,dxbc,dxil}.log`.
These preliminary results are not clean-source full-suite evidence.

Clean committed implementation `7ee1fcbfccb4` subsequently passes native8
in46.01s, both direct fourteen-control empty DXBC/DXIL transports and both
fifteen-control bound-buffer transports. Each bound execution validates all180
words, real access denial, cancellation, rebinding, recovery and Windows
unwinding; malformed reflection never invokes. All controls retire their single
job member. The committed build has no compiler warnings, main/package DLLs
match, and native provenance identifies the exact implementation revision.
Actual same-shell-preflight `check-feme` passes4585 expanded/1504 unique physical
cases in508.15s,15 skipped/10 unsupported; no actual CTS run is claimed.
Production/compiler/CPU/DDI sources remain identical to checkpoint245, whose
943 public controls and all11 quota phases are not relabeled as new execution.
Profile242/bridge24 and10955 required/10976 public/11010 total registrations
remain unchanged.

Logs: `build-rel\w2-v246-{full-source,committed-build,committed-provenance,committed-focused,committed-empty-dxbc,committed-empty-dxil,committed-binding-dxbc,committed-binding-dxil,supervisor-imports,binary-hashes,vulkan-preflight,check-feme}.log`.
Tested compiler SHA256:
`0a99254f1ac0b698ddcb9e1eb90a56e20c2dc98d6315f50574a8dd9967b5986f`;
shim `493a8ba2b93b61a61614a2f3c7eec84ad5c6028a02a1fa472f2f5a843a1cff52`;
worker `a8156890787d112f46d7818f07ae152c7003585a1b9f93b8bf2fe3d9ac700c8a`;
parent `f479efc37f779bb403ca45319df3852d2dc0a5ce9ddf1e4bde8f681d9857fe62`.
These identify the tested implementation, not subsequent provenance relinks.

No production compiler/DDI code or public contract changes. Complete reflection/
signatures, other bindings and stages, external/synthetic/common/multiple-object
support, production integration, full lifetime/residency admission and public
quota recovery remain open alongside unknown-layout refusal and other W2 gates.

#### Checkpoint245 actual executable-section transport

The test-only worker now uses private compiler helpers and an alternate COFF
memory manager to relocate for parent addresses. Ordinary exported calls retain
their defaults; alternate linking plus native memory callbacks returns
E_INVALIDARG before invoking those callbacks. Explicit remote linking requests
asynchronous unwind tables and the host COFF module triple only on that path.
The public ABI/profile stays bridge24/profile242.

The compiler-free supervisor owns a bounded16MiB arena, at most32 sections and
64KiB packets. It checks logical metadata and sequential write bounds, applies
RX/RO/RW protections, flushes the instruction cache and registers real Windows
unwind tables until artifact destruction. The worker's original ObjectFile
sizes are matched to parent target addresses through LoadedObjectInfo, rather
than guessing section-name identity or interpreting allocation capacity as the
logical unwind-table length. After native stage destruction, worker exit and
zero active job membership, the parent actually calls the transported empty
1x1x1 compute entry. Actual guard polls, E_ABORT reporting and table-driven
unwinding through generated code to its caller are required.

The first unwind attempt exposed two separate distinctions. The module still
had its DXIL triple despite IR unwind attributes; explicitly requesting the host
COFF triple emits the actual .pdata/.xdata sections. RuntimeDyld working-memory
content is not the original logical object size; its previous implementation
also returned116 bytes for a103-byte allocation. Independent LLVM regressions
reproduce28-byte views over15- and8-byte requests and a nonempty null-backed ELF
debug-section view. Outside-only fix `02a48522a450` returns allocated, emitted
bytes and no view for an unloaded section. Both new regressions fail before the
fix; afterwards6 linker unit tests pass/4 host-dependent tests skip, and9
RuntimeDyld relocation/stub tests pass/38 are unsupported on this host.
This fix does not substitute working-memory sizes for logical ObjectFile sizes.

CaptureStackBackTrace omitted the generated frame on this ARM64 host despite
successful unwind lookup. The accepted test instead captures CONTEXT and walks
actual registered metadata with RtlVirtualUnwind; missing generated/caller
frames fail. Earlier failing probes are retained in
`build-rel\w2-v245-unwind-*.log`; the LLVM pre-fix reproducer is
`build-rel\w2-v245-section-span-before-repro3-tests.log`, with fixed unit/lit
results in `build-rel\w2-v245-section-span-{final-unit,fixed-lit}.log`.

The expanded fourteen controls additionally reject oversized logical metadata
at Describe, oversized writes at Copy, invalid entry addresses before execution
and mixed admission before callbacks. Canary integrity, no accidental negative
invocation, exact native/error classification and a fresh successful transported
execution remain mandatory. This is not transport of general binding/reflection/
external/synthetic/common/multiple-object state, production public integration
or admission of parent/shared/startup/image/full-stack/artifact infrastructure.
The original compiler-construction counterexample and other W2 gates remain;
no new clean-refusal exception, accounting exclusion or W2 closure is claimed.

Clean implementation `fdb0904d6bd9` passes native/compiler/ownership/isolation7
in45.45s and exact943 public mip/normalized-sampler/residency/ownership controls
in395.69s (941 required and two existing placed-residency diagnostics). All11
phase-specific quota denials, both metadata-limit success markers, owner/cell
recovery, both trace modes, actual shared-control-block allocation order/failure
and all three calibrated allocation probes pass. Both direct fourteen-control
DXBC/DXIL transports pass: each positive artifact uses3 sections/12288 occupied
section-page bytes within the separately committed16MiB arena,10 requests,
3 actual guard polls,1 recorded E_ABORT and a successful table-driven unwind.
Metadata and packet rejection identify Describe7 and Copy5 respectively; invalid
entry rejection follows successful native compilation without invocation.
Every worker retires with1 total/0 active job members and intact canaries.
The actual tight DXBC/DXIL private-commit limit/peak is1982464/1986560 bytes
respectively, not a total resident-memory charge.

The warmed production DXIL observer still measures585 direct CRT requests/
152444 cumulative requested bytes before its first admission callback, including
first-callback denial. It restores all four imports and observes native OOM/
null shader for denial. This remains a concrete production counterexample;
passing isolated transport does not erase it. No full compiler admission claim
is made.

After the same-shell joined Vulkan summary confirms `FeMe CPU Vulkan Device`,
the actual sccache/assertions/no-PCH `check-feme` target passes4585 expanded/
1504 unique physical cases in523.83s,15 skipped/10 unsupported. The existing
system-Vulkan-CTS feature remains unavailable; this does not establish a CTS
execution result. Main/package compiler hashes match, the package reports
the exact committed source, and private compiler helpers are absent from PE
exports. Profile242/bridge24 inventory remains10955 required/10976 compiler/
11010 total public-package registrations.
Logs: `build-rel\w2-v245-{full-source,committed-build,committed-native-*,
committed-focused,committed-public,committed-ownership,committed-*-allocations,
committed-isolation-dxbc,committed-isolation-dxil,construction,supervisor-imports,
compiler-exports,binary-hashes,vulkan-preflight,check-feme}.log`.
Compiler/main/package SHA256:
`2534bfdc5a5ebb4fd138441a2d4862207a4abd92fdd116dd37d3ff02ea4ad3cc`;
shim `cc60876b8b2d21767b41ab6efe9f14cbe7f21d0a8a1beadb4d8d5bdc014eaac0`;
worker `ed6beb267b40508fe40b6536f40688b4b96f1076b763e2a0ca1b9167d0d2f746`;
supervisor `8dfdf65d5d1371bc4d3051bc3e0933a9c25248ec50157c3b53015c2251a072c0`.
These hashes identify the fully tested implementation, not subsequent
documentation-only provenance relinks.

#### Checkpoint244 actual kernel-limited compiler process

Adds a compiler-free supervisor and a GUI-subsystem worker that compiles the
actual `WarpShaderCompiler.cpp` and the existing compiler library set. The
worker is assigned to its preconfigured256MiB process/job private-commit limit
at creation with an explicit inherited-handle allowlist. Live PID membership
must contain exactly that worker; after join the cumulative count is1 and
active count0. Shared input/canary checks and retained native-stage destruction
are mandatory. This is diagnostic scaffolding, not a changed public compiler.

Eight controls run for both raw DXBC and DXIL: real small/oversized VirtualAlloc
calibration, successful compilation, real compiler OOM under a lowered hard
limit, successful recovery, native E_INVALIDARG, unrelated exit37, owned timeout
and successful recovery again. Allocation handlers execute only on actual
worker failures, set a shared tag and terminate that worker without unsafe
unwinding through LLVM. Arbitrary crashes/exits are not relabeled OOM, and
completion-port notifications are not used as a reliable failure oracle.

Initial console-worker experiments admitted a second actual conhost PID even
with CREATE_NO_WINDOW and ActiveProcessLimit1. The check was not relaxed:
a Windows-subsystem worker with explicit CRT entry leaves exactly one PID.
A DLL-loaded worker could not replace the compiler DLL's private LLVM allocator
handler; compiling the real implementation into the disposable worker establishes
the process-local handler boundary without changing production compiler code.
The expanded test also exposed raw-token fixture parsing and invalid GUI-worker
stderr: LLVM's error-stream shutdown changed an ordinary invalid-input return
into exit1. Bounded raw-token parsing and explicit inherited standard handles
fix those fixture/process issues while preserving native diagnostics and strict
exit classification. Initial failures remain in
`build-rel\w2-v244-registered-{build,tests}.log`.

The hardened focused3 pass5.41s. In the retained direct DXIL observation,
VirtualAlloc is denied with error1455; successful compiler private-commit peak
is4550656 bytes; the actual tight compiler limit/peak is1990656 bytes, with
entered1/returned0/allocation-failure1 and exit0xe0460001. Native invalid input
returns0x80070057 with exit0, unrelated exit37 remains E_FAIL, and timeout remains
0x800705b4. Every job has exactly1 total/0 active members and intact guards.
Logs: `build-rel\w2-v244-hardened-{build,tests,isolation}.log`.
These are private-commit observations, not total/live resident-memory accounting.

The enforced256MiB test ceiling and page-rounded ready-commit-plus64KiB failure
probe are not proposed product admission values. Shared transport, parent/job
infrastructure, mapped images, full stack reservation and retained executable/
reflection/binding artifacts require their own defined charges/lifetimes.
No executable artifact is transported or executed in the supervisor; the stage
is compiled, retained and destroyed inside the worker. Public integration must
reserve worker/transport storage from the existing process-wide cap and avoid
unaccounted LLVM/ORC reconstruction in the parent. Profile242/bridge24 and all
public registrations remain unchanged. W2 remains incomplete.

Clean implementation `6258ad353a13df8430fd2f2f636e3b7580bf4d64` passes the
seven native/compiler/ownership/isolation files in45.77s. Both direct8-control
experiments pass, each observing a real tight compiler limit/peak of1982464
bytes and the tagged allocation failure. Maximum normal DXBC/DXIL compilation
peaks in these controls are4677632/4546560 bytes of private commit, not total
resident memory. The supervisor's inspected PE imports are only Windows/CRT
dependencies; its CMake
link list contains no compiler libraries. A rebuilt/refreshed package reports
the exact committed compiler source and matches the main compiler DLL hash.

The actual assertion-enabled, sccache/no-PCH `check-feme` target passes4585
expanded/1504 unique physical cases in515.84s,15 skipped/10 unsupported, after
the same-shell joined Vulkan summary confirms `FeMe CPU Vulkan Device`.
Logs: `build-rel\w2-v244-{full-source,committed-build,committed-provenance,
committed-focused,committed-isolation-dxbc,committed-isolation-dxil,
supervisor-imports,binary-hashes,vulkan-preflight,check-feme}.log`.
Compiler/main/package SHA256:
`b686f210bd123fd0f8521e8a5dbfc078f0d644113e417710afb4d858da7b1e12`;
shim `4abd3057dac5523743cd7c72e81b6765925183b66dc663cc1d44b340f0d318dd`;
worker `067653f74d865409ccbd3842c9aab6e809260dfbe78a29de743e6b69b2e56037`;
supervisor `cba1220b47cb0b8e9273095b98f0218e9f63e4aa91bbadaf37f57fb10e1ce9c6`.
The checkpoint changes no production compiler implementation or Vulkan
advertisement. This is not a new complete public10976-gate sweep; checkpoint243
retains its separately pinned public quota/ownership/regression evidence.

#### Checkpoint243 fallible shared-JIT ownership

Implementation `ac682e3848c9` removes allocation-then-charge from shared stage
ownership. A dedicated EH-enabled static helper instantiates the standard shared
pointer with exact pre-admission of its rebound control-block bytes plus aligned
callback/lease header. Malloc null and callback quota failures are translated
before returning to exception-disabled compiler code. Failure destroys the
incoming stage, leaves the destination unchanged and retires any token; release
follows free, including the weak-reference tail. Invalid callback success maps
to E_UNEXPECTED; negative native errors are preserved.

`warp-stage-ownership.test` is a persistent `check-feme` dependency. The test
calibrates its own malloc import with one real call, then observes success,
quota denial and a single injected null allocation after successful admission.
The cases respectively observe1/0/1 allocation attempts, all with0 before the
reserve callback, exact requested-byte charges and balanced rollback. The
original import is restored. Additional controls cover weak-tail retirement,
overflow, invalid callbacks, error-with-token rollback and unbudgeted callers.
No production import is redirected and no host pressure is generated.

The initial observer fixture incorrectly expected no release after returning a
token with a denial; the allocator correctly retired it. The fixture now
returns a null token for its ordinary denial and retains a separate explicit
error-with-token rollback control. The original failed fixture log remains
`build-rel\w2-v243-ownership.log`; it is not a production failure/baseline.
Successful direct counters are in
`build-rel\w2-v243-committed-ownership.log`.

Clean `ac682e3848c9` passes943 exact public mip/normalized-sampler/residency/
ownership controls in377.49s,941 required plus two existing placed-residency
diagnostics. Native/compiler/ownership6 pass40.43s. All11 quota phases, both
metadata-limit success markers, owner/cell recovery, both trace modes and the
three calibrated allocation probes pass. Actual same-shell FeMe Vulkan
preflight and `check-feme` pass4584 expanded/1503 unique physical cases in493.55s,
15 skipped/10 unsupported. This is scoped public coverage, not a complete10976
compiler-gate sweep. Profile242/bridge24 inventory remains10955 required/
10976 compiler/11010 total registrations.
Logs: `build-rel\w2-v243-{committed-public,committed-focused,committed-native-*,
committed-ownership,committed-*-allocations,check-feme,vulkan-preflight,
full-source}.log`.
Main/package compiler SHA256:
`61108e8866c474a7592452e52f1c710fc2983f21d1bb4d6a61c25caa18dc303c`;
shim `9aa4e6f595da5fbd1f2806431a56546b00d115933c0117a16b7301c0d1a7ccbb`.

Test-only `afff915dbc66` replaces hard-coded PE64 import types with native
Windows aliases; its allocation regression passes again in0.40s
(`build-rel\w2-v243-test-portability.log`). This does not claim a new32-bit run.
Generated build rules verify /EHsc,/GR only for the helper/test and retain
/EHs-c-,/GR-,_HAS_EXCEPTIONS=0 for WarpShaderCompiler.cpp; both retain sccache and
assertions. No broad compiler exception or allocation policy change is inferred.

The compiler-wide observer still calibrates4 actual calls/192 requested bytes,
restores all four imports and observes585 requests/152444 cumulative bytes
before the first reservation in both successful and first-denied simple DXIL.
The latter returns native E_OUTOFMEMORY/null shader with0 outstanding leases
(`build-rel\w2-v243-construction.log`). These are direct-import request counts,
not total/live/peak memory or public pressure evidence. This repair accounts
for one actual control-block allocation, not CRT/exception-runtime overhead,
parser/import/LLVM construction or general retained ORC/JIT bookkeeping.
Unknown-layout clean refusal and remaining admitted-operation gates are also
unchanged. W2 remains incomplete; no new exception or architecture is approved.

#### Profile v242 explicit sampler mip LOD

Adds256 required RGBA32 FLOAT2D/2D-array controls covering all eight basic
min/mag/mip filters via four paired patterns, two clamp ranges, typed/typeless,
dynamic/static and owned/reference normal/held routes. Twelve lanes use source
LODs-1,-0.25,0,0.5,0.75,2 and sampler bias+0.25 with both physical mips visible.
Full0..1 and fractional0.25..0.75 clamps precede min/mag choice and mip blending;
independent literal center values18.5/24 and106.5/112 distinguish spatial
linear/point sampling, with resource/layer/component offsets. D3D11.3
sections7.18.11/22.4.18 explicitly honor sampler bias for `sample_l`; stock
execution confirms it. No nearest-mip half ties or tolerance changes.

Dimensions/mip counts, live replacements, nulls, full physical mip/layer bytes,
transfer padding, upload/output guards, replay and held teardown are checked.
Initial256 numeric/storage/lifetime checks pass on both routes, but128 owned
controls fail the old provenance copy audit because the new physical readbacks
are not counted. Correct expected copies are20/52 normal and10/26 held for
scalar/array respectively. After this fixture correction all256 pass141.27s.
No production behavior is changed. Native/compiler and sampler-shader5
pass44.01s; eight CLI negatives preserve pre-device E_INVALIDARG/exit2 for
unsupported fixture formats/dimensions.
Logs: `build-rel\w2-v242-{mip-initial,mip-fixed,focused-initial,invalid-*}.log`.

Clean `c19fcf176c90` passes all4531 exact selected public sampler/residency/
ownership controls in1398.39s (4529 required and two existing placed-residency
diagnostics), including all256 new mip controls,672 normalized-format controls,
1664 cube-sampler controls and every384 uncompressed/448 BC seam gate.
Compiler/DDI and sampler-shader5 pass44.96s. All11 quota phases, both at-limit
markers, owner/cell denial/recovery, both trace modes and calibrated sizing8/
submission6/residency74 allocation-free observations pass.
Main/package compiler SHA256:
`0b1aef56e497103a5c1917a2c6cbae647fa84872c68509a1af9497086f3462e6`;
shim `afcf0dcde6e14390d5fe982c57c732ee6799749061eec0519487245cde00d5a4`.
Actual same-shell FeMe Vulkan preflight and `check-feme` pass4583 expanded/
1502 unique physical cases in492.52s,15 skipped/10 unsupported. Exact names,
inventory, source revision, DLL identity and protected history are audited.
Logs: `build-rel\w2-v242-{committed-public,committed-focused,
committed-native-*,committed-*-allocations,check-feme,vulkan-preflight,
full-source}.log`; session runner `validate_w2_v242.ps1`.
This is not a new complete10976-case public compiler sweep.

The compiler-only construction diagnostic on that exact DLL redirects only
its process-local `malloc`, `calloc`, `realloc` and `_aligned_malloc` import
slots, forwards every request unchanged, checks four real calibration calls/
192 requested bytes and restores all four original pointers. After warmup:

| DXIL fixture | Before first reservation, successful compile | Before first reservation, denied compile |
|---|---|---|
| owned-compute |585 calls/152444 requested bytes |585/152444 |
| owned-buffer-compute |940/203380 |940/203380 |
| owned-2d-array-mip-sampler-view-compute |1098/225303 |1100/226391 |

The denial policy rejects the first native ABI reservation with genuine
E_OUTOFMEMORY/null shader, zero release callbacks and zero outstanding leases.
Successful compiles release every lease after destruction. Observations count
cumulative requested bytes through four direct CRT imports only: not all
allocations, live/peak memory, shader-size bounds, host pressure or public OOM
behavior. They establish that existing context/import/LLVM construction occurs
before admission; ordinary ORC bookkeeping also bypasses the mapped-memory
allocator. No production on-disk patches or persistent hooks are used.
The source audit identifies `FeMeWarpCompileRawDXBC`, `FeMeWarpCompileDXILProgram`,
`compileStage` and `CompiledStage::create` as the allocation-domain boundary.
Do not hide this with guessed reserves or a policy exclusion. W2 needs a
genuinely fallible lifetime-tracked allocation domain, including retained JIT
metadata, or an explicitly designed equivalent isolation/transport boundary.
This counterexample is not proof of architectural impossibility.
Logs: `build-rel\w2-v242-construction-{observation,owned-buffer-compute,
owned-2d-array-mip-sampler-view-compute}.log`, plus the compiler import/build
logs. Session diagnostic source `warp_compiler_construction.cpp` SHA256:
`aa54be57d1bdadd8de2a97824c47fc87ae27d5e653b14d6dc1ed1fa4ccbbf660`.

Profile242/bridge24 has10955 required/10976 compiler/11010 total registrations.
Other dimension/format/filter/address/comparison/plane and remaining admitted
binding/resource/synchronization matrices, construction/accounting and
unknown-layout clean refusal remain open. No runtime/capability/ABI changes;
this is not W2 completion.

#### Profile v241 sampled-only normalized sampler fixtures

Adds672 required controls for the already-admitted R8G8_UNORM, R16_UNORM and
R16G16_UNORM formats, with purpose-specific metadata excluded from typed
UAV/buffer fixtures. Each format has224 controls:112 normal over seven shapes,
80 mirrored over five noncube shapes and32 cube/cube-array seams, with
typed/typeless, dynamic/static and owned/reference normal/held routes.
The common texture fixture reuses existing component metadata and independently
decodes stored integers against255/65535. Exact original payloads, missing
channels, dimensions, nulls, live replacements, upload/output guards and replay
remain required. Owned numerics stay strict; the reference-only three-face
linear corner codepoint bound scales to component width.

All672 exact new required controls pass initially in229.01s; compiler/DDI4 pass
in10.14s. Twelve CLI negatives reject sampled-only names in UAV and unrelated
Load fixtures before device creation, with E_INVALIDARG and exit2. They are
fixture admission checks, not general public clean-refusal evidence.
Logs: `build-rel\w2-v241-{samplers-initial,focused-initial,invalid-*}.log`.

Clean `3b20a1535947` passes all5439 exact affected public image/sampler/atomic
and residency/ownership controls in1620.25s (5437 required and two existing
placed-residency diagnostics). All672 new required cases,1664 cube-sampler
controls,384 uncompressed seams and448 BC seams pass. Compiler/DDI4, all11
quota phases, both at-limit markers, owner/cell denial/recovery, both trace
modes and sizing8/submission6/residency74 calibrated allocation-free controls
pass. Main/package compiler SHA256:
`dc98124359f0a535b8dca327df420408fe4f0a970a05e6228b67185ed8422734`;
shim `8dfb09f62ec3bbb8fe6289f9590043426f9cfb0ed66f5671986cc487ccefdc87`.
The initial main run stops without a final result after the linker reports
termination by signal in `uniform-gate-check-diamond-merge.ll`. Preserve that
interrupted log, not a pass. The exact case passes separately; a fresh
same-shell FeMe Vulkan preflight and `check-feme` pass4583 expanded/1502 unique
physical cases in554.93s,15 skipped/10 unsupported. Exact names, inventory,
source revision, DLL identity and protected history are audited.
Logs: `build-rel\w2-v241-{committed-public,committed-focused,
committed-native-*,committed-*-allocations,check-feme,interrupted-case,
check-feme-retry,vulkan-preflight-retry,full-source}.log`;
session runners `validate_w2_v241.ps1` and the bounded main-suite retry.
This is scoped coverage, not a new complete10720-case public sweep.

All twelve existing typed uncompressed filtering formats and fourteen typed
BC formats now have standalone sampler fixtures. No production capability,
runtime, ABI or sampled-only UAV restriction changes. Profile241/bridge24 has
10699 required/10720 compiler/10754 total registrations. Remaining sampler/
binding/resource/synchronization matrices, construction/accounting and
unknown-layout clean refusal remain open; this is not W2 completion.

#### Profile v240 uncompressed cube seams

Adds256 required controls for the eight other existing uncompressed sampler
fixture formats. All nine now have288 required cube/cube-array, typed/typeless,
dynamic/static, owned/reference normal/held seam controls, retaining literal
edge/corner coordinates, independent scalar decoding, point controls, nulls,
dimensions, live replacements, source/output guards and replay. The shared
narrow-sampler filterability validation replaces a duplicate seam whitelist.
Six owned/reference CLI negatives still reject UINT sampling and2D/3D seam
dimensions with pre-device E_INVALIDARG and exit2; these are fixture checks,
not evidence of general public clean refusal.

Initial288 controls pass256 and fail32 stock-only R8/RGBA8 UNORM three-face
corner controls; maximum absolute error0.000010252. Owned results already pass.
D3D11.3 section7.18.16.2 requires fixed-point format precision, not FP32
arithmetic. Only stock-reference stored UNORM8 channels at linear three-face
corners now permit one normalized8-bit codepoint. Owned1e-6/two-ULP corner
checks and all point/edge, missing-channel, null, floating/SRGB and BC checks
remain unchanged. No production/runtime/capability/ABI change.
All288 controls pass in58.14s afterward, with exact names audited.
Logs: `build-rel\w2-v240-{seams-initial,seams-fixed,invalid-*}.log`.

Clean `28fedfc7f7a3` passes all1487 exact combined public cube/residency/
ownership controls in291.69s (1485 required and two existing placed-residency
diagnostics), including all1472 cube-sampler controls,288 uncompressed seams
and448 BC seams. Compiler/DDI4 pass in8.18s. All11 actual quota phases, both
at-limit positive markers, owner/cell denial/recovery, both trace modes and
calibrated sizing8/submission6/residency74 allocation-free observations pass.
Native allocating calibrators and original-entry restoration remain required.
Main/package compiler SHA256:
`cc06b5dfa3363807b50a80d34d5cbcd7f4c3bd0bc079969b34d91ad0c2355e74`;
shim `e4027cd66d3b95b99cc0cd56252aaf52fdcb6b5ae9440761196e209d4e20695d`.
Actual same-shell FeMe Vulkan preflight and `check-feme` pass4583 expanded/
1502 unique physical cases in672.13s,15 skipped/10 unsupported. Exact names,
source revision, DLL identity and protected history are audited. This is not
a new complete10048-case public sweep.
Logs: `build-rel\w2-v240-{committed-public,committed-focused,
committed-native-*,committed-*-allocations,check-feme,vulkan-preflight,
full-source}.log`; session runner `validate_w2_v240.ps1`.

Profile240/bridge24 has10027 required/10048 compiler/10082 total registrations.
The three sampled-only RG8/R16/RG16 UNORM standalone fixture families,
remaining admitted matrices, construction/accounting and unknown-layout clean
refusal remain open; this is not W2 completion.

#### Profile v239 compressed cube seams and HDR cancellation

Adds448 required controls for all14 BC formats on cube/cube-array typed/
typeless resources with dynamic/static samplers and owned/reference normal/held
routes. The existing80-lane workload covers all12 edges/eight corners, point
controls, independent literal face/tap coordinates and scalar decoded values,
linear-space face mixing, nulls, live replacements, dimensions, complete
physical/source/output guards, fresh replay and held lifetimes. BC1-BC5 retain
their varying blocks; BC6 mode11 and BC7 mode6 use zero-index uniform endpoint
blocks with independent literal half/UNORM values and eight-entry palettes
distinguishing cube-array elements. Existing spatial multi-mode decoder tests
are retained.

The initial480 seam controls pass472 and expose eight owned signed-BC6H
cube-array failures. Word441..443 loses a small residual:
actual-0.001953125 versus scalar-0.00231806445; all stock routes pass.
The new uncompressed runtime regression independently reproduces HDR corner
cancellation at all eight corners before any runtime change. Weighted corner
filtering now distributes the ambiguous tap's weight to the three actual taps
and accumulates in FP64 before final FP32 conversion. Noncorner, nearest,
comparison and MIN/MAX behavior is unchanged; no tolerance, public Float64
capability, ABI or retained-storage change. All26 cube runtime tests pass
afterward in9.47s.
Fail-before logs: `build-rel\w2-v239-{seams-initial,corner-before}.log`;
pass-after unit log: `build-rel\w2-v239-cube-unit-fixed.log`.
All1216 exact required public cube-sampler controls pass after the fix in239.04s,
including all448 new BC seam gates, the repaired eight signed-HDR failures and
all32 prior float seam gates. Compiler/DDI4 pass in7.64s. Exact registered/
required/PASS names and matching main/package compiler DLLs are audited.
Logs: `build-rel\w2-v239-{cube-public-fixed,focused-initial}.log`.
Clean `a4a5fa499ee6` passes exact1231 combined public cube/residency/ownership
controls in236.56s (1229 required and two existing placed-residency diagnostics),
including all1216 cube-sampler controls and every448 new required BC seam gate.
Compiler/DDI4 pass in6.78s. All11 actual quota phases, both at-limit positive
markers, owner/cell denial/recovery, both trace modes and calibrated sizing8/
submission6/residency74 allocation-free observations pass; positive native
allocating calibrators and original-entry restoration remain mandatory.
Main/package compiler SHA256:
`f5b7b65b66ae0c7954793b2444ac1c7b7f9104c78ea37f5cdd4fb66a5d031222`;
shim `8a11db0f93a442596c891148d82818ace3a373a8112017c56315722da6aa16a2`.
Actual same-shell FeMe Vulkan preflight and `check-feme` pass4583 expanded/
1502 unique physical cases in665.77s,15 skipped/10 unsupported. Exact registered/
required/PASS names, source revision, DLL identity and protected history are
audited. This is not a new complete9792 public sweep.
Logs: `build-rel\w2-v239-{committed-public,committed-focused,
committed-native-*,committed-*-allocations,check-feme,vulkan-preflight,
full-source}.log`; session runner `validate_w2_v239.ps1`.
Profile239/bridge24 has9771 required/9792 compiler/9826 total registrations.
Remaining W2 admission/refusal and operation-matrix gates are not inferred.

#### Profile v238 bounded residency handle scratch

MakeResident/Evict share caller-stack storage for32 actual heap occurrences,
retaining exact-size charged fallible storage for arbitrary larger native lists.
No deduplication, UMD batching, flags or paging protocol changes are made;32 is
the measured inbox-runtime batch, not a protocol limit. Heap storage retires
before its reservation. Native tests cover1/32 inline calls with the allowance
fully reserved, genuine33/1024-handle denial before callbacks/output publication,
exact charges during callbacks, callback-failure rollback and recovery.
The existing public4MiB gate now also requires1024 duplicate synchronous/queued
requests at the metadata limit, balanced evictions, exact completion fence1,
full payload/GPUVA preservation and healthy device state.

Initial compiler/DDI4 pass in7.50s; the public memory-admission fixture passes
all11 existing phase-specific denials and the new at-limit residency marker.
The unchanged session observer measures zero actual native CRT allocations
across74 residency callbacks, compared with72 in profile237. Its native
allocating calibrator still records3 allocations/1248 bytes; entry restoration
and healthy removal reason pass. Profile238/bridge24 retains9323 required/
9344 compiler/9378 registrations. Logs:
`build-rel\w2-v238-{focused,memory-admission,residency-allocations}.log`.

Clean committed-source validation at `4d1babaf39f0` passes compiler/DDI4
in8.12s and all15 selected public residency/ownership/removal/fence controls
in5.86s:13 required gates and the two existing placed-residency diagnostics.
All11 actual quota phases, both at-metadata-limit positive markers, immutable
owner/cell denial/recovery, both atomic trace modes and native provenance pass.
Calibrated sizing8/submission6/residency74 observations are allocation-free;
the actual allocating calibrators remain positive and every patched entry is
restored. Main/package compiler SHA256:
`1b822c4561939519603c4e2f16fc3f6b92a28c2c1fa2811d7c068999dc70a8c6`;
shim `4709cf3fea4b1f0c7fed57a6e2181813202202af956e69dfdc54dbb0fd74865b`.
Actual same-shell-preflight `check-feme` passes4582 expanded/1502 unique
physical cases in664.83s,15 skipped/10 unsupported. Exact generated/required/
PASS names and protected source/history are audited. This is scoped public
coverage, not a new complete9344 public sweep: the complete9332 baseline
stays pinned to236 and all changed planar paths to237's1372 controls.
Logs: `build-rel\w2-v238-{committed-focused,committed-public-regression,
committed-native-*,committed-*-allocations,check-feme,vulkan-preflight,
full-source}.log`; session runner `validate_w2_v238.ps1`.

The failed profile237 late-charge experiment remains failed evidence.
Native larger-list denial/recovery does not establish clean public late-OOM
behavior on another runtime batch shape. This change removes the measured
uncharged scratch path; it does not close general LLVM/ORC/construction
accounting, unknown foreign-layout clean refusal or the remaining W2 matrices.

#### Profile v237 measured planar interoperability

The profile236 measurements establish compact NV12/P010/P016 DWORD rows,
array-major adjacent luma/chroma planes and16-byte full-layer strides. Stock
private height includes both planes. Production normalizes only an independently
validated logical description with exact base pitch and64KiB-rounded compact
extent; owned outgoing logical private height is unchanged. All63 locally
supported storage formats now have explicit bounded canonical contracts.
This is not admission of unknown foreign layouts.

FeMe keeps charged version1 trailers. New interleaved tables must match exact
validated canonical geometry; older256-byte-row/512-byte-slice plane-major
metadata retains explicit bounds/nonoverlap checks. Malformed larger imports
never fall back. Native canonical/new-version1/legacy scalar/array imports
cover three formats at8x6,6x4,10x8 and14x6 with all thirteen malformed-header
checks, mapping rollback and rejection of actual UAV initial states/transitions
despite permissive stock allocation bindings. Actual plane payload spans,
rather than their shared array stride, preserve independent plane state and
split-transition validation.

Twelve required process gates add both cross-UMD directions for all three
scalar/two-layer shapes with full payload/padding/guards, unchanged upload,
exporter/list/allocator/handle retirement and fresh replay. Six independent
stock source-copy controls remain; stock-to-stock planar imported readback
still removes and is not passing parity or a new refusal exception.
Profile237/bridge24 has9323 required/9344 compiler/9378 registrations and1248
sharing/830 process controls. Initial compiler/DDI4 pass in8.27s and all1372
selected public controls pass in124.55s, including every new gate and existing
plane/state/sharing controls
(`build-rel\w2-v237-{native,public}-initial.log`).
Clean `7e8beaa1c5be` validation is recorded by the exact source revision in
`build-rel\w2-v237-full-source.log`: all1372 selected required public controls
pass in168.66s, including every12 new gate and1248 sharing/830 process controls.
Compiler/DDI4 pass in16.92s. Main/package compiler SHA256:
`862946a24b35be415acfd3768cae177bbeb2e1df5827c5bd498d90ab1cf7608c`;
shim `76276759b940fa028075c94134e63dda4334020d456686c91a397206bca7a54f`.
Source/device/resource provenance, commands, fences, all11 actual quota phases,
owner/cell denial/recovery, both atomic trace modes and calibrated sizing8/
submission6 allocation-free probes pass. Actual same-shell-preflight
`check-feme` passes4582 expanded/1502 unique physical cases in667.65s,15 skipped/
10 unsupported. Exact generated/required/PASS names, source/DLL identity,
phase markers, restored entries and protected notes are audited. This is not
a full9344 public sweep; the complete9332 baseline stays pinned to236, with
all changed planar paths covered by this scoped run.
Logs: `build-rel\w2-v237-{public-regression,committed-focused,
committed-native-*,committed-*-allocations,check-feme,vulkan-preflight,
full-source}.log`.

Further session-only public residency measurements confirm duplicate object
lists are not deduplicated: counts1/2/17 reach native callbacks unchanged.
The current inbox runtime batches1024-object synchronous/asynchronous requests
and eviction into32-object callbacks. All flags, queued fence completion,
duplicates and health are preserved by the observational diagnostic. Actual
native CRT calibration sees3 allocations/1248 bytes; the74 residency callbacks
include72 real temporary handle-array allocations and two CPU-only callbacks.

A separate bounded4MiB public query-holder calibration reaches25 free bytes
using real retained query storage. A candidate charging the actual128-byte
temporary handle list before forwarding fails honestly, but public Evict
returns S_OK and removes the device with0x887a0020. This failed candidate is
not production or clean admission evidence; merely adding late charges is
unsafe. Original entry bytes and DLL files are restored. An inline caller-stack
fast path with charged arbitrary-size fallback is a prospective follow-up,
not an assumed universal32-object DDI limit. Session source SHA256:
`e7e6fe13c0f65e854ee19490f9395522ad10ecf1d9c205412f285c87abb256e1`.
Logs: `w2-v237-residency-{lists,list-enqueue,allocation-baseline,
scratch-protocol}.log`.
Unknown-layout clean refusal, compiler/
construction accounting and remaining W2 operations are not inferred.

#### Profile v236 measured BC shared layouts

The profile235 diagnostic independently passes168 guarded controls across all21
BC storage formats,2D mip chains/arrays and four stock/owned process routes.
Production applies the measured16-byte implicit BC slice/mip alignment while
retaining block rows and required pitches. All60 nonplanar canonical formats
are explicitly listed; unrelated codecs do not broaden foreign admission.
Native controls cover canonical and older512-byte-slice metadata, array and
nonarray BC imports, block-aware minimum rows, malformed metadata rollback
and unsupported UAV initial states/transitions. The wrong-format oracle now
uses unverified NV12 rather than BC1.

Public BC fixtures use12x8 top dimensions, four mips, three array layers and
simultaneous access, preserving all payload/padding/guards, uploads, exporter
retirement and fresh replay checks. Longest-prefix parsing distinguishes BC1
from BC1 SRGB/TYPELESS; storage metadata contains names/enums only and does not
expand typed shader operations. BC1D/3D arguments are not admitted.
The252 new required controls add84 same-process and168 process routes.
Profile236/bridge24 has9311 required/9332 compiler/9366 registrations and1236
sharing/818 process controls. Initial compiler/DDI4 pass in8.02s and all1245
selected required public controls pass in126.72s, including every252 new gate
and1236 sharing/818 process controls
(`build-rel\w2-v236-{native,public}-initial.log`).
Clean `11825ffcfc90b9e9495d0357b4771a8c1f130587` passes all9332 public compiler
controls in1821.81s, including every9311 required and all252 new BC gates,
1236 sharing/818 process controls. Native compiler/DDI4 pass in5.69s and
portable subresource layouts21 pass. Main/package compiler SHA256:
`46f3781c70f700763a8c417c27877bbf6855956a02e697c21fe1f34f7331e9af`;
shim `61eeeeb850c59a9615a808b9954d6386e38701d11425b6e7e5a9dafdd52ceafc`.
Provenance, commands, fences, all11 actual quota phases, immutable owner/cell
denial/recovery, both atomic trace modes and calibrated sizing8/submission6
allocation-free probes pass. Actual same-shell-preflight `check-feme` passes
4582 expanded/1502 unique physical cases in662.50s,15 skipped/10 unsupported.
Exact generated/required/PASS names, phase markers, restored entries, clean
source and protected notes are audited. Logs:
`build-rel\w2-v236-{public-regression,committed-focused,tested-unit,
committed-native-*,committed-*-allocations,check-feme,vulkan-preflight,
full-source}.log`.

While the clean suite runs,15 bounded session-only original stock planar
backing captures establish DWORD-aligned rows and array-major adjacent luma/
chroma planes with16-byte full-layer strides. All synthetic row bytes match
independently for NV12/P010/P016 at8x6 scalar/two-layer,6x4 scalar,10x8 scalar
and14x6 three-layer shapes. Stock private height includes both planes (3/2 of
logical height); owned outgoing logical height is intentionally unchanged.
A native candidate geometry/description diagnostic then passes18 guarded
controls: all three formats, scalar/array and owned-to-owned/both cross-UMD
directions. Stock-to-stock NV12 imported readback still removes independently.
Original entry bytes and DLL files are restored. These are measurements,
not production acceptance: the candidate bypasses versioned metadata and
normalizes only the small measured stock allocations. Production needs exact
canonical bounds, preserved legacy metadata, UAV restrictions and independent
plane-state validation. Capture source SHA256:
`41d7dcbdc9ac566994af18048d4355e2a2785ec3991dc287ef9a07ee5a01a559`;
candidate `ea520b0fbcf294f5435c402182eb02bb05ec0f65d503aa09154bdd1c1803660d`.
Logs: `w2-v236-planar-{capture,compact}-*.log`.
Foreign planes, unknown-layout clean refusal, compiler/construction accounting
and remaining W2 operation matrices are not inferred.

#### Profile v235 remaining uncompressed shared color formats

The independent profile234 measurements verify128 controls for eight remaining
TYPELESS aliases and64 for four sampled-only formats, all four larger shapes
and four stock/owned process routes. Original entry bytes and the DLL file are
restored. All eight unmodified alias imports remove. For RG8/R16/RG16 UNORM
and RGBA8 SRGB, a canonical selector adjustment alone still removes before that
selector is reached. Stock allocation bindings0x108 include unused UAV
permission. Restricting that permission to0x8 resolves all64 guarded controls.

Production explicitly admits the measured twelve additional formats, for all39
locally supported uncompressed color formats. Foreign description construction
reuses `isSampledOnlyFormat` with the existing BC allocation-permission
restriction: unused allocation UAV permission does not become an unsupported
logical resource flag. The allocation/data, exact pitch/extent and original
mapping, compact geometry, version1 trailer and older packed-row imports
remain unchanged. No mapped typed UAV codecs or capabilities are added.

Native canonical and legacy-packed tests cover all39 formats in1D/2D/3D.
The four sampled-only cases use permissive allocation bindings, reject initial
UAV states and later UAV transitions, and retain every malformed-header/
mapping/pitch rollback check. The unverified-format negative uses BC1 instead
of the newly admitted RGBA8_TYPELESS. Public shared format lookup includes a
separate storage-only table; the ordinary typed shader matrices are unchanged.

The288 additional required public controls add96 same-process and192 process
routes, retaining all subresources/padding/guards, unchanged upload, exporter/
list/allocator/handle retirement and fresh replay. Profile235/bridge24 has
9059 required/9080 compiler/9114 registrations,984 sharing/650 process gates.
Initial compiler/DDI4 pass in15.75s and all993 selected required public controls
pass in134.86s, including every288 new gate and984 sharing/650 process controls
(`build-rel\w2-v235-{native,public}-initial.log`). The regenerated manifest
and exact selected/required names are audited. Clean implementation validation
remains to be recorded; this is not a full9080-control sweep.

Clean `73808973af88742244c0211ea41d63a5410b0e05` then passes all993 selected
required public controls in143.15s, including every288 new gate and984 sharing/
650 process controls. Native compiler/DDI4 pass in6.41s. Main/package compiler
SHA256: `6f673458677d69a99268af6bb48ea42110d3343274347525fca2d38433849734`;
shim `2069369d34cd48186e5f4d37f1fc640627fdbd82ba5c30452a37c0ecd30b0339`.
Provenance, commands, fences, all eleven actual quota phases, immutable owner/
queue-cell denial/recovery, both trace modes and calibrated allocation-free
sizing8/submission6 controls pass. Actual same-shell-preflight `check-feme`
passes4582 expanded/1502 physical cases in706.92s,15 skipped/10 unsupported.
Exact selected/required/generated names, phase markers, restored entries and
protected notes are audited. Logs: `build-rel\w2-v235-{public-regression,
committed-focused,committed-native-*,committed-*-allocations,check-feme,
vulkan-preflight,full-source}.log`. This remains a scoped public run; the full
8792 public baseline stays pinned to profile234.

Further session-only BC measurements pass168 guarded controls: all21 admitted
BC storage formats, four mips or a three-layer array, four stock/owned process
routes. The original fixture has block-valid12x8 top dimensions and simultaneous
access; every payload/padding/guard, upload, exporter-retirement and replay
check is unchanged. The native candidate changes only implicit BC slice/mip
alignment to16; required pitches and existing block rows are preserved.
Original geometry/selector entries and the DLL file are restored.
Every21 unmodified inbound array import still removes; unmodified BC1 outbound
array readback corrupts subresource1 at offset1024 (expected0x4a, actual0x00).
These measurements justify a follow-up, not implemented BC acceptance.
Session `warp_foreign_bc_layout.cpp` SHA256:
`d27a3a702017555e0fc3c1e7468c4b5970df97d3aef86f48a07e32fbd2fc8b7d`.
Logs: `w2-v235-bc-layout-*.log`, `w2-v235-bc-unmodified-*.log`.
Foreign BC/planes, unknown-layout clean
refusal, general compiler/construction accounting and remaining W2 operations
are not inferred.

#### Profile v234 mapped typed sharing layouts

The416 independent guarded measurements recorded under profile233 establish
DWORD-aligned rows,16-byte nonvolume slices/mip starts and packed volume slices
for all26 mapped typed formats. The earlier row1 candidate fails R8 outgoing
copy at row1/readback byte768; it remains a failed log, not a contract.
All23 then-unadmitted typed array imports reproduce public removal without
the diagnostic. Original process-local entry bytes and the DLL file are restored
after every successful measurement.

Production applies the measured geometry to implicit uncompressed color
storage and compatible aliases. Required pitches, BC/planes and private-data ABI
are unchanged. Canonical foreign admission has a dedicated explicit27-format
selector: the mapped26 plus previously verified R32_TYPELESS. It retains exact
base pitch, rounded extent, validated permissions and original-mapping checks;
unrelated format-support changes cannot silently widen this boundary.

Version1 headers remain authoritative for explicit row/slice geometry.
Their minimum row validation uses actual physical bytes, not the new implicit
DWORD alignment, preserving older byte-packed rows and512-byte slices.
Native controls cover canonical and legacy-packed imports for all27 formats
in1D/2D/3D, exact row/mip/array addressing, payload preservation, oversized
dimensions, malformed metadata, invalid pitches/unverified formats and truncated
mapping rollback. RGBA8_TYPELESS replaces the now-valid RGBA8_UNORM negative.
Legacy R32 slices, single-subresource imported pitches and the separately
charged64KiB explicit trailer remain unchanged.

The552 new required public gates add184 same-process and368 separate-process
routes for the remaining23 typed formats. They reuse the larger width11/four-
mip/three-layer/depth5 shapes with simultaneous access, complete payload/
padding/guards, unchanged upload, exporter/list/allocator/handle retirement and
fresh imported-resource replay. Profile234/bridge24 has8771 required,8792
compiler and8826 total registrations, including696 sharing/458 process gates.

All705 initial public sharing and directly dependent ownership/quota, command,
fence, trace and removal gates pass in124.97s
(`build-rel\w2-v234-public-initial.log`). Final initial compiler/DDI4 pass
in7.05s (`w2-v234-native-final-initial.log`), including the explicit selector
and unchanged BC/plane minimum-pitch path.

Clean implementation `b562262f9f8555cd0774d274b5a54dabd1e78e49` then passes
all8792 public compiler controls in2240.39s, including every8771 required,
all552 new typed controls and696 sharing/458 separate-process gates.
Exact unique names match the generated profile234 registry; portable geometry21,
compiler/DDI4 (10.33s), provenance, commands, fences, all eleven actual public
quota phases, ownership denial/recovery and both duplicate trace modes pass.
Calibrated actual native sizing8 and submission6 probes allocate no heap storage
and restore original code. Main/package compiler DLL SHA256 is
`80c20f443fb4a8cee7021f301a2d0f782cd4b6cb2567d840ef8d58c0a706f73b`;
shim `60bfd42299bdc54c738a7d215a31c60cc0c68ca4a3b069f1568cd31ead5412a6`.

The actual same-shell-preflight `check-feme` command succeeds in905.96s:
4582 expanded cases,1502 unique physical PASS,15 skipped and10 unsupported.
The first post-run audit incorrectly expects4582 physical PASS lines and fails;
the corrected audit checks the expanded summary separately from the1502
physical names. Preserve that audit error, not a fictional test failure or
second full run. Logs: `build-rel\w2-v234-{public-regression,check-feme,
tested-unit,tested-focused,committed-native-*,committed-*-allocations,
vulkan-preflight,full-source}.log`.

Further independent measurements on that implementation pass128 controls for
eight remaining uncompressed TYPELESS aliases; all eight unmodified array
imports still remove. Four sampled-only formats (RG8/R16/RG16 UNORM and RGBA8
SRGB) instead reject before canonical selection: stock allocation bindings
are0x108, including a UAV permission unused by the exported resource.
Restricting that permission to0x8 in the process-local input and selecting the
candidate format passes all64 guarded shape/route controls. Leaving the original
permission still removes all four imports even with the canonical adjustment.
The exact underlying sampled-only check already exists in native validation.
These are measurements for a follow-up, not implemented profile234 acceptance.

Diagnostics reuse the actual larger public guarded fixture and restore original
entries and DLL file. Session `warp_foreign_color_aliases.cpp` SHA256:
`5889984679903378283456d0dbeac83dce8b635b6bc2a88703c303e7efbd7b0c`;
`warp_foreign_color_permissions.cpp`:
`3be838948172e193f5f815c478c90ea24b9a1c3c0f4833e7b148bcac4cecc4b8`.
Evidence: `w2-v234-color-alias-*.log`,
`w2-v234-sampled-color-*.log`. The failed unmodified-permission run is retained.
Adding simultaneous access alone to a stock NV12 export does not repair stock
import/readback (`w2-v234-planar-flags-nv12-stock-to-stock.log`); its device
vtable is restored. No production flag change is justified by that experiment.
Unknown formats, foreign BC/planes, general clean refusal, compiler/construction
accounting and remaining W2 operation matrices remain open.

#### Profile v233 canonical R32-family sharing

The compact native geometry already preserves TYPELESS/FLOAT/UINT/SINT placed
aliases. Only UINT had been admitted as a trailer-free canonical foreign
resource. Independent session-only measurements extend the evidence before
changing that selector:48 guarded process controls cover TYPELESS/FLOAT/SINT,
four mip/array/1D-array/volume shapes and all four stock/owned combinations.
Only the process-local format predicate input is adjusted; original geometry,
pitch/extent and mapping checks remain, original entry bytes are restored and
the DLL file hash is unchanged. Twelve unmodified stock-to-owned controls
reproduce exact public0x887a0005/removal0x887a0020.
Evidence: `build-rel\w2-v232-r32-layout-*.log` and
`w2-v232-r32-unmodified-*.log`. These measurements are not production acceptance.

Production now selects the verified R32 family while retaining every other
canonical check and explicit/legacy trailer path. Native canonical imports
cover all four formats in1D/2D/3D, wrong family/pitch, oversized dimensions,
truncated mappings and rollback. FLOAT is now valid, so the former wrong-format
negative uses an unverified RGBA8 family instead.

Seventy-two additional required public controls cover24 same-process and48
separate-process routes. Width11, four mips, height7 where applicable, three
array layers and depth5 volume shapes with simultaneous access exercise complete
payload/padding/guards,
source preservation, exporter/list/allocator/handle retirement and fresh
imported-resource replay. The11x7 three-layer four-mip FLOAT shape reproduces
the original refused resource without a diagnostic override.

Initial compiler/DDI4 pass in12.65s; all153 sharing and directly dependent
ownership, quota, fence, command, trace and removal controls pass in14.46s
(`build-rel\w2-v233-r32-native-focused.log` and
`w2-v233-r32-public-final-initial.log`). Profile233/bridge24 has8219 required,
8240 compiler and8274 total registrations, including144 sharing gates.
The full public8168/main4582 baseline at clean profile232 remains separate.
Other foreign families/planes, general clean refusal, compiler/construction
accounting and remaining W2 admitted-operation matrices remain open.

At clean2c5b598da87118da323b58b226e226f0a0f99c88, the rebuilt main/package
compiler DLL hash matches
`efc4814adf38174cbc7ae989c3b8de7d34d4ac08f4da3740bdf92717a478dcb6`;
the shim hash is
`9321f9e40d789e12766acc31fc9960b477b0767498858fbbd6f8a9e5c5f55d5b`.
All153 selected required public controls pass in17.48s, with exact-name coverage
of all72 new gates and144 sharing gates. Native provenance reports the exact
source revision; actual sizing8 and submission6 remain allocation free under
the calibrated Debug CRT controls. Actual `check-feme` passes4582 expanded
cases and1502 unique physical tests,15 skipped and10 unsupported, in705.63s
after same-shell FeMe CPU Vulkan preflight. Evidence:
`build-rel\w2-v233-public-regression.log`,
`w2-v233-committed-{provenance,layout-allocations,submission-allocations}.log`,
`w2-v233-vulkan-preflight.log`, `w2-v233-full-source.log` and
`w2-v233-check-feme.log`. The complete public8168 sweep remains the separately
pinned profile232 baseline; this is not a relabeled full8240 sweep or a
controlled performance comparison.

A read-only follow-up reproduces valid array-import removal for all23 remaining
mapped typed formats (`build-rel\w2-v233-unmodified-typed-*-array-inbound.log`).
Session-only canonical/inline-geometry hooks independently measure416 guarded
controls,26 formats by four shapes by four stock/owned routes, with DWORD-row
alignment,16-byte nonvolume slices/mip starts and packed volume slices
(`w2-v233-compact-row4-*.log`). Both process-local entries are restored and the
DLL file is unchanged. Preserve `w2-v233-compact-62-mips-owned-to-stock.log`:
the earlier row1 candidate corrupts R8 row1 at readback byte768; it is not a
passing contract. The successful broader candidate is not yet production
acceptance. A future geometry change must preserve older explicit version1
row1/512-byte-slice metadata, required pitches and the independently selected
foreign format boundary. No BC/plane contract is inferred.

#### Profile v232 public submission ownership admission

The new bounded public control verifies the profile231 ownership charges
through D3D12, rather than inferring public Close behavior from native callbacks.
It records a copy before filling the explicit4MiB allowance with calibrated
timestamp-query storage. Native owner admission requests40 bytes with13
remaining; public Close returns exact E_OUTOFMEMORY without removal. Failed-list
destruction, allocator reset and fresh-list recording/Close recover.

Separate public one-/two-queue measurements align another query holder to
leave fixed queue/stack storage but not the closed-recording cell. Both
consecutive attempts reach the actual56-byte cell request with29 remaining,
return null-output E_OUTOFMEMORY and preserve device health. Native
createQueueCells now emits a distinct diagnostic on failure. Holder retirement
permits queue creation, and both compatible queues execute changed upload
patterns through the recovered closed recording with complete readback guards
and unchanged sources. The required gate demands both native failure markers.

The timestamp-query binary search is shared with the existing three workspace
controls, preserving their phase-specific diagnostics. No private ledger
introspection, guessed stack size, production cap change or global pressure
test is introduced. Initial compiler/DDI4 pass in6.61s, and all seven public
new/existing ownership, command, fence and quota controls pass in7.43s.
Evidence: `build-rel\w2-v232-public-submission-initial.log`,
`w2-v232-focused-initial.log` and `w2-v232-public-focused.log`.
Profile232/bridge24 adds one required gate:8147 required,8168 compiler and8202
total package registrations. W2 remains in progress on its other obligations.

At clean c0764d1b393453f80b833a2582966671415b5be4, main and package
compiler DLL hashes match
`6bcb0cbbdd8af82b282c1293d2163c4a38ea02bcc904ac0e2e8358d9ff6acbef`;
the shim hash is
`0bb5789970de60882d07982da0b7c90b6aa737a39bfa3f4a061601f6edb9c94c`.
All8168 unique public compiler controls pass in2066.63s, including every8147
required gate and72 sharing controls. The exact-name audit rejects missing,
duplicate or unexpected names. Portable geometry21 and focused compiler/DDI4
pass; raw native provenance/commands/fences, all eleven prior memory phases,
the new owner/cell boundary and both public trace modes pass. Actual native
sizing8 and all six submitting-thread callbacks remain allocation free under
the independently calibrated Debug CRT diagnostics.

The actual full `check-feme` passes4582 expanded cases and1502 unique physical
PASS records,15 skipped and10 unsupported, in927.55s with same-shell FeMe CPU
Vulkan preflight. Evidence: `build-rel\w2-v232-public-regression.log`,
`w2-v232-tested-{unit,focused}.log`,
`w2-v232-committed-native-{provenance,commands,fences,memory-admission,submission-admission,duplicate-submissions,reference-duplicate-submissions}.log`,
`w2-v232-committed-{layout,submission}-allocations.log`,
`w2-v232-vulkan-preflight.log`, `w2-v232-full-source.log` and
`w2-v232-check-feme.log`. These shared-host times are not performance
comparisons, and the passing inventory does not close the remaining W2 gates.

#### Profile v231 pre-admitted immutable submission ownership

The ordered fake-KMD prerequisite087b26b1fcbb preserves successive Ready
signals behind their Done waits and notifies future CPU waits. The production
submission path now transfers original chains into charged immutable owners
at direct-list Close and pre-admits compatible queue cells at Close/queue
creation. Execute allocates no pending node or command snapshot. Stable cell
identities and batch boundaries use positive Ready deltas, each followed by
a Done wait. Pending references survive list reset/destruction; cancellation
retires them. One resource-state batch still spans each Execute call.

The focused native fixture requires genuine Close-owner quota failure,
list-local error only, allocator/new-list recovery, queue-cell denial with
complete rollback, unchanged allowance during duplicate submissions and exact
completion10 after held originals/replacements survive two resets.
The first four focused fixtures pass in10.72s.

The new public owned/reference controls both pass a literal atomic trace
`1,2,1,1,1,3`, counter6, complete readback guards and unchanged upload bytes.
They fence replay of completed recordings, legally reset pending lists and
release list objects behind a held gate while retaining allocators and
referenced objects until completion. The initial proposed unfenced replay
with early allocator retirement is not a valid stock oracle; its failed logs
are preserved separately. Native defensive duplicate-DDI tests do not extend
the public API contract.

The initial required public quota gate correctly fails because the control
block attempt is denied earlier at reflection. Changing only its query-holder
count8454 to8445 restores the intended control-block diagnostic; all eleven
required phase markers and recovery checks remain. The six public replay,
commands, fences and bounded-admission controls then pass in10.90s.
Profile231 registers8146 unique required gates,8167 compiler controls and8201
total package tests.

Clean125e9a53141c passes portable21, focused4, raw provenance/commands/
fences/admission and both public trace controls. The exact-name audit finds
all8167 public compiler controls passing in1730.05s, including all8146
required gates and72 sharing controls. Actual `check-feme` passes4582
expanded cases/1502 physical records in710.53s, with15 skipped/10
unsupported after same-shell FeMe Vulkan preflight.
Evidence: `build-rel\w2-v231-public-regression.log`,
`w2-v231-check-feme.log`, `w2-v231-before-final-audit.log` and the
`w2-v231-committed-native-*` logs. Tested compiler SHA256:
07424204e4a6d9fa28e8cf42be574e00bbb148ffd60b92a6cdcd7e15a894c7a8;
shim2187b4887cdabf347d80794427889a085e6319faf8f2d3d34d87755032649677.

Session `warp_submission_allocations.cpp` positively calibrates the actual
native allocating layout helper at three allocations/1248 bytes, then uses a
temporary own-process entry redirect to measure zero submitting-thread Debug
CRT allocations in each of six actual native Execute calls, including a
two-list batch and held replacements. The literal counter/tag/guard oracle
also passes; entry bytes are restored and the DLL file hash is unchanged.
The source SHA256 is
d73e93ef4e9a3a8c45419dab0e5d28895172fa1d36793e65277d0eae1f8c4d4a.
Evidence: `build-rel\w2-v231-submission-allocations-final.log`.
This is not a claim about worker/compiler construction allocations.

The independent refusal diagnostic adds E_INVALIDARG,
HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED/ERROR_INVALID_DATA),
DXGI_ERROR_INVALID_CALL, E_ACCESSDENIED and E_HANDLE to the six prior
unsupported/interface/unavailable variants. Every new mapping still returns
0x887a0005/null with removal0x887a0020 despite valid private sizing. Each
override hits once and is restored. The same stock import succeeds, and the
E_OUTOFMEMORY control remains clean. Evidence:
`build-rel\w2-v231-foreign-refusal-*.log`. No production import behavior,
fabricated OOM or new exception is introduced. This characterizes tested
substitutions, not architectural impossibility.

These results close native submission snapshot ownership, not W2's
LLVM/ORC/construction/infrastructure accounting, remaining foreign contracts
and clean refusal, or admitted-operation matrices. W2 remains in progress.

#### Profile v230 allocation-free native geometry and refusal boundary

Portable prerequisite5258671c5d57 preserves the existing vector-returning
layout API and adds caller-owned output, tested with literal compact volume
offsets and untouched tail canaries. Native154b4269fc2d uses a fixed16-entry
table plus count for resource geometry, directly writes the second planar
record, and charges the complete actual ResourceState rather than vector
capacity. The supported bounds need at most15 mip records or two plane
records. Buffers also pay the full inline object size; shared layouts,
legacy trailers, required pitches and mapping/ownership checks are unchanged.

The session `warp_layout_allocations.cpp` Debug CRT hook calibrates through
the actual native allocating helper (three observed allocations,1248-byte
layout), then reports zero allocations for eight real sizing callbacks:
the compact array/1D-array/volume shapes, maximum15-mip sizing, small
placement and three planar array formats. This is sizing-only evidence,
not a large backing allocation or a global pressure test.

The first raw quota run correctly rejects the old fixture alignment:
reflection creation unexpectedly succeeds after changed private metadata
alters the number of admitted signatures. The failed log remains
`build-rel\w2-v230-native-memory-admission.log`. Both narrow query-holder
counts increase by53; all eleven original phase-specific quota denials,
runtime-owned fence operations and recovery remain required and pass.
No production quota default, phase marker or exception changes.
An initial validation-script singleton string was not a safe native
argument splat; the preserved rejected-usage log precedes the corrected
explicit string-array run.

Clean154b4269fc2d passes portable21, focused4, raw native provenance,
six dispatches, complete fences and bounded admission. All8165 public
compiler controls pass in1829.77 seconds, including all8144 required
and72 sharing controls among8199 registrations. Actual `check-feme`
passes4582 expanded/1502 physical in827.57 seconds,15 skipped/10 unsupported,
after same-shell FeMe Vulkan preflight. Tested compiler SHA256:
`7cec755a849c04e6287b3fef67467d77cc262efed7254fb856609b9a646a9497`;
shim:
`e95f8a491ff0aeed4b60e6aab9ed4a9da16d3f05c5efac0d63e07b329114d4f3`.
Logs and exact inventory/source audits use `build-rel\w2-v230-*`.

Separate session-only `warp_foreign_refusal.cpp` creates a named stock
R32_FLOAT11x7/three-layer/four-mip resource. Stock-to-stock import returns
S_OK with a resource and healthy devices; owned import returns0x887a0005,
null output and removal0x887a0020. `warp_foreign_refusal_deferred.cpp`
resolves exact owned PDB sizing/open entries and temporarily traps/restores
only those process-local entries. Substituting R32_UINT only in the sizing
description gives private sizes while preserving the original real-open
FLOAT description; real rejection still removes. Injected E_NOTIMPL,
DXGI_ERROR_UNSUPPORTED, DXGI_DDI_ERR_UNSUPPORTED, E_NOINTERFACE,
D3DDDIERR_NOTAVAILABLE and DXGI_ERROR_NOT_CURRENTLY_AVAILABLE also remove.
The E_OUTOFMEMORY control alone among the tested values propagates that
error with null output and a healthy device. Each final diagnostic records
one sizing/open override and successful restoration; no production code,
DLL file, global environment or acceptance gate is patched.
Final logs are `w2-v230-foreign-refusal-final-HRESULT.log`, plus stock-control
and confirmed baseline logs. These results rule out the tested simple
error-substitution fixes, not every possible architecture. Do not fabricate
OOM or silently authorize unsupported-import removal. Additional verified
foreign contracts or an explicit clean-refusal policy/architecture decision
remain necessary; W2 is not complete.

#### Profile v229 verified compact R32 foreign sharing

Implementation c4962856f2d6 implements the independently measured stock
R32_UINT mip-major layout: tight rows, 16-byte array slices and mip starts,
but packed volume slices. The portable helper's independent mip alignment
preserves default Vulkan geometry. Native TYPELESS/FLOAT/UINT/SINT geometry
stays consistent for compatible placed aliases. Canonical foreign admission
is restricted to R32_UINT, exact pitch and exact minimal rounded allocation
extent, followed by original-mapping validation. FeMe version1 trailers remain
separately allocated/charged and mandatory for larger allocations; corrupt
trailers cannot fall back. Older 512-byte explicit slices still import.

All eight original unrelabelled public reproductions pass in both cross-UMD
directions for mips/array/1d-array/volume, with complete guarded imported
readback and replay after exporter retirement. They are now required process
gates. All72 sharing controls pass together in6.98 seconds. Native tests cover
canonical/legacy imports, wrong format/pitch, truncated mappings and corrupt
trailers; physical barrier extents use the changed geometry. The initial
focused run correctly failed its old512-byte barrier literals; updating those
dependent expectations yields all4 passing, without changing production
barrier checks or the public byte oracle.

Clean c4962856f2d6 passes portable20, focused4 (4.88 seconds), native
provenance/six-dispatch/fences/admission, all8165 public compiler controls
(2098.81 seconds), and actual check-feme4581 expanded/1502 physical
(842.55 seconds,15 skipped/10 unsupported). All8144 required gates among8199
registrations have exact public PASS records. Same-shell FeMe Vulkan preflight
passes. Logs use `build-rel\w2-v229-*`; `before-final-audit.log` independently
checks names, counts, source revision, original reproductions and protected
notes/roadmap. An initial anchored public selector matched zero tests and
was rejected; its preserved empty-filter logs are not validation evidence.

A separate bounded owned-only prototype additionally verifies the future
submission admission boundary. Using exact PDB data/function identifiers, it
temporarily traps/restores only this process's closeList entry, reports
list-local E_OUTOFMEMORY, and lets the original callback run. Public Close
returns0x8007000e without removal; destroying the failed list, resetting its
allocator and closing a fresh list all succeed. This is callback-boundary
evidence, not real submission storage admission or a new passing gate.
Source `files\warp_close_error.cpp` SHA256
06ba5e68d86386602d5d0b0f511caf08072489635ead6edafd890ac7ee6b5e6d;
logs `build-rel\w2-v229-close-error-recovery{,-build}.log`. Earlier broad PDB
wildcards also matched UnsupportedDDI functions and EH destructor funclets;
their rejected attempts are preserved.

Other foreign formats/planes and clean unknown-layout refusal remain open.
Submission ownership, LLVM/ORC and construction scratch, other execution
infrastructure and admitted-operation matrices still block whole W2. Native
resource geometry's temporary vector before admission is a separately
identified bounded construction-scratch gap, not fixed by this layout work.
No new acceptance exception, host-pressure run or product feature level.

#### Profiles v227/v228 fence elimination and prepared CPU heaps

Fence implementation eb666104d2fb removes unused placement copies and the
private fence registry. Valid private size is zero; creation/destruction
preserve validation and paired per-device liveness without allocating UMD
storage. The runtime/KMD continues to own values, waits, events and shared
handles. Direct controls use multiple null-private handles across device
states at a fully reserved ledger and check unchanged allowance, balanced
retirement and invalid inputs. The public 4 MiB fixture reuses its existing
queue for CPU/GPU ANY/ALL completion at the metadata limit. Focused4/native34
pass in 7.76/28.20 seconds (`build-rel\w2-v227-tested-*.log`). No separate
profile227 broad/full run is claimed.

CPU prerequisite f33eaf229983 adds checked borrowed preparation with four
caller-owned output views. Shared validation checks every extent/capacity
before writes; only required prefixes are reset/materialized. Borrowed copies
alias caller storage, while ordinary owned copies remain independent and
preserve allocation order. Thirty focused CPU heap/dispatch/batch tests pass.
Implementation 1e3ac17a56c6 adds a third compiler-workspace lease for exact
physical buffer/image/sampler heaps and the optional runtime range table.
Reserved reflected prefixes plus recorded unbounded sizes fix capacities;
descriptor counts do not substitute for sparse physical heap prefixes.
All three leases survive actual deallocation. The existing workspace mutex
spans checked borrowed refresh and full native invocation, including the
zero-binding path; ordinary clients keep owned preparation.

Compiler controls observe all three callback/ledger intervals, independently
deny owner/arrays/CPU heaps one byte short, require exact allowance, and retain
full-ledger shared/distinct workspace concurrency and post-external-retain
dispatch. Native calibration succeeds without changing existing slack values;
a third helper uses 335 query slots of slack. The real CPU request is 120 bytes
including the native callback carrier, with 13 available. Header growth leaves
285 available for the independent 512-byte compiler-array denial; frontend
admission remains 856/733 requested/available. Each helper returns public
Close E_OUTOFMEMORY without removal, recovers allocator/new-list recording and
replays four changing scalars, including final held-source retirement.

At clean 1e3ac17a56c6, compiler/probe4 pass in 8.53 seconds, native34 in 19.72
seconds and CPU30 pass (`build-rel\w2-v228-tested-{focused,native-controls,unit}.log`).
The strengthened memory gate has eleven distinct quota diagnostics plus one
full-cap fence success, twenty-two denial labels and three recovered held
replay sets (`build-rel\w2-v228-committed-native-admission.log`).
Other observed requests/available bytes remain queue/stack
1,048,752/24,965, mapped JIT 131,152/3,669, reflection 708/449, control block
40/13, query/barrier nodes 2,088/745 each, root snapshot 2,560/745 and
groupshared 32,915/29,933. Metadata controls remain nineteen lists, one
signature and no additional queues. These are fixture observations, not
production constants.

All 4,126 selected public controls pass in 1,279.33 seconds, with exact
registered-name equality: 4,114 required plus twelve extras
(`build-rel\w2-v228-public-regression.log`). After same-shell FeMe Vulkan
preflight, actual `check-feme` passes 4,578 expanded cases / 1,502 unique
physical PASS records, 15 skipped and ten unsupported in 793.60 seconds
(`build-rel\w2-v228-check-feme.log`, source pin in
`build-rel\w2-v228-full-source.log`). This combined source includes profile227
and the CPU prerequisite. Profile228/bridge24 retains the 8,136 required /
8,191 registered / 8,157 compiler-name inventory and null product feature
level. Native provenance, six-dispatch command execution and full fence/
sharing controls pass at that revision. The compiler DLL SHA256 is
df566cce16b7af9e0759199b78a3543630bdbbc109aa5370ae25f24419fc464e;
the native-tested shim SHA256 is
3cc561657c8c90bfc9355481b538be44e373215f87394792a178f5b35c7da7be.
Shared-host timings are not performance comparisons.

Separate bounded, source/binary-unchanged protocol experiments identify a
possible submission direction, not production acceptance. An owned PDB
lookup supplies exact queue/owner/context fields. The real KMD rejects both
decreasing opaque-pointer ready values and CPU resetting ready to zero with
E_INVALIDARG (`build-rel\w2-v228-ready-identity.log`). A monotonic-delta probe
instead enqueues identities 0,1,0,0,1 as ready values 1,3,4,5,7, each followed
by its done dependency. All submissions return behind a still-zero public
gate; after CPU release, every identity decodes exactly and public completion
and device health pass (`build-rel\w2-v228-ready-delta.log`). Immutable
recordings still need admission-time counted per-queue cells, cancellation
cleanup and preserved ExecuteCommandLists batch boundaries; one pending
intrusive link per recording remains unsafe.

Separate physical-layout probes now measure rather than infer the R32_UINT
foreign mismatch. An owned allocation's complete 64 KiB payload is filled
with physical-offset tags while its separate 64 KiB layout tail is preserved;
a System32-selected child imports and reads every logical row. Stock-created
textures are independently filled through public copies with distinct
subresource/depth/row tags. A process-private owned sizing-entry trace locks
the original opened KMD allocation, reads only its validated mapped extent,
then unlocks and restores the original instruction. No production metadata
or return value changes; the historical public import removal remains and is
explicitly not acceptance. Both measurements agree: 11x7 mip starts
0/320/384/400, 11x7 array-layer starts 0/320/640, 17x1 layer starts 0/80/160
and 11x7 volume slices 0/308/616. Combined arrays remain mip-major:
three-layer 11x7 mip offsets 0/960/1152/1200, with per-mip layer strides
320/64/16/16. Volume mip starts are 0/928/992/1008, with packed depth rows
inside each mip. All logical row tags are unique and affine.
Evidence is `build-rel\w2-v228-layout-*-{owned,stock}.log` and
`build-rel\w2-v228-stock-*-{producer,capture}.log`; failed ambiguous PDB-type
lookup and standalone build attempts remain separately logged. These bounded
measurements motivate a checked compact-layout implementation and independent
public guarded roundtrips; they do not close any foreign gate yet.

Submission ownership, LLVM/ORC bookkeeping/construction scratch, other
execution/worker storage, foreign interoperability and remaining admitted
operation matrices independently keep W2 open. No new refusal exception or
shared-host memory-pressure claim is introduced.

#### Profile v226 recording-prepared compiler dispatch arrays

Implementation 2549e9cd8616 adds explicit bridge24 compiler workspace creation,
destruction and prepared dispatch without changing existing dispatch descriptor
layouts. Recording creates this owner inside the shared frontend workspace.
Owner/range-table admission precedes allocation; a separate exact lease covers
binding-order arrays, descriptors/bindings, access contexts/guards, fixed-capacity
image mip layouts and samplers. Partial failure retires both leases through
actual array/owner deallocation. A strong pipeline reference survives external
PSO retirement. Per-workspace serialization protects default/error reset, live
input validation and complete invocation. Pipeline identity, input counts and
per-class runtime totals must match preparation; prepared images require access
validation. Ordinary dispatch retains its allocation/validation order and eager
unguarded BC path. CPU prepared descriptor vectors remain outside this slice.

The native callback carrier previously released its allowance inside its own
destructor; swapping its lease to a local before deletion keeps that storage
charged through actual deallocation. Focused workspace tests record both
requested bytes and observed ledger starts, accounting for the native callback's
own reservation-carrier extent. Header and array one-byte-short/exact-cap
controls verify rollback and final release. Other cases cover invalid metadata,
pipeline/count/group mismatch and recovery, four concurrent replay streams
(two sharing a workspace, another prepared PSO, and an ordinary client),
fully reserved ledger execution and dispatch after external pipeline references
retire.

Four compiler/probe fixtures pass in 6.62 seconds
(`build-rel\w2-v226-tested-focused.log`). Thirty quota/invalid-setting/BC controls
pass in 19.38 seconds (`build-rel\w2-v226-tested-native-controls.log`).
The native helper now runs independently for frontend and compiler workspaces.
Its compiler phase admits header/range storage, then denies real 512-byte arrays
with 389 available. Public Close returns E_OUTOFMEMORY without removal.
Destruction/allocator reset/new-list recovery succeeds; four changing scalars
replay exactly, with the final replay held until source list/allocator/PSO
retirement. The frontend phase remains distinct at 856/733 requested/available
bytes (`build-rel\w2-v226-committed-native-admission.log`).

All ten quota diagnostics and twenty-one public denial labels pass. Other
requests/available bytes remain queue/stack 1,048,752/24,965, mapped JIT
131,152/3,669, reflection 708/449, control block 40/13, timestamp and barrier
nodes 2,088/745 each, root snapshot 2,560/745 and groupshared 32,915/29,933.
Metadata controls remain nineteen lists, one signature and no additional queues.
These are observed ARM64 fixture sizes, not production constants.

Preserved initial failures are not counted as passes. Fifteen owned controls
failed the strict export checker while reference controls passed
(`build-rel\w2-v226-initial-native-controls.log`); adding exactly the three new
export names preserves set equality. A later focused test incorrectly compared
payload requests to native callback charges and failed
(`build-rel\w2-v226-extended-focused.log`). Using observed ledger starts fixes
that test's carrier-overhead assumption; all four fixtures pass in 7.05 seconds
(`build-rel\w2-v226-accounted-lease-focused.log`) before the final test expansion.

At clean 2549e9cd8616 all 4,126 selected public controls pass in 1,682.61 seconds
(`build-rel\w2-v226-public-regression.log`): 4,114 required and twelve extras,
with exact registered-name equality. Full `check-feme` passes 4,577 expanded
cases and 1,502 unique physical PASS records, 15 skipped and 10 unsupported in
819.59 seconds (`build-rel\w2-v226-check-feme.log`, source pin in
`build-rel\w2-v226-full-source.log`) after same-shell FeMe Vulkan preflight.
Native provenance/commands pass at that revision
(`build-rel\w2-v226-committed-native-*.log`). Profile226/bridge24 retains the
8,136 required / 8,191 registered / 8,157 compiler-name inventory and null
product feature level. Shared-host timings are not performance comparisons.

Separate bounded process-local experiments sharpen the remaining boundaries.
A stock-System32 WARP probe accepts both same-batch [A,B,A] command lists and
two pending ExecuteCommandLists(A) calls behind a CPU-released queue gate.
Thus a single intrusive pending occurrence per recording is not a safe
replacement for submission snapshots. An owned-module ARM64/PDB trace forces
createFence to return E_OUTOFMEMORY: public CreateFence returns 0x887a0005/null,
removal reason is 0x887a0020 and no destroyFence callback occurs before return.
An unpublished-fence destroy diagnostic is not the cause in this trace.
All retained FenceObject placements are unused outside size/create/destroy.
A second process-local experiment with zero private size and no retained
fence state passes CPU signal/completion, queued wait/signal, shared export/
import and source-retirement controls (five matched size/create/destroy calls).
These experiments change no production files or binaries and are not quota
acceptance; implement and validate storage elimination next.

Submission snapshots, CPU prepared vectors, LLVM/ORC bookkeeping/construction
scratch, other execution/worker storage and production fence metadata remain.
Foreign layout/failure mapping and remaining admitted-operation matrices still
independently prevent W2 closure.

#### Profile v225 recording-owned native frontend dispatch workspace

Implementation 129b57b1a3d1 replaces execution-time native DispatchBindings and
descriptor-slot array allocations with a recording-admitted intrusive owner.
Counts derive from deduplicated recorded binding classes and static samplers,
not volatile descriptor values. Checked aggregate admission precedes the owner
and exact arrays: slot maps, buffer bindings/access spans, image bindings and
resource handles, fixed-capacity mip layouts, samplers and per-class errors.
Partial failure rolls back; a custom retirement path retains allowance through
all array and owner deallocation. Zero-binding commands need no owner.

Recording-domain bundle copies and submission-domain copies retain the same
workspace without allocating another. Its exclusive lock covers resolution
and the complete direct/indirect loop. Every iteration resets defaults/errors
and refreshes live heaps/resources, root constants and indirect arguments.
Sharing serializes reuse of one recording's workspace, not distinct commands.
The owning pointer grows fixed RecordedCommand storage by eight bytes, included
in existing node admission. Compiler-side dispatch arrays and CPU prepared
vectors remain separate unaccounted storage.

Four existing compiler/probe fixtures pass in 8.63 seconds
(`build-rel\w2-v225-tested-focused.log`). The new public fixture uses a small
two-buffer shader so captured-binding growth does not mask workspace admission.
Bounded public resource/query calibration leaves 733 bytes; the actual 848-byte
workspace request fails with the required workspace-specific diagnostic.
Public Close returns E_OUTOFMEMORY without removal. Destroying the failed list,
retiring holders and resetting its allocator permits a new successful list.
Four replays verify exact changing input/output scalars. The fourth remains
behind a queue gate until its source list, allocator and PSO are destroyed,
then executes and retires without removal.

Preserved calibration evidence includes a fixture compile failure from taking
the address of a WRL ComPtr rather than its interface storage
(`build-rel\w2-v225-native-fixture-build.log`), and the first large-shader
fixture, which exhausted captured-binding growth and failed recovery rather
than reaching workspace admission
(`build-rel\w2-v225-workspace-calibration.log`). Neither is counted as proof.
The small shader reached the workspace boundary, but fixed-node growth shifted
the old 8,402-slot control-block window to a second reflection denial.
The strengthened gate caught the missing diagnostic
(`build-rel\w2-v225-tested-admission-gates.log`). Reducing only that alignment
to 8,401 restores the actual control-block phase; both quota gates pass in
4.36 seconds (`build-rel\w2-v225-calibrated-admission-gates.log`).

All nine distinct phase markers and twenty public denial labels/recovery
controls pass. Native requests/available bytes are queue/stack
1,048,752/24,965, mapped JIT 131,152/3,669, reflection 708/449, control block
40/13, timestamp and barrier nodes 2,088/745 each, root snapshot 2,560/745,
groupshared 32,915/29,933 and frontend workspace 848/733. Metadata controls
remain nineteen lists, one signature and no additional queues. Sizes describe
this ARM64 fixture, not production constants.

Scope-only correction 4d4ee376a6e1 removes an incorrect sixteen-mip description;
the actual code already uses FeMeWarpMaxImageMipLevels (fifteen). The first public
run was stopped and preserved in
`build-rel\w2-v225-public-before-scope-correction.log`, not counted as a complete
run. Main/package binaries were rebuilt, provenance/commands/admission repeated,
and regression restarted at clean 4d4ee376a6e1.
All 4,126 selected public controls pass in 1,312.11 seconds
(`build-rel\w2-v225-public-regression.log`): 4,114 required and twelve extras.
This covers buffer/image/sampler/root-promise and adjacent query/indirect/bundle/
clear/residency routes, including the static-sampler mismatch diagnostic extras.
It is not a complete public sweep or a new acceptance exception.
Native provenance/commands retain 3/3 shader/shared-pipeline lifetimes and six
dispatches (`build-rel\w2-v225-scope-corrected-native-*.log`).

Actual full `check-feme` at clean 4d4ee376a6e1 passes 4,577 expanded cases and
1,502 unique physical PASS records, 15 skipped and 10 unsupported in
1,065.59 seconds (`build-rel\w2-v225-check-feme.log`, source pin in
`build-rel\w2-v225-full-source.log`), after same-shell FeMe Vulkan preflight.
Profile225 strengthens the existing gate with its ninth diagnostic; bridge23,
null product feature level and the 8,136 required / 8,191 registered /
8,157 compiler-name inventory are unchanged. Shared-host timing is regression
evidence, not a controlled performance comparison.

Submission snapshots, compiler dispatch arrays/CPU prepared vectors,
LLVM/ORC bookkeeping and construction scratch, other execution/worker
infrastructure and fence metadata remain. Foreign layout/failure mapping,
fence clean admission and remaining admitted-operation matrices still
independently prevent W2 closure.

#### Profile v224 pipeline-owned groupshared workspace

Implementation 39465521c7f6 pre-admits the immutable compiled groupshared
size plus alignment slack and the complete workspace owner before either heap
allocation. Compute pipeline publication waits until both allocations and
alignment succeed. A custom owner deleter keeps its allowance through payload
and owner deallocation. Each separately created PSO owns its workspace;
allocation-free retains share it and preserve the final-reference lifetime.
Zero-sized stages allocate no workspace owner.

Copied memory callbacks opt into this bounded-storage contract. A per-pipeline
mutex covers zeroing and complete group invocation, permitting dispatches to
interleave groups but not concurrently reuse that storage. Validation callbacks
must not recursively dispatch the same pipeline. Default clients retain their
per-dispatch allocation and existing concurrency. No late execution quota
request, bridge-layout change or global worker-policy change is introduced.

Four compiler/probe fixtures pass in 10.43 seconds
(`build-rel\w2-v224-tested-focused.log`). Extended accounting controls require
one-byte-short rollback and exact-cap PSO creation, distinct PSO charges and
complete shader/pipeline/final-retain retirement. A grouped original-DXIL fixture
also executes three concurrent eight-replay streams, two through the same
retained PSO, with all remaining ledger allowance reserved. Every output and
guard word is checked; the ledger remains full during execution and returns
to its baseline after final retirement.

Both strengthened public admission/invalid-setting gates pass in 5.02 seconds
(`build-rel\w2-v224-tested-admission-gates.log`). At the committed revision,
all 262 selected public controls pass in 58.66 seconds
(`build-rel\w2-v224-public-regression.log`): 258 required and four extra
grouped-buffer/CBV/atomic/root/query/indirect/bundle/seam/residency/clear controls.
This is not a complete public-probe sweep.

The real bounded 4 MiB native phase uses a runtime-indexed 8,192-word
groupshared shader, avoiding optimization to a smaller array. A 32,915-byte
owner/alignment/32-KiB-payload reservation fails with 29,941 available.
Public PSO creation returns E_OUTOFMEMORY, null output and a healthy device.
After metadata holders retire the same PSO creates and destroys successfully.
Committed provenance/commands report the implementation revision, 3/3 balanced
shader/shared-pipeline lifetimes and six dispatches.

Preserve `build-rel\w2-v224-initial-native-admission.log` as calibration:
although the new workspace phase passed, fixed wrapper growth made the
old 8,404-slot control-block window fail at reflection instead. Reducing only
that alignment to 8,402 slots restores the distinct 40-byte control-block
denial with 13 available. The final calibrated and committed logs require
exactly one reflection marker and one control-block marker, not two copies of
an earlier failure (`build-rel\w2-v224-calibrated-native-admission.log`,
`build-rel\w2-v224-committed-native-admission.log`).

All eight quota phases and 19 public denial labels/recovery controls pass.
Other requests/available bytes are queue/stack 1,048,752/24,981, mapped
JIT 131,152/3,685, reflection 708/465, timestamp and barrier nodes
2,080/1,329 each, and root snapshot 2,560/1,329. Metadata controls remain
19 lists, one signature and no additional queues. Profile224 strengthens
the existing gate with its eighth required diagnostic, retaining bridge23,
null product feature level and the unchanged 8,136 required / 8,191 registered /
8,157 compiler-name inventory.

Actual full `check-feme` at clean 39465521c7f6 passes 4,577 expanded cases
and 1,502 unique physical PASS records, 15 skipped and 10 unsupported in
1,017.31 seconds (`build-rel\w2-v224-check-feme.log`, source pin in
`build-rel\w2-v224-full-source.log`), after same-shell FeMe Vulkan preflight.
Adding a RUN line to the existing grouped fixture does not add a physical
registration. This shared-host run is regression evidence, not a controlled
performance comparison.

Submission snapshots, dispatch descriptor/context arrays, other execution/cache
workspace, LLVM/ORC bookkeeping and construction scratch, other worker
infrastructure and fence metadata remain. Fence public failure mapping,
foreign legacy texture interoperability/refusal and other operation matrices
still independently prevent W2 closure.

#### Profile v223 fixed-scratch native BC execution

Implementation 1dd854444482 replaces native guarded BC full-image decoded
storage and per-image block caches with logical packed mip layouts and a
texel-read callback. `FemeImageReadAccessGuard` prefixes the unchanged
three-field ordinary guard; a new opt-in image flag selects its read function
without changing existing descriptor or ordinary-guard layout. Bounds/masks
and original compressed-block validation precede reads. Failure uses the
existing explicit frontend error path, never a successful dispatch.

Each active read decodes one block with the existing nearest BC3 alpha,
fixed8 color interpolation, normalized16 BC4/BC5 and BC6/BC7 implementations,
using 128 bytes of local block storage. At most 16 bytes of runtime scratch
receive one packed texel before ordinary unpacking/swizzle. Logical mip
layouts use checked arithmetic in fixed context arrays; source layouts remain
separate. No decoded image, cache bitmap, cache mutex or new quota request
is needed for native BC execution. Unguarded compiler clients retain eager
decoding. Repeated reads can decode a block again; this bounds storage rather
than promising a performance gain or changing worker policy.

Two focused runtime tests pass in 0.59 seconds
(`build-rel\w2-v223-runtime-focused.log`). They cover all four float/integer
2D/3D read helpers, validation-before-read order, denied and failed reads,
inactive/OOB suppression, opaque non-null data identities and opt-out direct
storage. Four existing compiler/probe fixtures pass in 6.68 seconds
(`build-rel\w2-v223-focused.log`), including guarded compressed-image
validation and existing numerical controls.

All 1,508 selected public controls pass in 635.77 seconds
(`build-rel\w2-v223-public-regression.log`): every 1,350 required BC-named
case, including 1,008 sampler controls across fourteen formats, plus the 158
adjacent root/query/indirect/bundle/seam/residency/UAV-clear controls. These
are 1,504 required gates and four additional controls, not a complete
public-probe sweep. This run used the newly implemented compiler before its
VCS metadata relink; the committed full suite is pinned independently.
The public-tested compiler/shim hashes and pre-relink provenance are preserved
in `build-rel\w2-v223-public-{compiler,shim}.sha256` and
`build-rel\w2-v223-public-native-provenance.log`.

Actual full `check-feme` at clean 1dd854444482 passes 4,577 expanded cases
and 1,502 unique physical PASS records, 15 skipped and 10 unsupported in
1,058.80 seconds (`build-rel\w2-v223-check-feme.log`, source pin in
`build-rel\w2-v223-full-source.log`), after same-shell FeMe Vulkan preflight.
Two new runtime cases also increase the unit shard inventory by one.
This shared-host run is regression evidence, not a controlled performance
comparison.

Committed native provenance/commands pass with 3/3 balanced
shader/shared-pipeline lifetimes and six dispatches. All seven existing
quota phases and 18 public denials/recovery controls remain real and unchanged
(`build-rel\w2-v223-committed-native-admission.log`): queue/stack
1,048,752 bytes with 25,005 available, mapped JIT 131,152 with 3,717,
reflection 708 with 497, control block 40 with 13, each 2,080-byte
timestamp/barrier node with 1,321, and the 2,560-byte root snapshot with 1,321.
No new late quota request or invented decoded-image OOM is substituted for
removing that allocation family.

Profile223 retains bridge23, null product feature level, unchanged
8,136 required / 8,191 registered / 8,157 compiler-name inventory and the
seven existing phase-specific admission diagnostics. No new layout, format,
dimensional admission or acceptance exception is introduced.
Dispatch descriptor/context arrays, other execution/cache/worker storage,
submission snapshots, compiler bookkeeping/construction scratch and fence
metadata still need admission. Fence failure mapping, foreign legacy texture
interoperability/refusal and remaining operation matrices independently keep
W2 open.

#### Profile v222 variable command recording payloads

Implementation 4e7a9cc8d6dd adds optional checked preallocation hooks to the
CRT-local binding arrays, preserving default compiler clients and the exact
allocation / 16-row-then-doubling growth policy. Native helpers reserve the
complete next array before allocation and keep the old allowance until its
storage retires. Failed admission/allocation rolls back the pending allowance;
the original HRESULT is preserved. Zero-length arrays do not request an
invalid zero-byte reservation.

Command lists stage range and static-sampler snapshots together before
publication; second-array failure leaves the prior snapshot unchanged.
Recorded binding, runtime-extent and static-sampler capacities have independent
owner leases. Original and bundle-recording UAV clears reserve their clear
object and full rectangle array with checked aggregate arithmetic alongside
the node, before allocating either. Leases precede their owned arrays so
destruction returns allowance only after payload retirement. Submission copies
remain explicitly outside this accounting slice rather than adding a late
failure to void ExecuteCommandLists.

Focused DDI controls verify hook order, denied growth preserving old rows,
successful growth preserving values, exact/one-byte-short range-plus-sampler
admission, second-array rollback, replacement overlap, sticky list-only error
reporting and complete ledger recovery. Four focused fixtures pass in
5.84 seconds (`build-rel\w2-v222-focused.log`). All 158 selected public
compiler/root/query/timestamp/indirect/bundle/seam/residency and focused
raw/rect/structured/image UAV-clear controls pass in 22.61 seconds
(`build-rel\w2-v222-public-regression.log`): 154 required gates plus four
additional controls, not a complete public-probe sweep.
Actual full `check-feme` at 4e7a9cc8d6dd passes 4,575 expanded cases and
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
627.86 seconds (`build-rel\w2-v222-check-feme.log`, clean source pin in
`build-rel\w2-v222-full-source.log`), after same-shell FeMe Vulkan preflight.

The native fixture pre-creates a valid root containing 128 disjoint SRV ranges,
an independent allocator and an open list before quota saturation. While the
timestamp list still retains its admitted nodes, that healthy list binds the
root. The bind allocates no new command node and denies its real 2,560-byte
snapshot with only 1,321 bytes available. Public Close returns exact
E_OUTOFMEMORY with a healthy device. Neither failed list is submitted.
Destruction of both permits allocator reset, a fresh list and successful
root bind/unbind/close before the upload holder or other metadata retire.
This is payload-specific root evidence; it does not independently prove public
OOM for each binding/extent/sampler/clear payload kind.

The initial fixture in `build-rel\w2-v222-native-initial.log` stopped before
the intended phases: additional retained objects left too little room for even
one positive closed-list control. It is failed calibration, not acceptance.
Leaving one KMD allocation granule in the metadata holder admits 19 closed
lists and one signature, with no additional queues. Rebalancing the compiler
query heap to 8,404 slots preserves actual control-block denial. Committed
evidence in `build-rel\w2-v222-committed-native-admission.log` verifies:

| Phase | Request bytes | Available bytes | Public result |
|---|---:|---:|---|
| Queue worker stack plus fixed metadata | 1,048,752 | 25,005 | E_OUTOFMEMORY/null/no removal |
| Mapped JIT block and tracking | 131,152 | 3,717 | E_OUTOFMEMORY/null/no removal |
| Retained native reflection | 708 | 497 | E_OUTOFMEMORY/null/no removal |
| Actual shared-pointer control block | 40 | 13 | E_OUTOFMEMORY/null/no removal |
| Original timestamp node | 2,080 | 1,321 | Close E_OUTOFMEMORY/no removal |
| Independent root range snapshot | 2,560 | 1,321 | Close E_OUTOFMEMORY/no removal |
| Original global-UAV-barrier node | 2,080 | 1,321 | Close E_OUTOFMEMORY/no removal |

The required checker demands seven phase-specific diagnostics, not merely a
generic node or compiler error. All 18 explicit public denial labels and
retirement/recovery controls pass. Committed native provenance/commands return
zero, with 3/3 balanced shader/shared-pipeline lifetimes and six dispatches.
Profile222 retains bridge23, null product feature level and unchanged
8,136 required / 8,191 registered / 8,157 compiler-name inventory.

Submission snapshots, compiler bookkeeping/construction scratch, decoded
images, execution/cache, remaining workers and fence metadata still need
admission. Fence failure mapping, eight foreign legacy texture failures and
remaining binding/view/counter/state/query/indirect/removal matrices
independently prevent W2 closure. No shared-host pressure test, guessed private
layout or new acceptance exception is introduced.

#### Profile v221 original command nodes and bundle-recording copies

Implementation 85fe634fbb0b centralizes complete fixed-node reservation before
allocation. Original dispatch/indirect, buffer/atomic/texture/whole-resource
copies, immediate writes, queries, UAV clears, barriers and predication use the
shared helper. Its inline lease remains through retained pipeline/query release
and destruction of later owned fields. Preparation failure rolls back temporary
nodes; already recorded prefixes remain charged on the sticky failed list
until retirement and cannot execute.

`copyCommand` now takes an explicit recording/submission domain, separately
from its existing `BeginsList` boolean. Bundle copies reserve before allocation;
submission copies retain their previous behavior without a new late budget
rejection. This does not account for submission snapshots or variable
binding/clear payloads. Recording preparation OOM uses the verified list-local
callback rather than removing the device through device-level reporting.

The existing DDI quota controls add global-UAV-barrier exact-cap and one-byte-short
cases alongside timestamps and failed interval ends. They distinguish list and
device callbacks, retain admitted allowance through Close, suppress subsequent
recording and repeated callbacks, and recover the ledger through reset/retirement.
Four focused fixtures pass in 8.50 seconds (`build-rel\w2-v221-focused.log`).

The native fixture adds a separate open-list global-UAV-barrier phase after
timestamp failure/destruction/recovery. Each bounded loop makes at most 256
recording calls; both deny an actual 2,056-byte node at 4,193,295 charged/pending
bytes, leaving 1,009. Each public Close returns exact E_OUTOFMEMORY with a healthy
device. Neither rejected list is submitted. Each destruction permits reset of
the same allocator and successful new-list recording/close before the upload
holder or other metadata retire.

Additional original-node accounting changes the bounded fixture's alignment:
four closed lists and two signatures fit, with no additional queues. The initial
8,397-slot rebalancing query heap allowed the intended control block and failed
a later 64-byte request instead; the zero-returning raw run in
`build-rel\w2-v221-native-initial.log` is calibration, not acceptance. Rebalancing
to 8,406 slots reaches the real 40-byte control-block denial. Committed evidence
in `build-rel\w2-v221-committed-native-admission.log` requires six distinct phases:

| Phase | Request bytes | Available bytes | Public result |
|---|---:|---:|---|
| Queue worker stack plus fixed metadata | 1,048,752 | 25,029 | E_OUTOFMEMORY/null/no removal |
| Mapped JIT block and tracking | 131,152 | 3,741 | E_OUTOFMEMORY/null/no removal |
| Retained native reflection | 708 | 521 | E_OUTOFMEMORY/null/no removal |
| Actual shared-pointer control block | 40 | 5 | E_OUTOFMEMORY/null/no removal |
| Original timestamp node | 2,056 | 1,009 | Close E_OUTOFMEMORY/no removal |
| Original global-UAV-barrier node | 2,056 | 1,009 | Close E_OUTOFMEMORY/no removal |

All 17 explicit public denial labels and retirement/recovery controls pass.
The required checker demands both recording diagnostics alongside queue stack,
mapped JIT, reflection and control block; the common node diagnostic alone
cannot substitute for either native recording phase.

All 138 selected public compiler, query, timestamp, root, sampler-budget,
indirect, bundle, cube-seam and residency controls pass in 27.06 seconds
(`build-rel\w2-v221-public-regression.log`). All 20 additional owned/reference
direct/compute raw, rect, 12-byte structured and uint/float image UAV-clear
controls pass in 7.40 seconds (`build-rel\w2-v221-public-clears.log`).
Together these are 158 unique public cases, 154 required plus four additional,
not a new complete public-probe sweep. Committed native provenance/commands
return zero with balanced 3/3 shader/shared-pipeline lifetimes and six dispatches.
Actual full `check-feme` at 85fe634fbb0b passes 4,575 expanded cases with
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
769.34 seconds (`build-rel\w2-v221-check-feme.log`, source pin in
`build-rel\w2-v221-full-source.log`), after same-shell FeMe Vulkan preflight.

Profile221 retains bridge23, null product feature level and unchanged
8,136 required / 8,191 registered / 8,157 compiler-name inventory.
Variable root/binding/clear payloads, submission snapshots, compiler bookkeeping
and scratch, decoded images, execution/cache, remaining workers and fence
metadata still need admission. Fence failure mapping, foreign-layout
interoperability/refusal and remaining operation matrices independently block
W2 completion.

#### Profile v220 query command admission and list-local recording failure

Implementation 89cb846a24be reserves `sizeof(RecordedCommand)` before allocating
each original BeginQuery/EndQuery/ResolveQueryData node. An inline first-member
lease stays live through the destructor's retained-query release and destruction
of all later variable owned fields. Admission/allocation failure releases the
temporary query reference without appending a partial node. Submission clones
copy only the base data and do not copy this lease; their separate storage is
explicitly outside this slice.

Lists now save the genuine `D3D12DDI_HRTCOMMANDLIST` provided by creation and
require the SDK's distinct `pfnSetCommandListErrorCb`. Query preparation OOM
sets a sticky list error and reports through that callback, without invoking
the device callback. Later recording is suppressed; failed lists cannot execute
or serve as bundles. Other query validation retains its previous error behavior.
Closing a failed interval list need not turn an unmatched admitted begin into a
second device error. Destruction closes recorder/epoch state even when the
runtime omitted its close DDI after the error.

The three fake-runtime callback setups now supply the typed list-error callback.
Focused controls independently record device and list errors, measure the real
node charge, deny one byte short, retain one admitted node at exact cap, deny
the next node, suppress additional callbacks/appends and recover the ledger.
An interval variant admits BeginQuery before EndQuery runs out of allowance,
then verifies close/reset cleanup. These DDI controls do not assert that the
public runtime permits resetting the failed list.

The native 4 MiB fixture creates an allocator/open list before saturation.
After the existing compiler failures it issues at most 256 timestamp attempts
against the real current query heap. A 2,056-byte node request is denied at
4,193,287 charged/pending bytes, leaving 1,017 bytes. Public `Close` returns
exact `E_OUTOFMEMORY`, `GetDeviceRemovedReason` remains `S_OK`, and the rejected
list is never submitted or signaled as successful work. Destroying it permits
resetting the same allocator, creating a new list, recording one timestamp and
closing successfully before retiring any other holder.

The earlier device-level timestamp injection is preserved as failed historical
evidence; it did not test this command-list-specific protocol. No failure hook,
alternate runtime, host pressure, proprietary-layout guess or acceptance
exception is used here.

The additional held recording objects and changed list private size alter quota
alignment. The first raw native run with the old 8,412-slot rebalancing heap
returned zero but denied reflection twice, not the control block; preserve
`build-rel\w2-v220-native-initial.log` as calibration, not acceptance. Rebalancing
to 8,397 slots reaches the actual 40-byte control-block denial. The aligned
committed native evidence is `build-rel\w2-v220-committed-native-admission.log`:

| Phase | Request bytes | Available bytes | Public result |
|---|---:|---:|---|
| Queue worker stack plus fixed metadata | 1,048,752 | 24,893 | E_OUTOFMEMORY/null/no removal |
| Mapped JIT block and tracking | 131,152 | 3,605 | E_OUTOFMEMORY/null/no removal |
| Retained native reflection | 708 | 385 | E_OUTOFMEMORY/null/no removal |
| Actual shared-pointer control block | 40 | 13 | E_OUTOFMEMORY/null/no removal |
| Original query recording node | 2,056 | 1,017 | Close E_OUTOFMEMORY/no removal |

Five closed lists, one signature and no additional queues fit before the
respective metadata denials. All 16 explicit public quota-denial labels,
including the recording Close, pass along with retirement/recovery. The required
admission checker now demands all five phase diagnostics; unrelated or repeated
earlier OOM cannot stand in for one of them.

Four refined focused fixtures pass in 5.81 seconds
(`build-rel\w2-v220-focused-refined.log`). All 138 selected public compiler,
root, sampler-budget, query, timestamp, indirect, bundle, cube-seam and
owned/reference residency controls pass in 60.80 seconds
(`build-rel\w2-v220-public-regression.log`): 134 required plus four additional.
Committed native provenance and command controls return zero with balanced
3/3 shader and shared-pipeline lifetimes and six dispatches.
Actual full `check-feme` at 89cb846a24be passes 4,575 expanded cases with
1,501 unique physical PASS records, 15 skipped and 10 unsupported in
795.40 seconds (`build-rel\w2-v220-check-feme.log`, source pin in
`build-rel\w2-v220-full-source.log`). The same-shell FeMe Vulkan preflight
passes before the run. This is not a new complete public-probe sweep.

Profile220 retains bridge23, null product feature level and unchanged
8,136 required / 8,191 registered / 8,157 compiler-name inventory.
This accounts for original query nodes only. Other original commands,
bundle/submission copies, variable binding/root snapshots, compiler bookkeeping
and construction scratch, decoded images, execution/cache, remaining workers
and fence-private metadata still need admission. Fence failure mapping,
foreign shared-layout failures and remaining operation matrices independently
prevent W2 completion.

#### Profile v219 queue worker stack admission

Implementation 088714597bf1 extends queue creation's existing clean admission
boundary to each worker's full reserved stack extent. Uncommitted pages remain
charged, so later growth does not require quota rejection during execution.
Checked `ReadProcessMemory` reads of the process executable's DOS/native PE
headers recover reserve and initial-commit settings without dereferencing
unchecked offsets or guessing the linker default. The sizing path checks
page/allocation-granularity rounding and Windows' large-commit rule.
`CreateThread` receives the admitted reservation with
`STACK_SIZE_PARAM_IS_A_RESERVATION`, preserving executable defaults rather than
choosing a smaller stack or changing concurrency. The combined queue/stack
lease is reserved before context, synchronization-object, event or worker
creation, rolls back failed creation, and survives worker exit/join and normal
backend cleanup. Destruction failures retain the existing owner and allowance.
The [Windows stack contract](https://learn.microsoft.com/en-us/windows/win32/procthread/thread-stack-size)
defines these defaults and rounding rules.

The callback fixture independently uses `GetCurrentThreadStackLimits` and
`VirtualQuery` on a temporary default worker to establish a full-stack minimum,
not the production PE reader or a guessed constant. This LLVM executable
specifies 10,000,000 bytes, rounded to 10,027,008; the native harness instead
specifies 1 MiB. Existing guarded private-storage, one-byte-short/exact-cap,
second-object-denial, backend-failure rollback and complete-retirement checks
now include the stack. The scoped instructions record this executable-versus-DLL
distinction.

A separate bounded four-case Windows probe compares actual default and explicit
worker reservations at page/granularity/large-commit boundaries
(`build-rel\w2-v219-stack-rounding.log`). Observed pairs are
65,536/65,536, 1,048,576/1,048,576, 131,072/131,072 and
1,048,576/1,048,576 bytes. The linker rounds the requested 65,537-byte
reserve to 65,540 in the PE header before OS allocation-granularity rounding.
Windows also floors the main thread at 262,144 bytes for the small-stack cases:
main-thread allocation is not a generally valid worker-size oracle.
Fixture correction b38044dd33ed measures an actual default worker; production
sizing did not change.

The 4 MiB native fixture holds an idle queue across bounded public holder
calibration and saturation. The command backing holder is now 2,621,440 bytes;
six lists, one signature and zero additional idle queues fit initially.
After releasing the descriptor window, another actual 1,048,752-byte
queue/stack request is denied with 4,169,171 bytes charged, leaving 25,133.
The measured 176-byte fixed queue metadata would fit, so this is not merely
the old metadata denial. Public creation returns E_OUTOFMEMORY, null output
and no removal. The real 131,152-byte mapped-JIT request then denies with
3,845 available. Query alignments of 8,418 and 8,412 retain the real
708/40-byte reflection/control-block denials with 625/13 available.
Retiring the held queue and metadata/query holders permits queue, compiler,
list and signature recovery without releasing the upload holder.
All fifteen explicit public quota-denial labels are clean. The required gate
now demands the stack marker and all three existing compiler-phase markers.
These byte observations are not production constants.

Validation:

- All four compiler/output-checker controls pass in 6.84 seconds
  (`build-rel\w2-v219-focused.log`).
- All 136 selected public regressions pass in 34.21 seconds, including all
  132 selected required gates plus four additional controls
  (`build-rel\w2-v219-public-regression.log`). Both additional owned/reference
  budgeted-residency gates pass in 0.69 seconds
  (`build-rel\w2-v219-budgeted-residency.log`).
- Actual `check-feme` at b38044dd33ed passes 4,575 expanded cases with
  1,501 unique physical PASS records, 15 skipped and 10 unsupported in
  825.71 seconds (`build-rel\w2-v219-check-feme.log`), after same-shell
  FeMe CPU Vulkan Device preflight (`build-rel\w2-v219-vulkan-preflight.log`).
- Committed-source default/`--commands` native probes verify b38044dd33ed,
  zero source/device/resource/removal gates, balanced 3/3 shader/pipeline
  lifetimes and six dispatches (`build-rel\w2-v219-native-{provenance,commands}.log`).
  Detailed four-phase denial/recovery evidence is in
  `build-rel\w2-v219-committed-native-admission.log`. Matching main/package
  compiler DLL SHA256 is
  `956cd0d360c0556ea8061ea2209ade27dc1ce4d7560af7a8bc1ab9618979f535`.
- Profile219 preserves bridge23, W2-in-progress and null product feature level.
  The inventory remains 8,136 required gates, 8,191 registrations and
  8,157 compiler-prefix names.

The initial native alignment left too much room after the new stack charge
replaced several small idle-queue metadata charges, and its intended reflection
denial succeeded. That failed calibration is retained in
`build-rel\w2-v219-native-initial.log`, not passing acceptance. Correct alignment
is in `build-rel\w2-v219-native-aligned.log` and the committed-source run.
This changes accounting, not the selected cap or stock-runtime/KMD residency
semantics; no system pressure is induced.

The first full run at 088714597bf1 passes 4,575 expanded cases with
1,501 physical PASS records, 15 skipped and 10 unsupported in 821.37 seconds
(`build-rel\w2-v219-check-feme-initial-fixture.log`). That host-specific pass
does not validate the main-thread size oracle for small-stack executables.
Its log and source pin are preserved separately from the corrected-fixture run.

Queue worker reservations do not account for unrelated application/compiler
threads or all worker infrastructure. Other LLVM/ORC bookkeeping, compiler
construction scratch, dynamic recording/submission, decoded images,
execution/cache and fence metadata still need admission. Fence failure mapping,
foreign legacy texture interoperability/refusal and the remaining operation
matrices independently prevent W2 closure; no exception or capability
relaxation is introduced.

#### Profile v218 allocation-time JIT mapped-storage admission

LLVM prerequisite 5ffe80c0f906 changes null RuntimeDyld code/data/common-symbol
allocations from fatal termination to the existing load-error path. A null
ORC RuntimeDyld memory-manager factory now fails materialization instead of
dereferencing null. Isolated, bounded ELF YAML fixtures reproduce the original
code/common fatal exits and factory access violation, without exhausting memory
or executing foreign code. All four new failure/reload controls pass; the four
existing x86-dependent tests skip on ARM64. The first post-fix assertion failure
was a trailing-newline comparison in the fixture, corrected by trimming the
message; that failed log is preserved separately.

FeMe implementation ef974da8c52d adds an optional COFF memory-manager factory
to CPU stage creation. It preserves RuntimeDyld's existing COFF flags and leaves
default linker selection unchanged for other clients; non-COFF overrides return
an explicit error. LLJIT construction errors propagate rather than using
`cantFail`. WARP precharges fixed section-manager/mapper storage through
bridge23, then admits each mapped code/read-only/writable extent plus its
tracking node before allocation. Checked rounding uses Windows allocation
granularity, not just page size. All charges include the UMD lease token.
The section manager retires before its mapper/lease owner. Actual OS release
precedes mapped/tracking allowance return; cleanup errors are diagnosed and
retain their charges. Shared state preserves the original quota HRESULT through
LLVM materialization failure.

DXBC compute/vertex and DXIL callback fixtures trace actual reservation starts
instead of assuming a fixed sequence. Every new manager/mapping and final
reflection/control-block reservation is denied one byte short, with null output
and complete rollback. Publication succeeds at the exact total cap. Releasing
the public shader returns exactly its wrapper charge while two pipelines retain
the JIT, and final-owner retirement returns the remaining allowance. Existing
full-ledger allocation-free retain versus denied new creation remains.

The native 4 MiB fixture now accounts for startup JIT storage: its baseline is
211,051 bytes, 205,248 more than the earlier uncharged-JIT baseline. Two bounded
public buffer-holder calibrations use at most 23 create/retire probes each,
without private-ledger reads. KMD backing rounds to 64 KiB, so the largest
successful buffer gives a residual band, not an exact slack measurement.
The root holder is 3,866,624 bytes; the separate shared-static-registry holder
uses three granules less than the baseline maximum. Command calibration uses
zero requested slack and admits a 3,670,016-byte holder. A 128-descriptor metadata
window and separate 256 KiB upload code window establish three distinct phases:

- The real 131,152-byte mapped-block request is denied at 4,190,811 charged
  bytes, leaving 3,493.
- After code-window retirement, an 8,396-slot query holder reaches the real
  708-byte reflection request at 4,193,679 charged bytes, leaving 625.
- Replacing that holder with 8,390 slots releases 96 bytes and reaches the
  actual 40-byte control-block request at 4,194,291 charged bytes, leaving 13.

All three public PSO calls return E_OUTOFMEMORY/null/no removal. Retiring command
metadata and the query holder permits compiler/list/signature/queue recovery
with the upload holder unchanged. Six lists, one signature and three idle queues
are admitted initially; all fourteen explicit public quota-denial labels are
clean. Internal diagnostics and calibration denials are not additional public
acceptance cases. The required gate demands all three phase markers.

Validation:

- All four compiler/output-checker fixtures pass in 6.37 seconds
  (`build-rel\w2-v218-focused.log`); both selected CPU controls pass
  (`build-rel\w2-v218-jit-cpu-final.log`).
- The four new LLVM controls pass, with four existing x86-only skips
  (`build-rel\w2-v218-rtdyld-allocation-after.log`). Bounded baseline failures
  are in `build-rel\w2-v218-rtdyld-{code,common,factory}-before.log`;
  the initial assertion mismatch is
  `build-rel\w2-v218-rtdyld-after-message-whitespace-failed.log`.
- All 136 selected public regressions pass in 44.10 seconds, including all
  132 selected required gates plus four additional controls
  (`build-rel\w2-v218-public-regression.log`).
- Actual `check-feme` at ef974da8c52d passes 4,575 expanded cases with
  1,501 unique physical PASS records, 15 skipped and 10 unsupported in
  836.48 seconds (`build-rel\w2-v218-check-feme.log`), after the same-shell
  FeMe CPU Vulkan Device preflight (`build-rel\w2-v218-vulkan-preflight.log`).
- Committed-source default/`--commands` native probes verify ef974da8c52d,
  zero source/device/resource/removal gates, balanced 3/3 shader/pipeline
  lifetimes and six dispatches (`build-rel\w2-v218-native-{provenance,commands}.log`).
  Detailed three-phase denials/recovery are in
  `build-rel\w2-v218-committed-native-admission.log`. Matching main/package
  compiler DLL SHA256 is
  `889e1979c570f66d9bb4065ae506fda2eef8908a7cefd354d83513dc32cfe460`.
- The inventory remains 8,136 required gates, 8,191 registrations and
  8,157 compiler-prefix names; profile218 retains bridge23, W2-in-progress
  and null product feature level.

The first FeMe build exposed Windows `max` macro pollution and a missing
`<algorithm>` include; explicit target-local `NOMINMAX`/`WIN32_LEAN_AND_MEAN`
and the include fix them without weakening `/W4 /WX`
(`build-rel\w2-v218-jit-initial-build.log`). Earlier native calibrations are
preserved in `build-rel\w2-v218-native-{initial,rebased,window}.log`: the old
holder no longer fit accounted startup JIT, then the shared-static-registry
holder left too much room, then the intended late PSO denial succeeded.
None is passing acceptance. Correct detailed calibration is retained in
`build-rel\w2-v218-native-aligned.log` and the committed-source run above.

This slice pre-admits real mapped payload, not all compiler peak memory.
Heap-grown section-manager vectors, other LLVM/ORC bookkeeping, debug-plugin
storage and frontend/raising/requirement/reflection/control-block construction
scratch remain unaccounted. Dynamic recording/submission, decoded images,
execution/cache, worker stacks and fence admission also remain open. Foreign
layout/refusal and remaining admitted-operation matrices still prevent W2
closure. No pressure experiment, new exception, linker-policy switch or
feature-level change is made.

#### Profile v217 retained CPU shared-pointer control-block admission

Implementation 8bf32d44e4d4 extends bridge23 retained admission to CPU stage
shared-pointer control blocks. A standard-conforming rebound allocator records
its actual requested byte extent with checked arithmetic. Its allocator copies
own an intrusive accounting node, independently admitted before CPU compilation.
The node's final lease admits control-block bytes before shader publication.
Copies retain both leases through allocator retirement, including extended
control-block lifetime, without retaining a shader or shared pointer cyclically.
No standard-library private type or fixed control-block-size estimate is used.
The existing stage/reflection destruction order and allocation-free compute
retains remain unchanged.

DXBC compute/vertex and DXIL callback fixtures now trace five reservations:
shared/fixed stage storage, compiler wrapper, accounting node, retained
reflection and actual control-block bytes. They require null output and complete
rollback with each final reservation one byte short, then successful publication
at the exact total cap. Candidate destruction returns its full allowance while
the original shader remains unchanged. Existing shader-first/two-pipeline,
full-ledger allocation-free retain versus denied new creation, and final-owner
recovery controls remain.

The bounded 4 MiB native control retains the six-range application DXBC shader
and 91-descriptor window. A nine-slot timestamp holder aligns a real 708-byte
reflection request with 4,193,687 charged/pending bytes, leaving 617.
After that clean public failure, replacing nine slots with three releases
96 bytes: reflection admission succeeds and the actual 40-byte control-block
request is denied with 4,194,299 charged/pending bytes, leaving five.
The measured 40 bytes include the UMD lease token; production records allocator
bytes rather than hardcoding this ARM64 observation.
Both public PSO calls return E_OUTOFMEMORY, null output and no removal.
Retiring metadata permits compiler, list, signature and queue recovery with
the upload holder unchanged. Eleven lists, zero signatures and two idle queues
are admitted initially; all thirteen public quota denials are clean.

The required gate demands both reflection and control-block diagnostics.
`CheckProbeOutput.py` accepts repeated required markers and rejects any missing
marker while preserving child failures. Its portable regression adds all-present
and partial-output controls. The initial eight-to-three-slot calibration denied
reflection twice; the strengthened gate rejected it. That log remains
`build-rel\w2-v217-native-admission-initial.log`, not passing acceptance.

Validation:

- All four compiler/output-checker fixtures pass in 6.75 seconds
  (`build-rel\w2-v217-focused.log`).
- Actual `check-feme` at 8bf32d44e4d4 passes 4,574 expanded cases with
  1,501 unique physical PASS records, 15 skipped and 10 unsupported in
  599.55 seconds (`build-rel\w2-v217-check-feme.log`), after the same-shell
  FeMe CPU Vulkan Device preflight (`build-rel\w2-v217-vulkan-preflight.log`).
- All 136 selected public regressions pass in 41.76 seconds, including all
  132 selected required gates plus four additional controls
  (`build-rel\w2-v217-public-regression.log`).
- Committed-source default/`--commands` native probes verify 8bf32d44e4d4,
  zero source/device/resource/removal gates, balanced 3/3 shader/pipeline
  lifetimes and six dispatches
  (`build-rel\w2-v217-native-{provenance,commands}.log`).
  Detailed both-phase denials/recovery are in
  `build-rel\w2-v217-committed-native-admission.log`.
  Matching main/package compiler DLL SHA256 is
  `c8a9af4613f119c7d84d191a2cf672af8845067e108e896220478571196da09e`.
- The capability inventory remains 8,136 required gates, 8,191 registrations
  and 8,157 compiler-prefix names; profile217 retains bridge23,
  W2-in-progress and null product feature level.

The first full-suite launch never started CMake: its PATH was available only
inside the earlier VS setup process. That failure is preserved in
`build-rel\w2-v217-check-feme-cmake-launch-failed.log`. Running the full target
inside the same `cmd.exe` process as `vcvarsall` fixes the launch; the scoped
instructions now record this requirement. It is not a test failure or passing run.

Construction of the control block still precedes its final admission and is
compilation scratch until then. This is retained-storage admission, not a
compiler peak-memory bound. LLVM/JIT/code, other compilation construction
scratch, dynamic recording/submission, decoded images, execution/cache, worker
stacks and fence admission remain unaccounted. Foreign layout/refusal and the
remaining admitted-operation matrices still prevent W2 closure; no new
exception, feature-level change or shared-host pressure experiment is made.

#### Profile v216 retained CPU stage and reflection admission

Implementation d7f29c97e33f extends the existing bridge23 leases without a new
export or compiler ABI revision. Fixed CPU compiled-stage storage is charged
before entering CPU compilation. A separate lease admits retained entry-name,
static-index, bound-range and signature capacities, plus any reference mutex,
after compilation and before transferring the stage to its shared owner.
Inline/SSO capacity remains a conservative allowance. Shared-owner destruction
retires the stage and reflection before either lease; compute retention still
only increments references.

The callback controls trace the post-compilation reservation. A second compile
gets one byte less than the first shader's total charge, reaches reflection
admission, returns E_OUTOFMEMORY/null and rolls back every earlier reservation
without changing the original shader's charge. Existing two-pipeline sharing,
shader-first retirement, full-ledger allocation-free retain versus denied new
creation, and final-reference recovery remain covered in DXBC and DXIL.

The required 4 MiB native fixture compiles an application SM5.1 DXBC shader
with 128 SRVs, four additional register spaces and one UAV across six finite
ranges. The runtime supplies 1,553-word DXIL to the shader DDI. A bounded
91-descriptor window and retained eight-slot timestamp heap align the residual
queue-sized allowance: the real post-compilation reflection request is 708 bytes,
with charged/pending storage 4,193,607 of 4,194,304 bytes, leaving 697.
Public compute PSO creation returns E_OUTOFMEMORY, null output and no removal.
Retiring metadata permits compilation with the upload holder unchanged.
The ARM64 run admits 11 lists, zero signatures and four idle queues.
All twelve public quota denials remain clean; zero initial signature admission
is valid because later successful creation still proves recovery.

The required public gate runs the native probe through `CheckProbeOutput.py`.
It preserves the child's failure and output and additionally requires the
reflection-phase diagnostic. An earlier captured-binding OOM or later wrapper
OOM cannot stand in for the new boundary. Focused controls cover matching output,
missing output and a failing child with otherwise matching output.

Validation:

- All four DXBC compute/vertex, DXIL and output-checker fixtures pass in
  4.33 seconds (`build-rel\w2-v216-focused.log`).
- Actual `check-feme` at d7f29c97e33f passes all 4,574 expanded cases with
  1,501 unique physical PASS records, 15 skipped and 10 unsupported in
  648.82 seconds (`build-rel\w2-v216-check-feme.log`), after the same-shell
  FeMe CPU Vulkan Device preflight (`build-rel\w2-v216-vulkan-preflight.log`).
  The new portable output-checker regression adds one physical/expanded case.
- All 136 selected public regressions at d7f29c97e33f pass in 60.82 seconds,
  including all 132 selected required gates plus four additional controls
  (`build-rel\w2-v216-public-regression.log`).
- The exact phase-enforcing gate passes in 2.62 seconds
  (`build-rel\w2-v216-phase-gate.log`). Detailed actual denial and recovery
  are in `build-rel\w2-v216-committed-native-admission.log`.
- Default and `--commands` native probes verify source d7f29c97e33f, zero
  source/device/resource/removal gates, balanced 3/3 shader/pipeline lifetimes
  and six dispatches (`build-rel\w2-v216-native-{provenance,commands}.log`).
  Matching main/package compiler DLL SHA256 is
  `2615e557c7a8e074aee8d91f98dcc8e848877e2ca0d161d6c8541ae47b7f46aa`.
- Exact PASS names preserve 8,136 required/8,191 registered/8,157 compiler-prefix
  names, profile216, bridge23, W2-in-progress and null product feature level.

Preserved calibration logs are not reflection-admission acceptance.
The initial descriptor window rejected captured bindings; another reached a
later wrapper. The first 136-control run passed 135 but failed the Python
wrapper launch: the interpreter found inside `feme_initialize_probe_tests`
was function-local. Resolving Python in the compiler-profile scope fixes it;
the original failed log remains
`build-rel\w2-v216-public-regression-python-scope-failed.log`.
An empty selector run and an invalid source-string assertion are not passing
evidence either: memory-admission mode omits the revision banner, so its source
is established by the paired default probe and matching DLLs.

CPU shared-pointer control blocks, LLVM/JIT/code and compilation scratch,
including reflection construction before its retained lease, remain unaccounted.
Dynamic recording/submission, decoded images, execution/cache storage, worker
stacks, fence admission, foreign layouts/refusal and remaining operation matrices
still block W2. This does not bound compilation peak memory or authorize a new
refusal exception. No pressure experiment or feature-level change.

#### Profile v215 shared compiler metadata admission

Implementation c54aabd99659 adds bridge23 optional retained-storage callbacks.
Native shader creation supplies the process-wide UMD ledger; pure compiler
clients may omit them. The compiler copies the callback table, whose functions
and context must outlive derived owners. Lease-token allocation and deletion
stay in the UMD, avoiding cross-CRT deletion between the Debug UMD and release
compiler DLL.

Shader-private storage is charged before compilation. Compiler shader/compute/
vertex wrappers and shared captured binding metadata reserve before publication.
Vector and function-name capacities conservatively include inline/SSO storage.
Intrusive shared ownership retains the metadata charge after shader destruction
until the final derived owner retires. Compute retains only increment references:
recording, dispatch capture and submission copying do not allocate another
compiler wrapper or request new allowance.

Exact-cap and one-byte-short controls check rollback, two-pipeline sharing,
shader-first retirement and final-reference recovery. At a full ledger, retaining
an existing compute wrapper succeeds without changing its charge while creating
a new wrapper returns E_OUTOFMEMORY and null output. The generic callback helper
uses the error callback's result for void shader creation, rather than expecting
an HRESULT-returning creation callback.

The existing required 4 MiB public fixture precreates its root and application
DXBC bytecode plus a one-slot descriptor-heap admission window. After bounded
list/signature/idle-queue saturation, retiring that window admits the shader's
private storage but not an actual 800-byte compiler lease: charged/pending
storage is 4,194,060 bytes of a 4,194,304-byte cap, leaving 244 bytes.
Public compute PSO creation returns E_OUTOFMEMORY, null output and no removal.
The runtime supplies DXIL program tokens to this shader DDI. Retiring metadata
permits successful compilation while the upload holder remains unchanged.
All twelve public quota denials remain clean. The actual ARM64 saturation
admits 16 lists, one signature and two idle queues. Signature/queue controls
allow their residual gap to be exhausted immediately; successful creation
after retirement still proves recovery. No system pressure is induced.

Validation:

- The final DXBC compute/vertex callback pair passes in 3.12 seconds
  (`build-rel\w2-v215-ddi-shortfall.log`).
- The initial full run at c54aabd99659 passes 4,572 expanded cases but fails
  `warp-compiler-dxil.hlsl` in 621.81 seconds: the new lease fixture incorrectly
  sends DXIL to the raw DXBC compiler. This is not passing full-suite evidence
  (`build-rel\w2-v215-check-feme-initial-failed.log`). Fixture-only correction
  c0440fe5d45b selects the compiler from the program's shader-model version.
  All three DXBC compute/vertex and DXIL fixtures then pass together in
  6.30 seconds (`build-rel\w2-v215-ddi-dxil.log`).
- Actual `check-feme` at c0440fe5d45b passes all 4,573 expanded cases with
  1,500 unique physical PASS records, 15 skipped and 10 unsupported in
  626.10 seconds (`build-rel\w2-v215-check-feme.log`), after the same-shell
  FeMe CPU Vulkan Device preflight
  (`build-rel\w2-v215-vulkan-preflight-final.log`).
- All 136 selected public regressions pass in 39.98 seconds, including all
  132 selected required gates plus four existing additional controls
  (`build-rel\w2-v215-public-regression.log`).
- Native default source/device/resource/removal gates and `--commands` pass
  at c54aabd99659, with balanced 3/3 shader and pipeline lifetimes and six
  dispatches (`build-rel\w2-v215-native-{provenance,commands}.log`).
  Matching main/package compiler DLL SHA256 is
  `d6386f2a12b5fe14adc0d73bf70d2842193b7a8bb3280bafa8e76ee9ee3b7d33`.
- Exact public PASS names and unchanged 8,136 required/8,191 registered/
  8,157 compiler-prefix names are checked in
  `build-rel\w2-v215-evidence-audit.log`. The real compiler lease denial,
  twelve public failures and recovery are retained in
  `build-rel\w2-v215-native-admission-detail.log`.

Parsing, raising and requirement extraction still precede retained metadata
admission and remain unaccounted compilation scratch. CPU stages/control blocks,
backend reflection, LLVM/JIT/code, execution/cache workspace, dynamic recording/
submission, decoded images, worker stacks and fence-private admission remain
open. These leases do not bound compilation peak memory. Independent foreign
sharing/refusal and the remaining admitted-operation matrices still block W2.
There is no new capability, registration, product feature level or acceptance
exception. Later metadata-only provenance rebuilds do not relabel full-suite
evidence or repair its initial failed fixture run.

#### Profile v214 fixed queue and command-signature admission

Implementation c686afc3fbbd extends the selected process-wide cap to queue and
indirect-command-signature private objects. Reservations precede publication;
queue admission also precedes context, monitored-fence and worker creation.
Private sizes include their reservation fields. A backend failure after context
and one monitored fence creation returns the pending private charge completely.

Shared callback controls cover exact-cap creation, another-object denial,
guarded private output and ledger recovery. The existing required 4 MiB native
fixture bounds attempts to 32 lists, 16 signatures and eight idle queues.
The ARM64 fixture actually admits 17 lists, two signatures and two idle queues,
then requires exact E_OUTOFMEMORY, null output and no device removal for each
class. Retiring these objects permits all three creations again while the
upload holder remains unchanged. Signature and queue charges are 1,336 and
176 bytes. All eleven public denial checks, including the two existing backing
denials around eviction, remain clean. No work is submitted by these queues.

Validation:

- Both compute/vertex callback fixtures pass in 2.89 seconds
  (`build-rel\w2-v214-ddi.log`).
- All 136 selected public regressions pass in 42.96 seconds, including all
  132 selected required gates plus four existing additional controls
  (`build-rel\w2-v214-public-regression.log`).
- Actual `check-feme` at c686afc3fbbd passes 4,573 expanded cases with 1,500
  unique physical PASS records, 15 skipped and 10 unsupported in 639.35 seconds
  (`build-rel\w2-v214-check-feme.log`), after the same-shell FeMe CPU Vulkan
  Device preflight (`build-rel\w2-v214-vulkan-preflight.log`).
- Native source/device/resource/provenance and removal gates return zero at
  c686afc3fbbd (`build-rel\w2-v214-native-provenance.log`); exact public denials
  and object counts are in `build-rel\w2-v214-native-admission-detail.log`.
  Matching main/package compiler DLL SHA256 is
  `8fee73e590f96386579307a111a93053bf608edf71c8faa09ecb820c62b60898`.
- The exact PASS-name audit verifies all selected required gates and unchanged
  8,136 unique required/8,191 registered/8,157 compiler-prefix names
  (`build-rel\w2-v214-evidence-audit.log`). W2 remains in progress with null
  product feature level; the existing admission registration is strengthened.

Two bounded fence experiments exposed a different runtime failure boundary,
not passing admission. Returning genuine process-budget E_OUTOFMEMORY from
`pfnCreateFence` produced public `CreateFence` device removal
(`build-rel\w2-v214-public-admission.log`). Moving a temporary reservation into
fence sizing, returning zero and reporting E_OUTOFMEMORY also returned public
0x887a0005 with removal reason 0x887a0020. The confirmed sizing-time refusal is
in `build-rel\w2-v214-fence-sizing-confirm.log`. Both used the same 4 MiB
fixture, not system pressure. All fence charges and sizing instrumentation
were removed; the production fence implementation matches 7cc77d6988b4 exactly.
Microsoft's [creation](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_createfence)
and [sizing](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_calcprivatefencesize)
documentation gives the signatures, not a clean public quota-refusal protocol.
Do not fabricate private sizes, silently exclude fence metadata or authorize a
new removal exception.

A separate bounded diagnostic tests the previously unverified void shader
callback. It enables injection only immediately before an application's DXBC
compute PSO creation, after successful device and root creation. Reporting
E_OUTOFMEMORY from `createShader` returns public PSO E_OUTOFMEMORY, null output
and removal reason S_OK (`build-rel\w2-v214-shader-oom-diagnostic.log`).
The failed probe/provenance gate is expected diagnostic evidence, not a passing
execution test or actual compiler memory accounting. No other shader/stage
path is inferred. All injection/environment hooks were removed; production
files again match c686afc3fbbd, and `--commands` passes with balanced 3/3 shader
and pipeline lifetimes, six dispatches and zero provenance/cleanup errors
(`build-rel\w2-v214-restored-commands.log`).

Compiler/JIT payload, dynamic recording/submission, decoded images,
execution/cache storage, worker stacks and fence-private admission remain open,
as do foreign sharing/refusal and the remaining admitted-operation matrices.
Later metadata-only provenance rebuilds do not relabel this full-suite evidence.
No shared-host pressure, guessed layout, fake OOM or new acceptance exception.

#### Profile v213 fixed pipeline and command metadata admission

Implementation 0e935197fec3 extends the selected process-wide cap to pipeline
private objects, command pools, recorders and command-list private objects.
Each HRESULT-returning creation callback reserves before publishing storage.
Pipeline duplicate-handle validation precedes admission. Pool-private and
allocator-epoch reservations are separate: an epoch remains charged until
its final pool/recorder/list reference retires, not just allocator destruction.

The shared callback admission helper preserves the existing root tests and
adds exact-cap creation, another-object denial, guarded private-byte checks
and complete ledger recovery for compute/vertex pipelines and command objects.
Pool tests additionally leave enough space for private storage but not an
epoch, checking rollback of that first reservation. A closed-list lifecycle
destroys its pool, then recorder, then list and checks exact remaining private
and epoch charges at each step.

The existing required 4 MiB native fixture adds closed-list admission denial
and retirement recovery while a bounded upload allocation leaves 64 KiB for
metadata. At most 32 small creations are attempted, without recording,
submission or system pressure. The real list-private request is 3,512 bytes;
the rejected public call returns E_OUTOFMEMORY, a null output and no removal.
After releasing admitted lists, creation succeeds again with the same holder.
All nine existing/new public denial checks remain clean.

Validation:

- Both compute/vertex callback fixtures pass in 2.50 seconds
  (`build-rel\w2-v213-ddi.log`), including exact-cap/rollback and retained-epoch
  assertions.
- All 136 selected public pipeline/command/query/indirect/bundle/root/seam
  regressions pass in 19.50 seconds (`build-rel\w2-v213-public-regression.log`).
  Every 132 selected required gates has a PASS record; the other four are
  existing additional controls. This is not a full public sweep.
- Actual `check-feme` at 0e935197fec3 passes 4,573 expanded cases with 1,500
  unique physical PASS records, 15 skipped and 10 unsupported in 624.14 seconds
  (`build-rel\w2-v213-check-feme.log`). The same-shell preflight verifies
  FeMe CPU Vulkan Device (`build-rel\w2-v213-vulkan-preflight.log`).
- Refreshed native source/device/resource/provenance and removal gates return
  zero at 0e935197fec3 (`build-rel\w2-v213-native-provenance.log`); detailed
  admission evidence is in `build-rel\w2-v213-native-admission-detail.log`.
  Matching main/package compiler DLL SHA256 is
  `b36f2104082afd1d8da64e4ead05c82331d2c6f85d95416e6810f56182bc10a1`.
- The audit verifies the unchanged 8,136 unique required gates, 8,191
  registrations and 8,157 compiler-prefix names
  (`build-rel\w2-v213-evidence-audit.log`). The existing admission gate is
  strengthened; product feature level remains null and W2 remains in progress.

This slice does not charge compiled shader/pipeline/JIT payload, dynamic
root snapshots, recorded commands, copied submissions, decoded images or
execution/cache workspace. Queue/fence/command-signature private metadata
also remains outside it. Shader compilation currently runs in the void
shader-creation callback before pipeline acquisition; its public failure
mapping needs independent verification or a tested earlier/deferred boundary.
The timestamp recording experiment does not establish shader-creation
failure behavior, and a later pipeline-private reservation cannot
retrospectively admit compilation.

These remaining admission requirements, foreign layout interoperability or
verified public clean refusal, and the other admitted-operation matrices still
prevent W2 closure. No pressure test, guessed foreign layout, unsupported-operation
OOM or new removal exception is introduced. Later documentation-only provenance
rebuilds do not relabel this full-suite evidence from 0e935197fec3.

#### Profile v212 native cube edges and corners

Implementation c869a3787bf0 adds 32 required original-DXIL RGBA32 FLOAT
cube/cube-array controls: owned/reference, static/dynamic samplers,
typed/typeless resources and ordinary/ordered execution. Twelve edge directions
use a nonzero third component to expose adjacent-face orientation; eight corner
directions require three-face averages. Point controls bias one major axis to
avoid face-selection ties. Each thread samples one direction once rather than
adding opposite faces whose errors could cancel.

The scalar oracle uses literal selected-mip face/texel coordinates, independent
of production projection/remapping helpers. Eighty threads cover both visible
cubes after First2DArrayFace6, selected mip1 and exact logical dimensions.
Ordinary controls exercise replay and resource0 null replacement; ordered
variants preserve held-list/allocator/CPU-heap teardown. Existing post-record
view updates and dynamic sampler copies remain active. Output seeding reserves
the actual 512-byte-aligned result size instead of assuming 512 bytes, preserving
old fixture offsets while accommodating the larger guarded result.

Linear corners allow two FP32 result ULPs above the existing 1e-6 numeric floor
because three-face averages round at intermediate float steps. Point/null and
edge numeric checks, dimensions and byte guards keep their existing tolerances.
The initial run's corner failures were a misplaced harness allowance, not a
production sampling defect; that failed log is preserved at
`build-rel\w2-v212-cube-seams-initial.log`. Correcting the test placement required
no runtime change.

Validation:

- All 776 selected required new/existing cube controls pass in 152.38 seconds
  (`build-rel\w2-v212-cube-regression.log`), including all 32 added gates.
  This initial sweep used the unchanged production compiler runtime from
  d36d450db3c6 with the new probe/fixtures; it is not a full public sweep.
- After rebuilding the compiler at c869a3787bf0, all 32 added required controls
  pass again in 13.29 seconds (`build-rel\w2-v212-cube-seams-c869.log`).
  Required and PASS-name sets match exactly.
- Actual `check-feme` at c869a3787bf0 passes 4,573 expanded cases with 1,500
  unique physical PASS records, 15 skipped and 10 unsupported in 615.26 seconds
  (`build-rel\w2-v212-check-feme.log`). The same-shell Vulkan preflight verifies
  FeMe CPU Vulkan Device (`build-rel\w2-v212-vulkan-preflight.log`).
- The expanded sampler translation fixture independently passes in 37.86 seconds
  (`build-rel\w2-v212-sampler-translation.log`).
- Native source/device/resource/provenance and removal checks return zero at
  c869a3787bf0 (`build-rel\w2-v212-native-provenance.log`). Main/package compiler
  DLL SHA256 matches:
  `f45bd1e18a2509c8b814ff1336ba4ff608a0b3ea3cbf1a64e0217b5b12a6ba46`.
- The inventory audit verifies 8,136 unique required gates, 8,191 registrations
  and 8,157 compiler-prefix names; all 32 seam registrations are required
  (`build-rel\w2-v212-evidence-audit.log`). The in-progress profile and null
  product feature level remain unchanged.

This closes a bounded native RGBA32 FLOAT cube edge/corner acceptance slice,
not the complete sampling matrix. No production sampler algorithm, decoder,
feature advertisement or resource admission changes. Other admitted
format/filter/address/comparison/anisotropy combinations remain open, as do
foreign texture interoperability or verified clean refusal, complete
compiler/execution/cache/retained-command residency admission and the other
W2 binding/descriptor/synchronization gates. No pressure testing, guessed
foreign layout or new removal exception is introduced. W2 remains incomplete.
Subsequent documentation-only provenance rebuilds do not relabel the full-suite
evidence pinned to c869a3787bf0.

#### Profile v211 retained root-signature admission

Implementation ac76bc11de96 extends process-wide accounting to the root's
private object, retained range/static-sampler arrays and serialized copy.
Serialization input arrays have separate short-lived reservations. The
device's shared static-sampler registry is charged before allocation and
keeps its charge until its final retaining root retires. Failed creation
rolls back before root publication, including serialization-copy or registry
admission failure.

The compiler/DDI fixture measures an empty root's full retained charge, tests
creation at that exact cap, and denies a second root without changing its
private bytes. Separate private-object and serialized-copy denial controls
leave guarded private storage, the error callback and the initial ledger
unchanged. These exercise actual reservations, not large physical allocations.

The existing required 4 MiB native admission control adds two clean denials
for eight total: root/static-registry storage and a buffer while another root
still retains the registry. Two differently bound roots share one registry
under a cap that cannot accommodate two registry charges. Releasing the first
root does not return the registry allowance; releasing the last restores
successful buffer creation. Each denial requires exact E_OUTOFMEMORY, null
output and no removal.

Validation at production ac76bc11de96:

- Actual `check-feme`: 4,573 expanded passes, 1,500 unique physical PASS records,
  15 skipped and 10 unsupported in 605.61 seconds, with a verified FeMe Vulkan
  preflight.
- All 16 selected required public root/static-sampler controls pass in
  22.92 seconds: budget 1.0/1.1, compute-root validation, ordinary/large static
  views with ordered variants, and both memory-admission gates. PASS names
  exactly match the saved registration selection. This is not a full public
  sweep.
- Compiler/DDI smoke passes in 3.09 seconds; production native admission
  revalidation after the diagnostic experiments passes both gates in
  0.68 seconds.
- The standalone noncompiler `feme-warp-table-tests` contract passes with
  assertions and sccache, no PCH, embedded debug information and an isolated
  `/wd4100` allowance for four pre-existing unused parameters in the
  noncompiler `readSharedTextureLayout` fallback. Production compiler and
  native package builds retain their normal warning settings.
- Profile211 retains 8,104 unique required gates, 8,159 registrations and
  8,125 compiler-prefix names. The in-progress profile and null product
  feature level are unchanged.
- Restored production provenance reports source ac76bc11de96,
  source/device/resource gate zero and removal zero, with main/package compiler
  DLL SHA256
  `86477b454fdcaaedecda2c8035d7c82baa39f1785a6b884b49b74026320ffa1d`.

Two separate bounded, temporary diagnostics clarify the remaining constraints;
neither is an acceptance pass or a production behavior change:

- A stock-to-owned mip import retained nonzero private-size answers and
  reached the real open callback returning `DXGI_ERROR_UNSUPPORTED`.
  Public import still returned `DXGI_ERROR_DEVICE_REMOVED` (`0x887a0005`).
  This does not provide the required unsupported-layout refusal contract.
- Injecting E_OUTOFMEMORY for a valid timestamp recording through its existing
  device error callback left `Close` successful but reported
  `DXGI_ERROR_DRIVER_INTERNAL_ERROR` (`0x887a0020`) as the removal reason.
  The next public creation returned `DXGI_ERROR_DEVICE_REMOVED`. Recording
  budget exhaustion cannot be converted to clean `Close` failure by simply
  reporting that error.

Both experiments were removed, production sources checked against the
implementation commit and native binaries rebuilt. Diagnostic strings are
absent from the production shim and harness. The experiments did not induce
system pressure, infer a foreign layout, substitute unsupported-operation
out-of-memory or add a device-removal acceptance exception.

Logs: `build-rel\w2-v211-{ddi,native-admission,restored-native-admission,baseline-tables,check-feme,main-audit,public-root-regressions,registration-audit,clean-provenance,vulkan-preflight}.log`.
Diagnostic-only logs are
`build-rel\w2-v211-unsupported-import-experiment.log` and
`build-rel\w2-v211-recording-oom-experiment.log`.

Complete decoded-image/compiler/execution/cache and retained command/pipeline/
submission admission still needs a pre-admitted strategy. A verified legacy
foreign-layout contract or independently demonstrated clean public refusal
also remains necessary; Microsoft's current
[open-callback reference](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_openheapandresource_0043)
documents successful return, not a clean unsupported-layout failure protocol. Other
admitted-operation acceptance matrices remain open. No W2 closure is claimed.

#### Profile v210 bounded backing and metadata admission

Implementation 2c3c0fff4210 begins the conservative admission contract selected
on 2026-12-07. The UMD initializes the policy once before device storage
admission. Unset or `auto` `FEME_WARP_MEMORY_BUDGET_BYTES` selects
`min(1 GiB, physical RAM / 16)`; a positive decimal byte count overrides it.
Zero, signs, whitespace, units, overflowing or oversized configuration strings
reject rather than silently selecting a fallback. Later environment changes
do not reset the cap. Reservations also check current process commit and
virtual-address-space headroom; these snapshots do not reserve OS memory or
override native allocation/job-limit enforcement.

One locked counter includes pending and live reservations across device states.
Charges include actual KMD allocation extents/private layout tails, heap and
resource metadata, worst-case lazy transition/state arrays, descriptor slots,
and query storage retained independently by recordings. Placed aliases add
their metadata, not another backing allocation. Imports are charged
conservatively. Failed creation rolls back; eviction retains the backing
charge. Failed destruction retains the charge until successful deallocation,
and irrecoverable creation cleanup does not return leaked backing allowance.
Runtime/KMD residency callbacks, priorities, flags and paging fences are not
replaced by the local budget.

The new native `owned-memory-admission` gate uses a 4 MiB process cap and
requires exact E_OUTOFMEMORY, null outputs and S_OK removal status for six
denials: a second committed allocation, the retry after eviction, shared-buffer
import, oversized descriptor storage, oversized query storage, and another
query heap while a released heap's storage is retained by a recording.
Backing/recording retirement restores successful allocation/import. Existing
buffer payload sentinels survive denial. The two device interfaces returned by
public D3D12 need not be distinct devices; separate-device accounting is
independently verified by callback fixtures with different device states.
The `owned-invalid-memory-budget` gate requires exact public E_INVALIDARG and
no device for a zero budget, checking the owned UMD exports.

The existing compiler/DDI fixture additionally checks parser boundaries,
unchanged outputs on invalid selection, exact-cap admission, simultaneous
reservations on separate threads/devices, allocation and lock rollback,
failed-deallocation retention/retry, and metadata-only placed-alias charges.
No large host allocation is used to exhaust the logical budget.

Validation at clean bc6d4f6c7bf9 (runtime code 2c3c0fff4210):

- Actual `check-feme`: 4,573 expanded passes, 1,500 unique physical PASS records,
  15 skipped and 10 unsupported in 912.91 seconds; FeMe Vulkan preflight passed.
- All 361 registered memory-path selections passed in 361.93 seconds: the new
  gates plus budgeted/initial/placed residency, sharing, timestamp/statistics
  and unbounded-binding controls. All 354 selected required gates and seven
  additional registered controls exactly match PASS names. No new complete
  public sweep is claimed.
- Profile210 has 8,104 unique required gates, 8,159 registrations and 8,125
  compiler-prefix names, with both new native controls required.
- Default-budget native provenance reports clean source bc6d4f6c7bf9,
  source/device/resource gate zero, removal zero and matching main/package
  compiler DLL SHA256
  `f59062906879c1a37c74006ba23d97d36a4052b30c7caab7425f465529382025`.

Logs: `build-rel\w2-v210-{ddi,native-admission,check-feme,main-audit,public-memory-regressions,public-audit,registration-audit,provenance,vulkan-preflight}.log`.

This is not yet complete W2 residency admission. Decoded images, bridge/JIT
and execution scratch, caches and remaining retained command/pipeline metadata
need bounded charges or allowances. In particular, execution-time BC decode,
binding arrays and group-shared allocation currently occur across the compiler
bridge after submission; a new refusal there would follow the asynchronous
failure/removal path, not clean public allocation admission. Account or bound
that workspace before accepting work rather than treating late removal as
clean denial. The foreign texture/planar contract and the remaining W2
binding/view/state/query/indirect matrices are unchanged. No pressure testing,
guessed foreign layout, substituted unsupported-operation OOM or new
clean-refusal exception is authorized or claimed.

#### Profile v209 clean public indirect-signature refusal

Implementation b1b1764acb00 strengthens the existing40 original-DXIL
owned/reference indirect constant, CBV/raw SRV/raw UAV and structured
SRV/UAV root controls, including strides20/32/2048 and held execution.
Each first checks three malformed command signatures: a20-byte stride
smaller than the24-byte packed payload, a missing root signature for
root-changing arguments, and descending root argument indices. Every
case must return exactly E_INVALIDARG with null output and a healthy
device. Subsequent valid signature creation and execution retain the
independent scalar outputs, complete source/output guards, partial root
resets, count/zero-work limits, fresh replay and held lifetimes.

A preliminary descending-root diagnostic returns E_INVALIDARG on both
stock WARP and FeMe. It does not establish a valid workload needing
relaxed validation; all temporary diagnostic code is removed.
Production ordering checks remain unchanged. The public argument-layout
contract is described in
[Indirect Drawing](https://learn.microsoft.com/en-us/windows/win32/direct3d12/indirect-drawing)
and [D3D12_INDIRECT_ARGUMENT_DESC](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_indirect_argument_desc);
the latter explicitly requires sorted constant offsets.

The initial40 gates pass in3.16 seconds. A temporary valid-stride mutant
substitutes the valid32-byte stride for the undersized case; all40 fail
because successful signature creation is not clean refusal. The mutation
is restored before the clean build. All48 registered public indirect
controls then pass in5.85 seconds, including all40 strengthened controls
and120 observed exact E_INVALIDARG results followed by valid execution.
At clean b1b1764acb00, actual check-feme passes4,573 expanded cases
(1,500 physical PASS records,15 skipped,10 unsupported) in656.99 seconds
with verified FeMe CPU Vulkan identity. The public probe changes are
validated by the standalone package, not inferred from the main suite.

Artifacts: `build-rel\w2-v209-{indirect,valid-signature-mutant,public-indirect,check-feme,registration-audit,validation-audit}.log`.
Clean owned source/device/resource provenance passes with removal status0
and matching main/package DLL SHA256
`1b81da21a0e7de7d306b0460001ba5a6964576fd23d9b190b8995406ebef26fc`.
Profile209 retains8,102 required gates/8,157 registrations/8,123 compiler
names, W2-in-progress and null product feature level. No production
validation, runtime or admission changes and no new full public sweep.
The remaining indirect/state/query/removal matrices and mandatory foreign
sharing/refusal and authorized isolated-host residency prerequisites
still prevent W2 closure; the simplified general roadmap is unchanged.

#### Profile v208 signed vertical anisotropic footprints

Implementation 0a0bdfcd2b97 extends the existing 32 original-DXIL
owned/reference RGBA32_FLOAT typed/typeless scalar2D/2D-array gates
without changing their names. The original four horizontal lanes remain;
a second four-lane wave exercises positive/negative vertical SampleGrad
footprints on both selected layers with static and copied dynamic
samplers. Array-layer selection wraps for the second wave rather than
reading beyond the selected view.

The vertical normalized derivative has magnitude1 over height4, spanning
four mip0 texels. Coordinates `(0.0625,0.5)` and `(0.1875,0.5)` average
rows0..3 at X=0/1. With source texels `base+10*Y+X`, the independent
two-sample result is `2*base+31`; the original horizontal result remains
`2*base+17`. Two visible mips retain sensitivity to coarser isotropic
selection. Existing `2*(1+10)/256` precision bounds, strict null checks,
dimensions, full allocation guards, fresh replay, live descriptor copies
and held teardown remain unchanged.

The initial exact32 run passes in17.60 seconds. A temporary shader-only
counterfactual substitutes the horizontal derivative for the new vertical
derivative: all32 fail numerically in20.02 seconds, with every reported
sample mismatch confined to the added vertical lanes, words33..60.
The original horizontal checks still pass. The restored shader is rebuilt
before the clean implementation regression run; no diagnostic mutation
persists. Logs: `build-rel\w2-v208-{anisotropic,wrong-axis}.log`.

At clean 0a0bdfcd2b97, the actual `check-feme` target passes4,573 expanded
cases (1,500 physical PASS records,15 skipped,10 unsupported) in790.51
seconds with verified FeMe CPU Vulkan identity. This includes the edited
HLSL compiler test and native compute smoke. All2,952 public
sampler/comparison/cube controls pass in970.33 seconds, including the32
strengthened anisotropic gates; their actual PASS-name set equals both
the registered selection and the previous profile207 run. No new complete
8,123-case public compiler sweep is claimed.
Logs: `build-rel\w2-v208-{vulkan-preflight,check-feme,public-samplers,validation-audit}.log`.

Profile208 retains8,102 unique required gates,8,157 total registrations
and8,123 compiler-prefix names, with W2-in-progress and null product
feature level. Clean owned source/device/resource provenance passes with
matching main/package compiler DLL SHA256
`d9cd50127deb6d159fa770dd3aeb96d1028a955f8429371b1205bca715a94c63`.
Logs: `build-rel\w2-v208-{registration-audit,clean-provenance,validation-audit}.log`.
Production runtime, public admission and the simplified general roadmap
are unchanged. Foreign sharing/refusal, authorized isolated-host
residency and remaining admitted-operation matrices still block W2.

#### Profile v207 native weighted anisotropic sampler controls

Implementation 209c17b59800 and null-lane scope correction 339347db7603
add 32 original-DXIL owned/reference RGBA32_FLOAT typed/typeless 2D/
array controls, with static root samplers or copied dynamic samplers.
SampleGrad and MaxAnisotropy4 select mip0 from two visible mips, using
an independent affine scalar oracle. Selected layers, non-uniform
bindings, live view/sampler replacement, strict null results, dimensions,
byte guards, fresh replay and held recording lifetimes are checked.
All 32 controls fail numerically with MaxAnisotropy1, which selects a
coarser isotropic footprint (`build-rel\w2-v207-isotropic-oracle.log`).

Only non-null anisotropic results use the absolute precision bound
`2*(1+10)/256`: two affine samples, unit/ten texel slopes and the
Direct3D eight-bit subtexel requirement. Stock differs from the ideal
affine value by 1/256. An earlier nonlinear fixture assumed an exact
kernel and disagreed with stock; it was not registered as acceptance,
nor was its measured output substituted into the scalar oracle.
All other sampler tolerances and source texel patterns are unchanged.

Initial MIN/MAX diagnostics also disagree with stock on the proposed
two-tap minimum footprint. Owned static routes pass that scalar oracle;
owned descriptor-table routes remove the device before dispatch binding
preparation, despite ordinary weighted anisotropy passing. Retained
patch/logs: `build-rel\w2-native-aniso-minmax-diagnostic.patch`,
`build-rel\w2-native-aniso-*-*.log`. Temporary command tracing was removed;
at that point the cause remained unresolved and no MIN/MAX acceptance
gates or new clean-refusal exceptions were added. The capability-contract
investigation above now explains the descriptor removal before UMD entry.
A subsequent null-oracle tightening
initially referenced a loop-local index outside its scope; the captured
clean build failure is corrected by 339347db7603 and the strict null
controls pass (`build-rel\w2-v207-null-guard-tests.log`).

At clean 339347db7603, the actual required `check-feme` target passes
4,573 expanded cases (1,500 physical PASS records, 15 skipped and
10 unsupported) in 691.86 seconds, using two workers, a 900-second
per-test timeout and verified FeMe CPU Vulkan identity
(`build-rel\w2-v207-check-feme.log`). The public sampler/comparison/
cube sweep passes all 2,952 controls in 1,067.54 seconds
(`build-rel\w2-v207-public-samplers.log`), including all 32 new gates
and all 2,920 prior selected controls. Native owned source/device/
resource provenance passes at the same clean implementation
(`build-rel\w2-v207-clean-provenance.log`). This targeted sweep is
not a new full 8,123-case public compiler run.

Profile207 has 8,102 unique required gates, 8,157 registrations and
8,123 compiler-prefix names, exactly 32 new required controls
(`build-rel\w2-v207-registration-audit.log`). Production admission,
foreign sharing/refusal and residency policy are unchanged. W2 remains
in progress, with no product feature level and no isolated-host pressure
tests on this shared machine.

#### Shared-runtime anisotropic MIN/MAX correction (2026-12-07)

Implementation 2ee11e57cca9 corrects the shared CPU runtime's 2D and
2D-array anisotropic tap combination. Minimum/maximum samplers now
reduce taps component-wise rather than averaging already-reduced tap
values. One private helper serves both entry points; weighted averaging
retains its accumulation order, and footprint planning, offsets and
layer selection remain unchanged. Coupled 2D filtering fixes exclude
zero-weight bilinear neighbors and an upper mip with zero weight.

Three new independent numerical JIT tests cover scalar/array footprints,
exact-center and fractional texel support on both axes, and integer/
fractional mip weights. Signed channels distinguish component-wise
minimum from maximum, and weighted controls check preserved filtering.
The corrected before-fix run has three numerical failures and one
passing existing anisotropy control; the after-fix run passes all four
tests (`build-rel\w2-aniso-corrected-before-tests.log`,
`build-rel\w2-aniso-final-tests.log`). Initial captures retain a test
setup assertion: resolving the first JIT wrapper discarded the second
runtime entry point. Registering both wrappers before resolution fixes
the test; those initial captures do not prove anisotropic misexecution.

The required actual `check-feme` target passes 4,573 expanded cases
(1,500 physical PASS records, 15 skipped and 10 unsupported) in
762.21 seconds, with verified FeMe CPU Vulkan identity, two workers
and a 900-second per-test timeout
(`build-rel\w2-aniso-check-feme.log`).

At clean 2ee11e57cca9, the native compiler rebuild and package refresh
pass owned device/resource/source provenance; main/package DLL hashes
match (`build-rel\w2-aniso-native-provenance.log`). All 2,920 existing
public sampler/comparison/cube controls pass in 1,041.86 seconds with
two workers (`build-rel\w2-aniso-public-samplers.log`). This selection
includes all 1,728 prior mirrored/compressed controls. The 8,070 required
gates, 8,125 registrations and 8,091 public compiler names are unchanged.
The current 2,920-case sweep is regression evidence for the changed
production runtime, not a new full 8,091-case public sweep or native
anisotropic MIN/MAX acceptance matrix.

The profile206 manifest and production admission remain unchanged.
Runtime regression success does not establish the full public native
anisotropic MIN/MAX matrix. Foreign interoperability/refusal,
authorized isolated-host residency/priority and other admitted-operation
acceptance gates remain open; W2 is incomplete.

#### Profile v206 mirrored BC6/BC7 V addressing

Implementation 2c31a3e618cb strengthens the remaining 32 BC6 unsigned/
signed and BC7 UNORM/sRGB mirrored 2D-array controls. The existing
native array signed-V shader variants select rows1/0 for point mirrored-
repeat and row1 for linear mirror-once. The fixture table gains row1
half-bit/byte literals from the existing independent FeMeImage BC6H
and BC7 tests. An exact audit checks all ten encoded blocks and both
rows against those tests; no runtime decoder supplies the expected
values (`build-rel\w2-v206-row-oracle-audit.log`).

The encoded upload blocks and all first-row values remain unchanged.
BC6 HDR tolerance, sRGB conversion, absent/null channels, selected
mip/layers, output/upload guards, replay and held static/dynamic
owned/reference lifetimes are preserved. Non-mirrored and cube controls
still use row0. No shader source, decoder implementation, resource
layout, KMD or production admission change is made.

All 16 old U-only static/dynamic owned/reference shader routes fail the
strengthened scalar oracle with E_FAIL
(`build-rel\w2-v206-before-oracle.log`). Strict compiler probe
compilation/linking passes (`build-rel\w2-v206-build.log`).
All 1,728 combined mirrored/compressed controls pass in 605.95 seconds,
including the 32 strengthened cases, all 112 BC mirrors, all 832 mirrors
and preserved non-mirrored/cube controls
(`build-rel\w2-v206-samplers.log`). All 8,070 required gates, 8,125
registrations and 8,091 compiler-prefix names remain unchanged
(`build-rel\w2-v206-registration-audit.log`).

At implementation 2c31a3e618cb, the actual `check-feme` target passes
4,570 expanded cases (1,500 physical PASS records, 15 skipped and 10
unsupported) in 586.36 seconds. The run uses two workers/900-second
per-test timeout and verified FeMe CPU Vulkan identity.
Logs: `build-rel\w2-v206-vulkan-preflight.log`,
`build-rel\w2-v206-check-feme.log` and
`build-rel\w2-v206-validation-audit.log`.

After separate evidence/root-notes commits, refresh main/native before
the package and verify the native compiler fixture, all 32 strengthened
BC6/BC7 controls and exact clean-HEAD owned source/DLL provenance.
Keep final evidence in `build-rel\w2-v206-final-native.log`,
`build-rel\w2-v206-final-bc67.log` and
`build-rel\w2-v206-final-provenance.log`.

The full public 8,091 sweep remains pinned to profile205, not counted as
a new full profile206 sweep. This oracle/fixture-only change reruns all
affected mirrored/compressed public controls; row0/block values are
independently verified unchanged. Schema206 remains W2 in progress/null
complete product feature level. All fourteen BC mirror formats now
have bounded V-edge evidence for these two filter modes, not complete
sampling acceptance. Other address/filter combinations, comparison/
anisotropy, cube seams and remaining operation matrices still need
completion, as do foreign interoperability/clean refusal and authorized
isolated-host residency/priority evidence. No new exception is authorized.

#### Profile v205 mirrored BC1-BC5 V addressing

Implementation daf6c48c5a0d strengthens 80 existing BC1-BC5
UNORM/sRGB/SNORM mirror controls using the existing native 2D-array
V-edge shaders. Point mirrored-repeat selects rows1/0; linear mirror-once
selects row1. The scalar oracle independently decodes row-specific color
indices and BC2 explicit alpha. BC4/BC5 mirror uploads rotate their
channel indices per row, with independent signed/unsigned interpolation,
endpoint clamping and absent-channel defaults. Their non-mirrored blocks
remain unchanged. BC3 alpha behavior and BC6/BC7 first-row fixtures are
preserved. No shader source, compiler implementation, native layout,
KMD or production admission change is made.

All 40 old U-only static/dynamic owned/reference routes across the ten
BC1-BC5 formats fail the strengthened scalar oracle with E_FAIL, not
device removal (`build-rel\w2-v205-before-oracle.log`). Strict compiler
probe compilation/linking passes. The shared-prototype probe object also
compiles under /W4 /WX; requesting its entire target exposes pre-existing
unused-parameter errors in the unmodified prototype WarpHeap.cpp path.
That failed full-target log is retained, not counted as a pass or repaired
as unrelated sampler work (`build-rel\w2-v205-build.log` and
`build-rel\w2-v205-prototype-build.log`).

The combined mirrored/compressed public sweep passes 1,728 controls in
648.56 seconds, including all 80 strengthened BC1-BC5 cases, all 832 mirrors
and preserved non-mirrored/BC6/BC7 cases
(`build-rel\w2-v205-samplers.log`). All 8,070 unique required gates,
8,125 registrations and 8,091 compiler-prefix names remain unchanged
(`build-rel\w2-v205-registration-audit.log`). Static/dynamic samplers,
selected mip/layers, live/null replacements, independent numeric and
complete byte/guard oracles, replay and held lifetimes remain checked.

At implementation daf6c48c5a0d, the actual `check-feme` target passes
4,570 expanded cases (1,500 physical PASS records, 15 skipped and 10
unsupported) in 615.60 seconds. After main/native-to-package refresh,
the full public compiler run passes 8,091 in 1505.78 seconds. Full suites
run sequentially with two workers/900-second per-test timeout and verified
FeMe CPU Vulkan identity. All 8,070 required gates have full public PASS
records; all 8,091 names exactly match profile204.
Logs: `build-rel\w2-v205-vulkan-preflight.log`,
`build-rel\w2-v205-check-feme.log`,
`build-rel\w2-v205-package-build.log`,
`build-rel\w2-v205-public-compiler.log` and
`build-rel\w2-v205-full-audit.log`.

After the separate evidence and root-notes commits, refresh main/native
before the package and verify all 80 strengthened BC1-BC5 controls, the
native compiler fixture and exact clean-HEAD owned source/DLL provenance.
Keep that final evidence in `build-rel\w2-v205-final-native.log`,
`build-rel\w2-v205-final-bc15.log` and
`build-rel\w2-v205-final-provenance.log`; do not describe these full
implementation-commit sweeps as a new full final-HEAD sweep.

Schema205 remains W2 in progress/null complete product feature level.
BC6/BC7 row/edge evidence, other admitted sampler combinations and the
remaining operation matrices stay open, as do foreign interoperability/
clean refusal and authorized isolated-host residency/priority evidence.
No additional acceptance exception is authorized.

#### Profile v204 mirrored native 2D/array V addressing

Sampler implementation 0215d9eabea2 strengthens 288 existing native
2D/2D-array typed/typeless FLOAT/UNORM/sRGB controls with signed V edges.
The existing independent row decoder retains point mirrored-repeat
rows1/0, linear mirror-once row1, selected mips/layers, exact quarter U
weights, distinct numeric/FP16 row increments, default/null channels,
complete guards and replay/held static/dynamic owned/reference lifetime.
No source packing, compiler implementation, KMD, parser or production
admission change is needed.

Two dedicated native mirror-float array DXIL variants enable row addressing
without changing the shared BC shader. The existing dedicated typed sRGB
array controls are updated and reused. 1D, 3D, BC and non-mirrored behavior
is preserved; profile204 adds/removes no registration names.
Eight preserved U-only native scalar/array static/dynamic owned/reference
routes fail with scalar E_FAIL/0x80004005
(`build-rel\w2-v204-before-oracle.log` and `build-rel\w2-v204-before`).
They are negative proof cases, not acceptance passes.

Strict compiler/shared-prototype object builds pass
(`build-rel\w2-v204-build.log` and
`build-rel\w2-v204-final-predicate-build.log`). All 832 strengthened/existing
mirrors pass in 473.06 seconds (`build-rel\w2-v204-mirrors.log`).
The sampler compiler fixture passes every previous and four additional
array/sRGB translation variants in 29.04 seconds
(`build-rel\w2-v204-shader.log`).

The initial actual `check-feme` target passes 4,556 cases but fails 14
incoming CPU-linearization C fixtures in 558.18 seconds. Every failure is
LNK2019/LNK1120 for `printf`, not a failed shader oracle or worker loss
(`build-rel\w2-v204-check-feme.log`). An isolated bare-declaration C program
reproduces the link error; its `<stdio.h>` variant links and executes
(`build-rel\w2-v204-printf-before.log` and
`build-rel\w2-v204-printf-after.log`). Separate commit f949c52a0ae2 adds the
standard header and removes manual declarations in only the 14 affected
fixtures, preserving their IR/oracles and normal CRT linkage. All 14 pass
in 33.63 seconds (`build-rel\w2-v204-stdio-targeted.log`).
The Windows portability requirement is recorded in `.instructions.md`.

At that commit, the subsequent actual target passes 4,570 cases (15 skipped,
10 unsupported) in 590.05 seconds. The larger main count includes incoming
rebase tests, not added sampler registrations. Refreshing main/native before
the standalone package, all 8,091 public compiler cases pass in 1548.24
seconds. Both full suites run sequentially with two workers/900-second
per-test timeout and verified FeMe CPU Vulkan identity. All 8,070 unique
required gates have exact full-run PASS records; all 8,125 registration
names and 8,091 positive names exactly match profile203. No post-fix named
failures, additions, losses or waived expectations occur.
Logs: `build-rel\w2-v204-check-feme-after-stdio.log`,
`build-rel\w2-v204-package-build.log`,
`build-rel\w2-v204-public-compiler.log`,
`build-rel\w2-v204-registration-audit.log`,
`build-rel\w2-v204-full-audit.log` and
`build-rel\w2-v204-pre-rebase-provenance.log`.

These are pre-requested-rebase results. Preserve the upstream simplified
general roadmap and verify source patches, native/affected controls and
clean-HEAD DLL provenance after rebasing. Schema204 remains W2 in progress/
null complete product feature level. Remaining admitted address/filter,
comparison/anisotropy, compressed-row/cube-seam and operation matrices,
foreign sharing/refusal and isolated-host residency/priority evidence
remain necessary; no new exception is authorized.

#### Profile v203 mirrored volume V/W addressing

Implementation 5bfb0020bfaa strengthens the existing 144 mirrored 3D
controls across all nine typed/typeless FLOAT/UNORM/sRGB formats,
dynamic/static samplers and owned/reference replay/held execution.
The source already independently tags rows and depth slices; no source
packing or resource layout change is needed. Negative/positive V edges
select rows1/0 for point mirrored-repeat, while linear mirror-once
selects row1. Negative W selects depth2 for mirrored-repeat point and
depth3 for mirror-once linear. First-sample depth0/1, exact quarter U
weights, null/default channels and full output/upload guards remain.

The existing scalar decode helper now accepts an independent row index:
FP32/UNORM/sRGB retain the source's row increment10, while FP16 adds
the source's encoded row increment8. The depth and row expectations
are calculated separately from shader execution. All nonvolume and
non-mirrored coordinates and prior scalar values remain unchanged.
No compiler implementation, KMD, public admission or parser change is
made; profile203 adds no registrations.

Preserved the two profile202 volume DXIL fixtures under
`build-rel\w2-v203-before`. All four old U-only owned/reference
static/dynamic routes fail the strengthened scalar oracle with
E_FAIL/0x80004005 and floating-word mismatches
(`build-rel\w2-v203-before-oracle.log`). These are negative proof cases,
not four new acceptance passes or expected-device-removal exceptions.

Strict compiler-harness and shared-prototype object builds pass
(`build-rel\w2-v203-build.log`). All 832 strengthened/existing mirror
controls pass in 303.53 seconds, including all 144 3D cases
(`build-rel\w2-v203-mirrors.log`). The compiler sampler fixture passes
all shader variants in 21.98 seconds (`build-rel\w2-v203-shader.log`).

At the implementation commit, actual `check-feme` passes 4,474 cases
(15 skipped, 10 unsupported) in 575.22 seconds. After refreshing the
standalone package from main/native, all 8,091 public compiler cases
pass in 1573.54 seconds. Both full suites run sequentially with two
workers/900-second per-test timeout after verifying FeMe CPU Vulkan
identity. Exact auditing confirms all 8,070 unique required gates have
full-run PASS records; all 8,125 registrations and all 8,091 positive
names exactly match profile202, with no additions/losses or named
failures. Logs: `build-rel\w2-v203-check-feme.log`,
`build-rel\w2-v203-package-build.log`,
`build-rel\w2-v203-public-compiler.log`,
`build-rel\w2-v203-registration-audit.log` and
`build-rel\w2-v203-full-audit.log`.

Schema203 remains W2 in progress/null complete product feature level.
Other V/W address/filter/dimension combinations, comparison/anisotropy
boundaries, cube seams and remaining operation matrices still need
coverage. Preserve or extend compressed-row oracles before changing
the shared 2D-array mirror-float shader used by BC controls. Foreign
sharing/refusal and authorized isolated-host residency/priority
evidence remain closure-critical; no new exception is authorized.

#### Profile v202 mirrored FLOAT/UNORM/sRGB dimension controls

Implementation 2151eb4a1b60 reuses the existing mirrored sampler fixture
and scalar decode/interpolation oracle for all nine admitted FLOAT/UNORM/
sRGB formats across typed/typeless 1D, 1D-array, 2D, 2D-array and 3D SRVs.
Eight additional per-dimension original-DXIL variants select the existing
negative-U coordinate for mirrored-repeat point and mirror-once linear
sampling; every previous non-mirrored coordinate is preserved.
Dynamic copied sampler heaps and scalar static root samplers retain
nonuniform sampling, selected mips/layers/depth, late resource replacements,
nulls, complete output/upload guards, replay and held recording/code
lifetimes. The existing typed sRGB 2D-array controls are reused rather than
registered again. No probe/parser, compiler implementation, KMD or
public admission change is needed.

The strict compiler harness build passes. All 832 new/existing mirror
controls pass in 301.21 seconds, including exactly 712 additions. The
compiler shader fixture passes all previous and eight new translation
variants in 22.56 seconds. Logs:
`build-rel\w2-v202-mirror-build.log`,
`build-rel\w2-v202-mirror-samplers.log` and
`build-rel\w2-v202-shader.log`.

At the implementation commit, the actual `check-feme` target passes
4,474 cases (15 skipped, 10 unsupported) in 553.32 seconds. Refreshing
the standalone package after main/native, the complete public compiler
run passes 8,091 in 1556.05 seconds. Both run sequentially with two
workers and a 900-second per-test timeout, with FeMe CPU Vulkan identity
verified. The exact audit confirms all 8,070 unique required gates among
8,125 registrations have full-run PASS records, all 7,379 prior positive
controls remain, and exactly 712 new controls pass. Neither suite has a
named failure. Original logs:
`build-rel\w2-v202-check-feme.log`,
`build-rel\w2-v202-package-build.log`,
`build-rel\w2-v202-public-compiler.log` and
`build-rel\w2-v202-full-audit.log`.

The initial registration audit conflated the 8,125 total registrations
with the 8,091 compiler-prefix tests. The corrected assertion changes
only the audit (`build-rel\w2-v202-registration-audit.log`), not any
registration, acceptance expectation or production behavior.

Schema202 remains W2 in progress with a null complete product feature
level. Negative-U evidence does not cover V/W address edges, all
wrap/filter/comparison/anisotropy combinations or cube seams. Foreign
multi-subresource sharing/refusal, remaining admitted-operation matrices
and authorized isolated-host residency/priority evidence remain closure
requirements; the static-sampler option2 exception is unchanged.

#### Captured Windows lit worker crash and filesystem fix

The fresh actual `check-feme` run at 3ad68575ad21 reproduced worker loss
after 6825.66 seconds, with 1,523 passes and 1,392 skipped results before
the pool stopped. Unlike the earlier unexplained runs, faulthandler captures
a Windows access violation in `executeBuiltinRm`, line302, calling
`SHFileOperationW` (`build-rel\w2-closure-check-feme.log`). The current
thread is in lit's internal shell, not a shader execution or individual
test failure. The last completed test is not the active crashing test.

An isolated 309-character directory deletion returns exit0 while leaving
the directory (`build-rel\w2-closure-lit-rm-before.log`). Focused tests
also reproduce directory deletion without `-r`. Separate outside-FeMe
commit 89a9b93b2b37 replaces Windows Shell deletion with `shutil.rmtree`,
normalizes extended-length paths before existence/type checks, preserves
already-extended paths, retries read-only deletion operations without
swallowing scan errors, and leaves directories intact without `-r`.
The same 309-character reproducer now actually removes its directory
(`build-rel\w2-closure-lit-rm-after.log`).

All 24 TestRunner unit tests pass; targeted lit integration tests pass4
with one unsupported Windows symlink fixture
(`build-rel\w2-closure-lit-rm-tests-after.log` and
`build-rel\w2-closure-lit-shell-tests-final.log`). The earlier missing-
FileCheck launch is retained separately; rerunning with the existing
build-tree FileCheck on PATH passes. The standalone suite warns that
psutil is unavailable under its cleared Python environment; no dependency
or timeout support is claimed beyond that configuration.
The captured Shell crash site is removed, but neither the long-path
reproducer nor a passing retry proves every historical worker loss had
this cause. FeMe production/compiler/KMD behavior and W2 admission are
unchanged.

After the separate lit commit, the actual `check-feme` target passes
4,474 cases (15 skipped, 10 unsupported) in 1964.01 seconds with two
workers and a 900-second per-test timeout
(`build-rel\w2-closure-check-feme-after-rm.log`). The launcher verifies
FeMe CPU Vulkan Device. The original fatal-exception log remains intact;
this is a distinct successful post-fix run, not a rewritten result.
No complete public compiler sweep is claimed for this infrastructure/
documentation change; the profile201 full sweep remains its original
evidence, with the affected 64 sharing controls independently rechecked.

#### W2 closure-contract recheck (2026-12-05)

Rechecked the closure-critical foreign-sharing boundary at clean
3ad68575ad21 instead of adding another passing profile matrix. All four
FeMe-to-stock mip/array/1D-array/volume imports still corrupt payload
bytes at the exact previously recorded coordinates. All four stock-to-FeMe
resource imports still return 0x887a0005. Named-handle lookup succeeds;
the resource-open operation removes the device. Both same-UMD routes pass
all four shapes, and both cross-UMD `uint` controls pass: eight genuine
acceptance failures and ten positive controls, not eighteen acceptance passes.
The raw and exact-result logs are
`build-rel\w2-closure-foreign-20261205.log` and
`build-rel\w2-closure-foreign-20261205-audit.log`.

An initial audit incorrectly expected removal on named-handle lookup,
rather than resource import. The corrected assertion checks the actual
`Import shared texture: 0x887a0005` result; no native behavior is changed.
All 64 registered sharing controls pass in 9.07 seconds
(`build-rel\w2-closure-sharing-positive.log`). These controls do not include
the eight unresolved foreign failures.

Reviewed Microsoft's newer
[GUID texture-layout specification](https://microsoft.github.io/DirectX-Specs/d3d/D3D12GUIDTextureLayout.html).
It introduces explicit GUID-created resources through ID3D12Device16 and
DDI0118, not a decoder for legacy WARP `UNKNOWN` allocations. The row-major
layout query requires a valid GUID and one mip; the initial public GUID
requires 2D, one mip and one array slice. None of the four failing shapes
fits that public layout. Legacy resources report a null layout GUID.
The current 0072 implementation, private layout trailer, public admission,
schema201, bridge22/artifact20 and FeMe production code are unchanged.

No verified legacy layout or clean-refusal contract was found in these
references. No native pitch was guessed, error-code experiment repeated,
OOM fabricated or new exception assumed. W2 still requires verified
foreign interoperability/refusal, remaining admitted-operation matrices
and authorized isolated-host residency/priority evidence. The roadmap now
separates these closure prerequisites from the passing profile inventory.

#### Profile v201 full regression and inventory validation

After implementation commit 25a1617a5d72, the actual `check-feme` target
passes 4,474 cases (15 skipped, 10 unsupported) in 1561.74 seconds.
The subsequent complete public compiler run passes 7,379 cases in
1510.04 seconds. Both run sequentially with two workers and a 900-second
per-test timeout, after verifying FeMe CPU Vulkan Device. Original logs:
`build-rel\w2-v201-check-feme.log`, `build-rel\w2-v201-public-build.log`
and `build-rel\w2-v201-public-compiler.log`.

The exact inventory audit finds all 7,358 unique required gates registered
among 7,413 tests and passing in the full public run. Exactly 128 new
shared-heap texture-alias controls are added; no v200 public controls are
lost. All eight accepted static-sampler mismatch diagnostics pass;
shared-layout diagnostics remain empty. Main/package compiler DLL hashes
match (`build-rel\w2-v201-inventory.log`). Neither full run has a named
failure; historical worker loss, timeouts and foreign-sharing failures
remain separately preserved.

Six invalid new CLI arity/queue/barrier/mode controls report E_INVALIDARG
and exit2 before file/device access. Excess argc9 retains the existing
generic usage/exit1 behavior. The initial audit wrongly expected exit2
for that excess-arity case; its failed assertion remains in
`build-rel\w2-v201-registration-first.log`, and the corrected audit is
`build-rel\w2-v201-registration.log`. No unrelated parser change is made.
Schema201 remains W2 in progress with a null complete product feature level.
Foreign layout interoperability or verified clean public refusal, remaining
admitted-operation matrices and authorized isolated-host residency/priority
evidence remain necessary; no new exception is authorized.

#### Profile v201 shared-heap image alias inheritance

The four-phase UAV history fixture now supports two identical placed
R32_UINT mipmapped arrays at the same offset in one shared non-RT/DS heap.
Both resource descriptions, placement methods and null optimized clear
values match; both resources are COMMON at every inheritance switch.
Named/global alias barriers switch resources between the two dependent
dispatches in each producer and consumer list. This uses the documented
advanced model: the simple active/inactive model does not permit data
inheritance. All direct/compute queue pairs, resource/global UAV barriers,
explicit GPU-fenced handoff, late-copied UAVs, fresh tagged replay and held
list/allocator/owned-code teardown retain the existing independent scalar,
all-subresource, full-transfer/output-guard and unchanged-upload oracles.

All 128 new original-DXIL/SM5.1-DXBC owned/reference controls and all 192
prior image/buffer histories pass together in 41.62 seconds
(`build-rel\w2-v201-uav-histories.log`). The compiler-route harness and
shared prototype harness object compile with strict warnings, sccache,
assertions and no PCH (`build-rel\w2-v201-image-alias-build.log` and
`build-rel\w2-v201-prototype-object.log`). The unrelated older prototype
shim is not rebuilt or claimed as passing. Profile201 remains an internal
headless subset: this closes bounded same-UMD shared-heap inheritance,
not foreign sharing, other dimensions/formats or complete W2 acceptance.

Contract references:
[memory aliasing and data inheritance](https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-aliasing-and-data-inheritance)
and [CreatePlacedResource advanced model](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createplacedresource).
No foreign layout, new clean-refusal exception or production behavior is added.

#### Foreign-sharing payload failure localization

The shared-texture probe now reports the first mismatching readback byte,
replay, expected/actual value, logical subresource/mip/layer/plane and
transfer row/depth/byte position. It distinguishes payload, row padding
and outside-footprint guards while leaving the complete 16 KiB comparison,
upload verification, replay and failure HRESULT/exit behavior unchanged.
This is diagnostic-only; schema200, required gates, public admission and
production compiler/runtime/KMD behavior are unchanged.

The current 18-process recheck confirms four actual outbound payload
failures, not guard-only differences. `mips` and `array` first fail at
readback offset 2048, `1d-array` at 1024 (expected4a, actual00); `volume`
first fails at 1792 in depth slice1 (expected2e, actual00). The first failing
byte is row0/byte0 of mip1, layer1 or depth1 respectively; all preceding
bytes match. Transfer coordinates do not define native foreign layout.
The four inbound cases still remove the device with 0x887a0005. Both
same-UMD routes pass all four shapes and both cross-UMD directions pass
the single-subresource `uint` control.

Original and bounded-scanner rechecks remain separately preserved:
`build-rel\w2-foreign-import-diagnostics-20261204.log` and
`build-rel\w2-foreign-import-diagnostics-20261204-final.log`, with corresponding
`-audit.log` files. The final audit checks all 18 exit results and the exact
four failing payload coordinates/values. An exit0 from that expected-failure
audit is not W2 acceptance: eight public processes still fail.

All 64 registered shared-texture controls pass in 5.88 seconds
(`build-rel\w2-foreign-import-diagnostics-positive.log`). The compiler-route
harness and shared prototype harness object build with /W4 /WX, assertions,
sccache and no PCH (`build-rel\w2-foreign-import-diagnostics-build.log`).
The unrelated older prototype shim is not rebuilt or claimed as passing.
The actual `check-feme` target passes 4,474 cases (15 skipped, 10 unsupported)
in 596.18 seconds after implementation commit 506984d820dd, with two workers
and a 900-second per-test timeout
(`build-rel\w2-foreign-import-diagnostics-check-feme.log`). The launcher
verifies FeMe CPU Vulkan Device; the positive-result audit checks both main
and affected public runs for named failures
(`build-rel\w2-foreign-import-diagnostics-positive-audit.log`).
The diagnostic-only change uses the affected 64 public controls rather
than a fresh complete public sweep; the complete profile200 public run
below remains its original, separately identified evidence.
No foreign layout was guessed, error-code experiment repeated or OOM
manufactured. Verified interoperability or clean public refusal remains
necessary before W2 closure, alongside other admitted-operation matrices
and authorized isolated-host residency/priority evidence.

#### Profile v200 full regression and inventory validation

The actual assertions-enabled, sccache-backed, PCH-disabled `check-feme`
target passes 4,474 cases (15 skipped, 10 unsupported) in 600.79 seconds
(`build-rel\w2-v200-check-feme.log`). After refreshing the standalone compiler
package, the complete public compiler sweep passes 7,251/7,251 cases in
1,249.92 seconds (`build-rel\w2-v200-public-compiler.log`). Both original full
runs pass sequentially with two workers and a 900-second per-test timeout;
each launcher verifies FeMe CPU Vulkan Device.

All 7,230 unique schema200 required gates are registered and have exact
full-run PASS names among 7,285 registrations. Comparing complete v199/v200
PASS sets finds exactly 64 new image UAV histories and no lost controls.
All eight accepted sampler diagnostics pass; shared-layout diagnostics
remain empty. Main/package compiler DLL hashes agree
(`build-rel\w2-v200-inventory.log`). These results validate implementation
commit 932b002b7237. Historical worker/reference intermittency and the
unrelated prototype-shim warning remain unresolved, not fixed by these runs.
The inventory still excludes the eight measured cross-UMD sharing failures;
broader admitted-operation matrices and authorized isolated-host residency/
priority evidence remain prerequisites to complete W2 acceptance.

#### Profile v200 cross-queue image UAV histories

Extended the existing four-phase UAV/alias fixture with a texture mode, not
a duplicated shader/oracle or inferred texture-alias contract. The 64 new
original-DXIL/SM5.1-DXBC owned/reference gates cover all direct/compute queue
pairs, resource/global UAV barriers, fresh tagged replay and held teardown.
A placed R32_UINT 2D array has two mips and two layers; late-copied UAVs select
mip1/layer1. Each pair of dispatches depends on the preceding UAV values.
Producer UAV-to-COMMON and consumer COMMON-to-UAV transitions surround a GPU
signal/wait handoff; the final copy transitions back to COMMON for replay.
The non-simultaneous texture does not rely on buffer decay.

The independent scalar recurrence checks all four phase outputs and final
texels. All four source subresources are initialized and read back; untouched
texels/subresources, every transfer/output guard and unchanged uploads are
checked. Held controls verify untouched readback, release both command lists
and allocators, and additionally release owned root/pipeline definitions
before opening the producer gate. Image controls use one placed resource,
not two aliases. The existing 128 buffer alias controls retain their original
two placements and named/global barriers.

All 192 new/existing UAV histories pass together in 20.59 seconds
(`build-rel\w2-v200-uav-histories.log`). The assertions-enabled, sccache-backed,
PCH-disabled compiler harness builds with /W4 /WX
(`build-rel\w2-v200-uav-history-build.log`). The shared prototype harness object
also compiles without rebuilding its previously documented unrelated failing
shim (`build-rel\w2-v200-prototype-object.log`).

Schema200 registers all 7,230 unique required gates among 7,285 tests.
All 64 new gates have exact focused PASS names. Six invalid queue/barrier/
shader-mode/arity controls report E_INVALIDARG and exit2 before accessing
files or devices (`build-rel\w2-v200-registration.log`). The first audit
incorrectly expected the harness report helper on stderr; its stdout
diagnostic and correct exit2 were already present. The corrected audit follows
the existing helper, not a product change; original output remains in
`build-rel\w2-v200-registration-first.log`.

This closes bounded 2D-array UAV publication/state evidence, not image
aliasing, other image dimensions/formats or complete W2(d). No production
compiler/runtime, bridge, KMD, public admission or exception policy changed.
The eight measured cross-UMD sharing failures and isolated-host residency/
priority prerequisites remain blockers.

#### Profile v199 full regression and inventory validation

The actual assertions-enabled, sccache-backed, PCH-disabled `check-feme`
target passes 4,474 cases (15 skipped, 10 unsupported) in 1,039.50 seconds
(`build-rel\w2-v199-check-feme.log`). After refreshing the standalone compiler
package, the complete public compiler sweep passes 7,187/7,187 cases in
2,336.76 seconds (`build-rel\w2-v199-public-compiler.log`). Both original full
runs pass sequentially with two workers and a 900-second per-test timeout;
each launcher verifies FeMe CPU Vulkan Device.

All 7,166 unique schema199 required gates are registered and have exact
full-run PASS names among 7,221 registrations. Comparing complete v198/v199
PASS sets finds exactly 64 new original-DXIL record gates and no lost
controls. All eight accepted sampler diagnostics pass; shared-layout
diagnostics remain empty. Main/package compiler DLL hashes agree
(`build-rel\w2-v199-inventory.log`). Checkout clang-format verifies both new
shader/template files after LF normalization, and staged whitespace checks
pass. These results validate implementation commit 7a31f98a4f24.

This is not complete W2 acceptance or an all-target prototype-shim build
claim. The separate prototype warning, historical worker loss and intermittent
differential-reference mismatch remain documented. The passing inventory
still excludes the eight measured cross-UMD sharing failures. Foreign layout
acceptance, other admitted-operation matrices and isolated-host residency/
priority evidence remain open; no new exception or pressure test was added.

#### Profile v199 original-DXIL mixed-record counters

Sixty-four new owned/reference controls execute original DXIL shader pairs
on direct and compute queues. Mixed 16/32-byte uint/uint2/float records use
the existing single/indexed/null/explicit counter-index bounds workloads,
normal three-execution replay and held lifetimes. The independent oracles
retain exact fields and padding, unordered unique tags, lane parity, append
counter snapshots, final counter state, per-lane counter tickets, complete
allocation guards and unchanged uploads. Late descriptor copies and reversed
consume-heap rebinding remain observable.

The previously embedded SM5.1 source is extracted into one canonical HLSL
file. CMake embeds that same file in both public harnesses and tracks source
changes for regeneration; DXC builds original append/consume bytecodes from
it. A shared bounded shader-file reader preserves the existing loader's
validation and error reporting. Legacy command syntax and behavior are
unchanged. Stock indexed DXIL retains explicit branch selection, not a new
non-uniform parity claim; known maximum-stride stock failures remain separate.

All 98 new/existing record controls pass in 92.69 seconds
(`build-rel\w2-v199-record-counters.log`). The compiler-route harness builds
with /W4 /WX, assertions, sccache and no PCH
(`build-rel\w2-v199-record-build.log`). The shared prototype harness object
also compiles with those strict settings
(`build-rel\w2-v199-prototype-object.log`).
An initial combined build additionally requested the older prototype shim
and exposed pre-existing C4100 warnings for State/Info/Desc/Geometry in
`readSharedTextureLayout` without FEME_BOOTSTRAP_WARP_COMPILER. That untouched
shim is not claimed to build successfully; no unrelated warning suppression
or heap change accompanies this slice.

Profile199 registers these new gates without changing production compiler,
runtime, bridge22/artifact20, public admission or KMD behavior. Foreign
multi-subresource interoperability/clean refusal, remaining admitted-operation
matrices and isolated-host residency/priority evidence still prevent W2 closure.

#### Foreign shared-resource acceptance recheck, 2026-12-03

Rechecked the existing public separate-process probes at clean commit
1b5d9b10fb6b, without modifying production code or test expectations.
For each R32_UINT `mips`, `array`, `1d-array` and `volume` shape:

- `--shared-texture-to-reference` successfully imports the FeMe allocation
  into stock WARP, then fails the imported payload/guard readback oracle.
- `--reference-shared-texture-to-owned` fails import with
  DXGI_ERROR_DEVICE_REMOVED (0x887a0005).
- `--shared-texture-process` and `--reference-shared-texture-process` both
  pass exporter release, full guarded readback and replay.

Both cross-UMD directions pass the single-subresource `uint` control. All
18 original runs are preserved, including all eight failures and ten passing
controls, in `build-rel\w2-foreign-import-20261203.log`. FeMe CPU Vulkan Device
was verified in each launcher; no suites ran concurrently and no pressure
tests were performed.

The code/SDK review confirms that `describeOpenedResource` can reconstruct
the public shape from WARP allocation metadata, but `readSharedTextureLayout`
requires FeMe's separately allocated versioned trailer for multi-subresource
storage. That trailer is not a foreign layout contract. The pinned
CREATEHEAP_0001 and CREATERESOURCE_0003 inputs do not expose the application's
sharing choice. Existing documented experiments already show that returning
E_INVALIDARG or DXGI_ERROR_UNSUPPORTED from the open DDI becomes public device
removal, not a clean unsupported-layout result. Microsoft's
[open-DDI reference](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_openheapandresource_0043)
does not supply a foreign per-subresource layout contract or a documented
unsupported-layout refusal mechanism.

No error-code experiment was repeated, no layout was inferred from base pitch
or allocation size, and no fabricated OOM or new acceptance exception was
introduced. Profile198 and its successful full regressions are unchanged;
their passing inventory does not include these eight unresolved cross-UMD
cases. W2 remains blocked on verified outbound and inbound layout compatibility
or a valid clean-refusal path, as well as the other acceptance gates. These
measurements are not a runtime fix or milestone completion.

#### Profile v198 full regression and inventory validation

The actual assertions-enabled, sccache-backed, PCH-disabled `check-feme`
target passes 4,474 cases (15 skipped, 10 unsupported) in 988.55 seconds
(`build-rel\w2-v198-check-feme.log`). After refreshing the standalone package,
the complete public compiler sweep passes 7,123/7,123 cases in 2,362.16
seconds (`build-rel\w2-v198-public-compiler.log`). Both original full runs
pass sequentially with two workers and a 900-second per-test timeout;
each launcher verifies FeMe CPU Vulkan Device.

All 7,102 unique schema198 required gates are registered and have exact
full-run PASS names among 7,157 registrations. Comparing complete v197/v198
PASS sets finds exactly 128 new UAV/alias histories and no lost controls.
All eight accepted sampler diagnostics pass, shared-layout diagnostics
remain empty, and main/package compiler DLL hashes agree
(`build-rel\w2-v198-inventory.log`). These results validate implementation
commit 5904d307b43b, not complete W2 acceptance. They do not explain or erase
the historical lit worker-pool loss or intermittent differential-reference
mismatch. No pressure testing or new acceptance exception was introduced.

#### Profile v198 public shader UAV/alias histories

The new original-DXIL/SM5.1-DXBC fixture adds 128 owned/reference controls:
four direct/compute producer-consumer queue pairs, resource-specific/global
UAV barriers, named/global alias barriers and normal/held lifetimes. Two
identical placed buffers share a nonzero GPUVA. Four dependent shader phases
span the producer's first alias and the GPU-fenced consumer's second alias;
the consumer reactivates the first placement for replay. Late descriptor
copies select nonzero raw UAV origins, and ten active lanes span two groups.

Normal controls execute both lists three times with new source tags. An
independent scalar recurrence checks every phase result, final data, complete
allocation guards and unchanged uploads. Held controls verify untouched
readback and release both lists and allocators before opening the gate;
owned controls additionally release pipeline/root definitions. Native audits
require 12 dispatches/copies, or four for held execution, three balanced
shader/pipeline lifetimes and five balanced application heaps, including
the harness's initial upload allocation.

All 128 controls pass in 19.93 seconds
(`build-rel\w2-v198-uav-alias-history-verified.log`). The initial log is retained
at `build-rel\w2-v198-uav-alias-history.log`: its first control passed the
shader/guard oracle but failed an incorrect fixture expectation of four
heaps. Counting the harness's initial allocation fixes the audit to five
heaps and six residency callbacks; no production implementation changed.
The harness builds with /W4 /WX, assertions and no PCH. Bridge22/artifact20,
public feature advertisement and KMD behavior are unchanged. Broader
state/query/predication/removal matrices, foreign shared-layout contracts
and isolated-host residency/priority evidence still prevent W2 closure.

#### Profile v197 full regression and inventory validation

The assertions-enabled, sccache-backed, PCH-disabled actual `check-feme`
target passes all 4,474 cases (15 skipped, 10 unsupported) in 583.58 seconds
(`build-rel\w2-v197-check-feme.log`). The subsequent complete public compiler
sweep passes 6,995/6,995 cases in 1,590.21 seconds
(`build-rel\w2-v197-public-compiler.log`). Both original profile-v197 full
runs pass sequentially with two workers and a 900-second per-test timeout;
each launcher verifies FeMe CPU Vulkan Device.

All 6,974 unique required gates in schema197 match registrations and exact
full-run PASS names among 7,029 registered tests. Comparing the complete
v196/v197 PASS sets finds exactly the 96 new planar histories and no lost
old controls (`build-rel\w2-v197-inventory.log`). All eight accepted sampler
diagnostics pass, shared-layout diagnostics remain empty, and main/package
compiler DLL hashes agree. These results validate code commit 6324caa3eebd,
not complete W2 acceptance.

The passing run does not explain or erase the historical worker-pool loss
or the separately observed intermittent differential-reference mismatch.
Runner investigation also confirms that `-v` alone does not override cached
`-sv`: `--print-result-after=all` is needed to show successful test names
through the build target. Persistent diagnostic guidance now records this
distinction; no lit or production runtime behavior was changed.

#### Profile v197 public planar state histories

Ninety-six owned/reference controls extend the existing NV12/P010/P016
fixture, using committed scalar textures and three-layer placed arrays.
Copy-queue uploads signal a GPU fence before direct or compute consumers.
The first consumer list copies all planes and establishes explicit
COPY_SOURCE states or independent per-plane/layer split begins. A separate
submission reads the planes in reverse order, ending only the split about
to be consumed while other subresources remain pending, then transitions
to NON_PIXEL_SHADER_RESOURCE for normalized and integer shader reads.

Normal controls restore copy/UAV states and replay all three lists three
times with new texel tags. Independent scalar oracles check complete copied
planes, boxed chroma replacement, numeric shader results, typed nulls,
readback padding and unchanged upload storage. Held controls check untouched
readback and release all three command lists and allocators before opening
the producer gate. Placed arrays retain the existing bounded nonresident
heap's first-use residency handoff. Stock array shader controls retain the
documented luma-only restriction; all routes still check every copied plane.

All 115 new/existing planar controls pass in 20.65 seconds
(`build-rel\w2-v197-planar-history.log`), including all 96 new state histories.
The harness builds with /W4 /WX and assertions. No production state tracking,
compiler behavior, bridge22/artifact20, public feature advertisement or KMD
changes accompany this fixture extension. Foreign shared-plane contracts,
remaining admitted binding/descriptor/resource and shader/UAV/alias/state/
queue matrices, and isolated-host residency/priority evidence or verified
public admission constraints still prevent W2 closure. No additional policy
exception or shared-host pressure test was introduced.

#### Profile v196 full regression and inventory validation

The assertions-enabled, sccache-backed, PCH-disabled main build passes all
4,474 `check-feme` cases (15 skipped, 10 unsupported) in 1,070.75 seconds
(`build-rel\w2-v196-check-feme.log`). The subsequent complete public compiler
sweep passes 6,899/6,899 cases in 2,805.29 seconds
(`build-rel\w2-v196-public-compiler.log`). Both suites run sequentially with
one worker and a 900-second per-test timeout; each launcher verifies FeMe CPU
Vulkan Device. Both original full runs pass; the historical v195
worker crash and v191 timeouts retain their separate failed logs.

All 6,878 unique required gates in the schema-196 inventory match registrations
and exact full-run PASS names among 6,933 registered tests. This includes all
64 new state-history controls. All eight accepted sampler diagnostics pass;
shared-layout diagnostics remain empty. Main/package compiler DLL hashes
agree. These results validate the copy-state slice, not complete W2 acceptance.

Review of the public
[OpenHeapAndResource](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_openheapandresource_0043)
and
[CalcPrivateOpenedHeapAndResourceSizes](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/nc-d3d12umddi-pfnd3d12ddi_calcprivateopenedheapandresourcesizes_0043)
references establishes their callback signatures and success/size results,
not a clean unsupported-layout rejection contract. No new refusal path was
verified, and the already measured v144/v147 failures were not repeated.
Foreign multi-subresource/plane contracts or clean refusal, broader acceptance
matrices and isolated-host residency/priority evidence remain unresolved.
No new policy exception or shared-host pressure test was introduced.

#### Profile v196 public texture-state histories

Sixty-four owned/reference controls extend the existing uncompressed
mipmapped volume/array copy fixture. A copy-queue upload signals a GPU fence;
direct, compute and copy consumers then submit whole-texture copies and
guarded readback in distinct ExecuteCommandLists calls.

Ordinary textures retain explicit per-subresource COPY_SOURCE transitions
across submissions. Simultaneous-access textures instead use implicit
COPY_DEST/COPY_SOURCE promotion and batch decay, with no texture transition
barriers. Direct/compute split controls begin each subresource separately and
end only the mip/layer about to be read, while independent subresources remain
pending. Later reads of the same subresource do not duplicate its split end.
Normal execution replays all three lists with different bytes in every upload
location; independent scalar expectations distinguish copied output from
untouched padding and verify the entire upload remains unchanged. Held
execution releases all three lists and allocators before opening the producer
gate, which blocks both the upload and consumer queues.

All 190 new/existing footprint and texture-copy controls pass in 24.56 seconds
(`build-rel\w2-v196-state-history-verified.log`), including all 64 new state
gates and the existing typed/typeless BC copies. The initial version also
passed all 190 cases in 51.60 seconds
(`build-rel\w2-v196-state-history.log`); the final version strengthens
independent-subresource coverage by interleaving split ends and reads.
Production state tracking, compiler behavior, bridge22/artifact20, public
feature advertisements and the WARP KMD are unchanged. Broader shader/UAV/
alias/plane state histories and other W2 acceptance remain open.

#### Profile v195 full regression and inventory validation

The initial assertions-enabled, sccache-backed, PCH-disabled main run ended
with an abrupt lit worker-process termination after 1,217.67 seconds, despite
using one worker and a 900-second per-test timeout. It reports no individual
test failure, and its cause is not established. Preserve
`build-rel\w2-v195-check-feme.log` as a failed full run.

A separate complete main retry passes all 4,474 cases (15 skipped,
10 unsupported) in 1,155.73 seconds
(`build-rel\w2-v195-check-feme-retry.log`). The subsequent complete public
compiler sweep passes 6,835/6,835 cases in 2,969.13 seconds
(`build-rel\w2-v195-public-compiler.log`). Both suites run sequentially with
one worker and a 900-second per-test timeout; each launcher verifies FeMe CPU
Vulkan Device. Main/package compiler DLL hashes agree.

The generated schema-195 inventory has 6,869 registered tests. All 6,814
unique required gates match registrations and exact full-run PASS records,
including all 416 descriptor-promise controls and all eighty new image gates.
All eight accepted sampler diagnostics pass; shared-layout diagnostics remain
empty. The successful retry does not explain or erase the initial worker
crash. W2 remains open on its remaining binding/descriptor, resource/sharing/
residency and state/queue acceptance. This shared host was not subjected to
residency pressure, and no additional policy exception is introduced.

#### Profile v195 scalar image descriptor promises

Forty additional finite/unbounded Texture1D/Texture3D SRV gates reuse the
all-class fixture. Both owned and stock routes execute the same non-uniform
sampling expression through resource/sampler indices 299/2047. Two physical
mips have distinct tagged float contents. Center samples distinguish exact
point from linear interpolation across a two-texel line or eight-texel volume,
making resource/sampler heap rebinding independently observable. Per-mip
footprints preserve nonzero dimensions/depth and do not overlap companion UAV
uploads. Nulls, full guards, fresh-data replay, legal static/static-while-set
inputs, volatile writable data and held lifetime retain the existing contract.
Eight owned wrong-class controls retain removal and held-sibling wakeup checks.

All eighty scalar/cube image-promise gates pass together in 44.16 seconds
(`build-rel\w2-v195-image-promises.log`). Cube dimension-query reference
limitations remain explicit; scalar 1D/3D controls add no dimension queries.
This closes these representative table-shape/promise gaps, not general
filter/address/format, root-validation or complete W2 acceptance.

#### Profile v194 cube descriptor promises

Forty added original-DXIL controls extend finite/unbounded descriptor promises
to TextureCube and TextureCubeArray SRVs. Non-uniform resource/sampler indices
reach 299/2047; views select different physical mips and cube origins.
Opposite-axis samples cover all six faces. Nonconstant 2x2 texels distinguish
point from linear filtering, so independent resource/sampler heap rebinding is
observable. Packed per-lane dimensions independently check view width, height,
mip count and logical cube count. Nulls, full guards, fresh replay, legal
static/static-while-set data lifetimes and held ownership reuse the existing
fixture. Eight owned wrong-class/removal controls retain their original
sentinel, held-sibling wakeup and skipped-copy contract.

The initial 376-case sweep records 360 passes and sixteen stock-reference
failures in 311.63 seconds (`build-rel\w2-v194-root-promises.log`).
Isolated packed dimensions show stock divergent GetDimensions reusing the
first active lane's extent: the diagnostic reports 65793 (1x1, one mip) where
66050 (2x2, one mip) is expected. The original owned cube fixtures remain
manual reference diagnostics; no original failure log was overwritten.
`build-rel\w2-v194-reference-cube-dimensions.log` preserves that evidence.

Positive stock fixtures explicitly branch-select constant resource slots for
dimension queries only, retaining non-uniform resource/sampler sampling and
the identical scalar oracles. This is not a runtime retry, a new policy
exception or non-uniform dimension-query parity. After making sampler
rebinding observable and adding packed dimension checks, all 376 promise
controls pass in 314.27 seconds
(`build-rel\w2-v194-root-promises-verified.log`). All 6,774 unique required
profile gates are registered, including all forty new controls. Full
regressions and remaining W2 acceptance are separate gates; W2 remains open.

#### Profile v193 full regression and inventory validation

The assertions-enabled, sccache-backed, PCH-disabled main build passes all
4,474 `check-feme` cases (15 skipped, 10 unsupported) in 1,154.32 seconds.
The complete public compiler suite passes 6,755/6,755 cases in 3,395.98 seconds.
Both suites run sequentially with one worker and a 900-second per-test timeout;
each launcher verifies FeMe CPU Vulkan Device. Main/package compiler DLL hashes
agree. Logs are `build-rel\w2-v193-check-feme.log` and
`build-rel\w2-v193-public-compiler.log`.

All 6,734 unique required gates match registrations and full-run PASS records,
including all sixteen new null/bounds record controls. All eight accepted
sampler diagnostics pass; shared-layout diagnostics remain empty. No additional
policy exception is introduced. W2 remains open pending its remaining binding,
descriptor/counter, resource/sharing/residency and state/queue acceptance gates.
This shared host was not subjected to residency pressure.

The documented v144/v147 shared-open experiments were revisited, not rerun:
zero private sizes still lead to open, null callbacks are not an opt-out, and
both `E_NOTIMPL` and `E_INVALIDARG` at open remove the device. Changing the error
code or fabricating OOM is not a layout contract or clean refusal. Compatibility
tier zero still promises baseline cross-API sharing, and unsupported cross-node
sharing does not disable same-adapter handles. These limits are now explicit
in the development instructions.

#### Profile v193 mixed-record null and bounds controls

Sixteen additional owned/reference normal/held gates extend the existing
16/32-byte two-view fixture. Owned selects descriptors non-uniformly; stock
uses the explicitly documented branch-selected reference path. Null replaces
one entire UAV: only the eight live even-tagged records remain, null consumes
return all-zero records, snapshots equal eight/zero and final counts zero/zero.
This is not access to a non-null UAV missing its associated counter.

Bounds uses explicit RWStructuredBuffer IncrementCounter/DecrementCounter
indices, avoiding opaque Append/Consume overflow-layout assumptions. Each
two-element view starts at UINT_MAX, reaches seven after eight increments,
and returns to UINT_MAX after eight decrements. Independent tag-set equality,
uniqueness, per-view parity and exact field/padding oracles require precisely
two surviving records per view. Other consumed records must be entirely zero;
every out-of-view payload byte and every counter guard must remain unchanged.
Review strengthened the bounds oracle with disjoint output metadata capturing
all per-lane increment/decrement tickets. Each phase/view must contain UINT_MAX
and zero through six exactly once. Stored tags must own their increment
tickets; consumed records must match their decrement ticket's stored record
or be entirely zero when the captured index is out of view. This prevents
unordered-set equality from hiding a correct value returned to an OOB lane.

Both workloads retain late descriptor copies, reversed consume-heap binding,
full source/output/counter guards, unchanged uploads, replay and held lifetime.
All 34 new/existing record gates pass serially in 50.01 seconds with a
900-second per-test timeout (`build-rel\w2-v193-record-boundaries.log`).
After adding per-lane ticket witnesses, all 34 controls pass again in
128.76 seconds (`build-rel\w2-v193-record-tickets.log`). The main
compiler/runtime is unchanged by the harness refinement. The controls run
with one worker and a 900-second per-test timeout.
Profile v193 adds no feature advertisement or runtime fallback. General
counter/descriptor acceptance, other W2 matrices, foreign layout contracts,
stock planar import parity and isolated-host residency evidence remain open.

#### Profile v192 full regression and inventory validation

The assertions-enabled, sccache-backed, PCH-disabled main build passes all
4,474 `check-feme` cases (15 skipped, 10 unsupported) in 1,030.45 seconds.
The complete public compiler suite passes 6,739/6,739 cases in 2,611.47 seconds.
Both suites run sequentially with one worker and a 900-second per-test timeout,
reducing shared-host contention after the historical v191 timeouts. FeMe CPU
Vulkan Device was verified in each launcher. Main/package compiler DLL hashes
agree. No claim is made about the cause of the earlier nonreproducing timeouts.

All 6,718 unique required profile gates are registered and have exact full-run
PASS records, including the eight indexed-record controls. All eight accepted
sampler diagnostics pass; shared-layout diagnostics remain empty. Logs are
`build-rel\w2-v192-check-feme.log` and
`build-rel\w2-v192-public-compiler.log`.

W2 remains open. These regressions do not establish foreign multi-subresource/
plane layout contracts, stock planar import parity, the remaining binding/
descriptor/counter/resource/state/queue matrices or residency-pressure/priority
evidence from an authorized isolated host. No additional policy exception or
feature advertisement was introduced, and this shared host was not stressed.

#### Profile v192 indexed mixed-record counters and planar recheck

Eight additional SM5.1 owned/reference normal/held gates cover 16/32-byte
records containing uint/uint2/float fields and tagged uint4 padding. Sixteen
lanes append and consume through two nonzero structured views in one payload
allocation, with independent counters at byte offsets 4096 and 8192.
Append snapshots must each equal eight before consume; final counters must
both return to zero. Per-view lane parity, complete unordered tag sets, exact
fields/padding and every unused payload/output/counter byte use scalar oracles.
Uploads remain unchanged through replay and held submission.

Two GPU descriptor heaps begin with null views, receive CPU descriptor copies
after recording and rebind between append and consume. Resources and GPU heaps
remain alive through completion. The consume heap reverses descriptor order and
the shader compensates its index, making stale heap binding observable through
the lane-parity oracle. Owned held cases additionally drop root/PSO/
list/allocator definitions as retained-code hardening; stock controls retain
those definitions. The existing fixture handles both workloads without another
resource/submission implementation.

Owned uses the non-uniform index expression. The initial stock counterparts
fail: counter 0 reaches sixteen and counter 1 stays zero, rather than eight each.
The explicit diagnostic
`--reference-[ordered-]nonuniform-indexed-record-counters [32]` retains this
failure. Positive stock counterparts use branch-selected operations with the
same independent scalar oracles, matching the existing unbounded counter
reference strategy. No non-uniform stock parity or failure-to-success runtime
fallback is claimed. All 18 new/existing positive mixed-record gates pass in
41.69 seconds (`build-rel\w2-v192-record-counters.log`); initial failures and the
diagnostic are retained in `build-rel\w2-v192-record-counters-initial.log` and
`build-rel\w2-v192-reference-nonuniform-records.log`.
After strengthening the rebinding oracle with reversed descriptor order, all
18 positive controls pass in 178.52 seconds
(`build-rel\w2-v192-record-counters-rebinding.log`).

The shared-planar blocker was also rechecked before this work. Stock NV12
imported-resource readback still removes its device (`0x887a0005`), while the
identical original-resource copy passes. An explicit COMMON-to-COPY_SOURCE
transition does not fix import execution; that experimental change was removed.
Logs are `build-rel\w2-v192-reference-planar-baseline.log`,
`build-rel\w2-v192-reference-planar-source.log` and
`build-rel\w2-v192-reference-planar-explicit-state.log`. No sharing exception,
source-copy-as-import claim or system-driver change was introduced. W2 remains
open pending its other acceptance gates, including the foreign layout contract
and authorized isolated-host residency evidence.

#### Profile v191 regression and inventory validation

The assertions-enabled, sccache-backed, PCH-disabled main build passes all
4,474 `check-feme` cases (15 skipped, 10 unsupported) in 894.54 seconds with
one worker and a 900-second per-test timeout. Main and public suites were
sequential; both launchers verified FeMe CPU Vulkan Device. Main/package
compiler DLL hashes agreed before the public run.

The complete public run records 6,729 passes and two timeouts in 3,009.26
seconds with two workers and the original 180-second timeout. The existing
`owned-mirror-float-bc3-srgb-sampler-views` and
`owned-mirror-float-bc6-sfloat-sampler-views` controls stopped during shader
creation, with no numerical failure or removal diagnostic. Both pass an
isolated serial retry in 9.48 seconds total, then five consecutive parallel
retries at the original 180-second timeout (ten more successful processes).
The timeout did not reproduce; its cause is not established. The original
failed full-run log is preserved. These retries are not reported as a clean
6,731/6,731 full run.

Every one of the 6,710 unique required inventory gates is registered and has a
PASS record across the full run and targeted retry. All eight accepted-policy
sampler diagnostics pass; shared-layout diagnostics remain empty. Logs are
`build-rel\w2-v191-check-feme.log`,
`build-rel\w2-v191-public-compiler.log`,
`build-rel\w2-v191-public-timeout-retry.log` and
`build-rel\w2-v191-public-timeout-parallel-retries.log`.

W2 remains open. Foreign multi-subresource/plane contracts or clean public
refusal, stock planar import parity, the remaining admitted binding/descriptor/
counter/resource/state/queue matrices and isolated-host residency-pressure/
priority evidence remain unresolved. No additional policy exception was
introduced, and the shared host was not subjected to memory pressure.

#### Profile v191 cross-wave buffer and groupshared publication

Thirty-two additional owned/reference DXBC/DXIL direct/compute gates use two
five-thread groups with separate buffer regions and per-group shared storage.
Three uniform AllMemoryBarrierWithGroupSync points publish initial values,
finish neighbor reads before overwrites, then publish dependent values.
Independent scalar oracles verify both rounds across the four-lane wave
boundary, exact final state, group isolation and shared publication with null
UAVs. Nonzero bounded views, descriptor copies after recording, heap rebinding,
full-allocation and upload guards, replay and held lifetime remain checked.
Native original-DXIL raising tests cover both raw/structured and typed
publication variants and all three barriers.

The initial matrix passed 24 cases but failed shader creation in all eight
owned DXBC variants: `% 5` caused stock conversion to emit the previously
unraised `dx.op.binaryWithTwoOuts.i32` unsigned-divide opcode. A separately
decoded DXBC reproducer confirmed `udiv`. Raising now reconstructs the original
two-i32 aggregate with unsigned quotient and remainder. A guarded nonzero
divisor prevents LLVM poison/host faults before selecting UINT_MAX for both
zero-divisor results, matching the legacy instruction contract. Focused IR
tests cover variable operands, zero, unsigned high bits and invalid result
shapes. The shader expression is unchanged. The separate portable DXSA-to-LLVM
translator's unsigned-divide gap remains open; that is not the stock-runtime
conversion path used by these public probes.

All 96 lane-owned/contention/publication controls pass together in 18.38 seconds
(`build-rel\w2-v191-buffer-controls.log`), including all eight former failures.
The new divide and existing aggregate raising tests pass, as does the expanded
native shader fixture. This covers uniform group publication, not arbitrary
divergent barriers, device-wide protocols or complete W2 acceptance. No feature
advertisement, bridge/artifact ABI or accepted policy changed.

#### Profile v190 cross-group buffer atomic contention

Thirty-two additional owned/reference DXBC/DXIL direct/compute gates dispatch
two five-thread groups against the same nine destinations in each buffer.
Raw and R32_SINT inputs exercise signed min/max; structured UINT and R32_UINT
inputs exercise unsigned min/max. Add wraps 32-bit values; bitwise operations,
exchange and compare-exchange retain every lane's old result. A successful
comparison excludes the other nine contenders.
An additional compare-store followed by compare-exchange observation requires
all ten lanes to observe the same winning value and the final storage to agree.

The CPU oracle searches legal scalar histories, memoizing executed-lane masks
and, for exchange/CAS, their possible retained values. It checks all ten old
results and the final word, not a presumed scheduler order. Impossible
0xdeadbeef traces must reject. Only validated nondeterministic words enter the
complete allocation/guard comparison. Nulls, bounded nonzero views, late copies,
heap rebinding, three-submit replay and held recording lifetime reuse the
existing fixture; no resource or shader-visible heap is released prematurely.

All 64 new/existing buffer-atomic processes pass
(`build-rel\w2-v190-buffer-atomics.log`). This is cross-group contention
evidence, not a cross-address publication or memory-barrier guarantee.
Feature advertisements, bridge/artifact ABIs and the accepted policy remain
unchanged. W2 remains open pending its other acceptance gates.

#### Profile v189 full regression and inventory validation

The assertions-enabled, sccache-backed, PCH-disabled main build passes all
4,472 `check-feme` cases (15 skipped, 10 unsupported) in 959.32 seconds with
one worker and the 900-second per-test timeout. The complete compiler-backed
public suite passes 6,667/6,667 processes in 1,755.29 seconds with two workers.
The suites were sequential, and FeMe CPU Vulkan Device was verified in each
launching shell. The public package's compiler DLL matched the main build.

All 6,646 unique required inventory gates are registered and have exact
full-run PASS records, including the 32 new buffer-atomic cases. All eight
accepted-policy sampler diagnostics pass; shared-layout diagnostics remain
empty. Logs are `build-rel\w2-v189-check-feme.log` and
`build-rel\w2-v189-public-compiler.log`.

These regressions do not close W2. Foreign multi-subresource/plane contracts
or clean public refusal, stock planar import parity, the remaining admitted
binding/descriptor/counter/resource/state/queue matrices and isolated-host
residency-pressure/priority evidence remain unresolved. No additional policy
exception or feature advertisement was introduced.

#### Profile v189 public buffer atomic execution

Thirty-two required gates reuse the native raw/12-byte structured and typed
R32_SINT/R32_UINT workloads through stock D3D12 on FeMe and reference WARP.
The package finds `split-file` beside the compiler DLL, extracts each existing
fixture's shader and compiles original SM6.0 DXIL; SM5.1 DXBC is compiled from
the same source through the public probe. No shader body is duplicated.

The source fixtures additionally exercise signed and unsigned compare-store
success/failure with observable intermediate values, plus invalid-address
compare-store guards. Both native split-file tests pass across SIMD4/SIMD8,
scalar and AOT, heap and legacy bindings, with exact old/state values and two
repeats. This remains native evidence independently of the public controls.

Public direct and compute queues execute three phases: one nonzero view origin,
a second origin on a different shader-visible heap, then null state views.
Descriptors are copied after recording. Every phase reseeds all three 1,024-byte
allocations and verifies every state/output/padding word against an independent
scalar oracle; the upload is unchanged. Five lanes include a partial final wave.
Ordinary cases replay the same list three times. Held cases verify untouched
readback and an unsignaled completion fence before gate release; owned cases
also drop list/allocator/root/PSO definitions while pending as retention
hardening. Reference cases retain those definitions, and both routes retain
resource and shader-visible heap storage through completion.

All 32 public cases and both native fixtures pass. Logs are
`build-rel\w2-v189-buffer-atomics-final.log` and
`build-rel\w2-v189-native-buffer-atomics.log`. This establishes public
lane-owned 32-bit execution, not inter-thread contention, memory-order/barrier,
64-bit/ROV or complete W2(b) acceptance. Public feature advertisements,
bridge22/artifact20, the null product feature level and the accepted policy
exception are unchanged. W2 remains open.

#### Profile v188 full regression and inventory validation

The complete assertions-enabled, cached, PCH-disabled `check-feme` run passes
4,472 tests (15 skipped, 10 unsupported) in 1,049.86 seconds with one worker
and the 900-second per-test timeout. The complete compiler-backed public
suite passes 6,635/6,635 processes in 1,195.52 seconds with two workers.
FeMe CPU Vulkan Device was verified in each launching shell, and the two
full suites were not run concurrently.

All 6,614 unique required inventory gates are registered and match passing
public processes. This includes 34 separate-process sharing controls and
six distinctly named stock planar source-copy oracles. All eight accepted-
policy sampler mismatch diagnostics also pass; the shared-layout diagnostic
list remains empty. Logs are `build-rel\w2-v188-check-feme.log` and
`build-rel\w2-v188-public-compiler.log`.

The 46 new required gates since v186 do not close W2. Unknown foreign
multi-subresource and plane layouts still need verified contracts or truly
clean refusal. Broader admitted binding/descriptor/counter/atomic, resource/
view/format and state/queue acceptance remains, and residency pressure and
priority ordering require an authorized isolated environment, not this
shared developer host. Bridge22/artifact20, public feature advertisements
and the null product feature level are unchanged. No new acceptance
exception or system-driver/configuration change was introduced.

#### Profile v188 explicit shared plane layouts

The versioned storage requirement now also includes single-mip nonarray
NV12, P010 and P016 textures. Their two explicit plane records must be
transported just as array/mip records are; base pitch is not a plane layout
contract. The existing metadata reader already validates plane-specific
minimum pitches, element alignment, slice extents and nonoverlap. Every
committed texture of these formats now reserves the same extra 64 KiB,
including nonshared resources because sharing choice is absent at creation.
The KMD ABI, metadata version, bridge and artifact revisions are unchanged.

Six owned same-process and six owned separate-process controls cover scalar
and two-layer textures in all three formats. Every plane/layer carries a
distinct byte pattern, complete staging padding/guards are checked and
imported readback executes twice after exporter/handle release. Transfer
footprints use their actual public row pitches (512 bytes for these planar
controls), not the earlier single-plane fixture's fixed 256-byte pitch.
Six native planar shapes additionally test 13 malformed metadata variants
each, exact plane/layer geometry, storage preservation and hidden metadata.

The equivalent stock imported-resource controls remove the device at
readback (`0x887a0005`). Retaining the exporter does not fix that failure.
An isolated A/B test with the same shared resource, handle/open operation
and copy locations passes when reading the original resource instead.
Debug-layer output contains no invalid-copy diagnostic. The retained
reproducer is `warp-compiler-harness --reference-shared-texture-layout nv12`
(also p010/p016, with optional `-array` suffix).
Six required `reference-shared-texture-source-*` controls explicitly read
the original resource as an independent transfer oracle, not as evidence
of stock import parity. No removal diagnostic is counted as clean rejection
or a new W2 policy exception.

The native compiler/DDI fixture and 89 sharing/planar/bounded-residency
processes pass (`build-rel\w2-v188-sharing-final.log`). Reference failures and
the A/B isolation are recorded in `build-rel\w2-v188-sharing-planar.log`,
`build-rel\w2-v188-reference-planar-debug.log`,
`build-rel\w2-v188-reference-planar-retained.log` and
`build-rel\w2-v188-reference-planar-original.log`. Foreign planar layout and
general multi-subresource cross-UMD interoperability remain W2 blockers.

#### Profile v187 separate-process texture sharing

Twenty-eight required controls launch the same public probe executable as
an independently selected owned or stock-runtime consumer. Named resource
handles carry no process-local pointers. Bounded import/release events ensure
the importer is live before the producer drops its resource, recorded list,
allocator and exported handle, and ensure the consumer's first read occurs
after release. Consumer exit status includes its own module selection and,
on FeMe, compiler provenance and exact lifecycle, heap/residency and native
copy audits. Both staging allocations retain complete 16,384-byte data/guard
checks; imported-resource readback executes twice.

Owned-to-owned and stock-to-stock R32_UINT mip chains, 1D/2D arrays and
volumes pass. Single-mip nonarray R32_UINT and RGBA8_UNORM 1D/2D textures
and BC1_UNORM 2D textures pass all four producer-consumer combinations.
The stock-to-FeMe BC1 case exposed the import-permissions bug below.
All 46 selected old/new sharing controls and the native compiler/DDI fixture
pass. Multi-subresource cross-UMD compatibility, other formats/planes and
clean refusal of unknown foreign layouts remain unproven; W2 is not closed.

#### Foreign BC1 allocation permissions

The separate-process stock-to-FeMe BC1 control exposed a real import failure:
stock WARP exports an 8x8 BC1_UNORM allocation with pitch 16, size 65,536
and both SRV/UAV allocation binding bits, even though BC formats cannot be
UAV resources. Reconstructing the resource's flags literally rejected the
import and removed the consumer device. Imports now restrict compressed
formats to their supported resource permissions rather than admitting that
extra allocation permission. Pitch and mapping validation remain unchanged.

The native fixture covers this exact allocation description, invalid pitches,
payload preservation, and rejection of initial or transitioned UAV state.
The native compiler/DDI fixture and all 46 selected same-process, separate-
process and cross-UMD sharing controls pass, including the formerly failing
stock-to-FeMe BC1 control. The new public registrations are recorded with
profile v187 above; this does not establish other foreign layout contracts.

#### Profile v186 final regression and inventory validation

The full `check-feme` passes 4,472 tests (15 skipped, 10 unsupported) in
1,041.85 seconds with caching, assertions, PCH disabled, one worker and the
900-second per-test timeout. The final complete compiler-backed public run
passes 6,589/6,589 in 1,226.17 seconds with two workers, after correcting the
removal-control synchronization described below. FeMe CPU Vulkan Device was
verified in each launching shell. Logs are `build-rel\w2-v186-check-feme.log`
and `build-rel\w2-v186-public-compiler-final.log`.

All 6,568 unique required inventory gates are registered and match passing
processes, including the eight shared-layout execution gates. Their former
removal diagnostics are retired; all eight accepted-policy static-sampler
diagnostics remain and pass. Bridge22/artifact20 and the null product feature
level are unchanged. W2 remains in progress: this evidence does not close
unknown foreign-layout, broader interoperability, binding/descriptor,
resource/residency or state/queue acceptance.

#### Waiting for device-removal fence progress

The first v186 full main run passes 4,472 tests (15 skipped, 10 unsupported)
in 1,041.85 seconds. Its subsequent public run passes 6,588/6,589: a comparison
sampler held-queue failure control observes the expected removal reason but
checks the fence removal sentinel immediately after normal queued completion.
The isolated case passes, exposing the asynchronous ordering assumption rather
than a shared-layout data mismatch.

Root-promise invalid-access controls now arm completion for UINT64_MAX on both
the failing queue and a held sibling, instead of treating the normal queued
value as removal completion. They retain the exact removal reason, sentinel,
source and skipped-copy guard assertions and the existing timeout. All 52
invalid-access controls pass; the previously failing case also passes ten
complete repetitions. No sleeps, relaxed expectations or automatic retries
were added.

#### Versioned storage for shared mip/array/volume layouts

Profile v186 establishes an executable FeMe layout transport without changing
the 96-byte WARP KMD private-data ABI. A bounded two-allocation experiment
(original texture plus a standard buffer for metadata) returned E_INVALIDARG
from allocation for all four owned shapes and removed the device during shared
creation. The four reference controls passed. That experiment was removed;
its local log is `build-rel\w2-shared-layout-two-allocations.log`.

An explicitly enlarged original allocation did retain a tag across export/open
for all four shapes. The implementation now reserves an additional 64 KiB after
the public heap, writes a pointer-free versioned description and complete
mip/row/slice layouts there, and validates mapping, metadata and overflow-safe
resource bounds before publishing imports. This is allocated private storage,
not inferred padding. Unknown foreign layouts are not assumed to be FeMe.
Because sharing choice is absent from the creation DDI, all committed
mip/array/volume textures currently incur the extra storage.

Eight owned/reference execution gates replace the earlier shared-layout removal
diagnostics. Every R32_UINT mip/layer/depth slice round-trips with complete
staging padding/guards, exporter and handle release, and repeated readback.
All eighteen selected texture-sharing controls and the native compute/DDI
fixture pass. Native cases cover three resource dimensions, thirteen malformed
header/geometry variants each, balanced failure cleanup, preserved payloads,
explicit subresource pitches and exclusion of metadata from resource access.
The local public log is `build-rel\w2-v186-sharing.log`.

This advances shared resources, not W2 closure. Broader format/plane,
cross-process/cross-UMD and unknown-layout clean-refusal acceptance remain open,
alongside the other W2 gates. Advertisements and the accepted sampler-only
exception are unchanged.

#### Profile v185 full regression and inventory validation

The cached, assertions-enabled, PCH-disabled full `check-feme` passes 4,472
tests, with 15 skipped and 10 unsupported, in 1,592.38 seconds. One worker and
a 900-second per-test timeout were used after verifying FeMe CPU Vulkan Device
in the launching shell. The local log is `build-rel\w2-v185-check-feme.log`.

The complete compiler-backed public selection then passes 6,589/6,589 in
2,394.19 seconds with two workers, including all 336 promise controls and all
52 new comparison/finite-array/finite-buffer controls. Vulkan identity was
verified again before that run. The local log is
`build-rel\w2-v185-public-compiler.log`.

The generated v185/bridge22/artifact20 inventory has 6,560 unique required
gates, all registered and matched to passing public processes. All eight
shared-layout and eight static-sampler mismatch diagnostics also pass their
documented outcomes; they are not clean-refusal or successful execution
evidence. Product feature level remains null and W2 remains in progress.
Broader sharing still needs a verified layout/metadata contract or clean public
admission/refusal. Other binding/promise, descriptor/counter/atomic,
resource/residency and state/queue acceptance gates remain open.

#### Finite typed/structured buffer data promises

Profile v185 adds sixteen owned/reference finite Root Signature 1.1 controls
for typed R32_UINT and 12-byte structured SRV/UAV arrays, with 300 static
descriptors alongside CBVs, sampled images and 2048 samplers. Original DXIL
uses bounded declarations for these finite tables; the existing unbounded
fixtures retain their unsized declarations.

Both DATA_STATIC and DATA_STATIC_WHILE_SET_AT_EXECUTE controls pass with
nonzero view origins, all three structured components, independent resource and
sampler heap rebinding, typed nulls, complete output guards, replay and held
execution. Static sampled-image initialization is recorded once before
binding; native heap, residency, dispatch and copy audits include the finite
buffer variants. The shader reads these buffer views; this is not new UAV
write/atomic coverage. Production behavior and advertisements are unchanged.

The wider promise regression exposed an unordered-dispatch hazard in the new
five-dispatch buffer fixture: the final output words overlapped the first
extra-input record. Finite typed/structured input records now start beyond
every output range, retaining 12-byte structured alignment and both records
inside the guarded allocation. Five complete repetitions pass all eighty
owned/reference processes without introducing an artificial ordering dependency.

#### Finite array-SRV data promises

Profile v184 adds sixteen owned/reference finite Root Signature 1.1 controls
for singleton Texture1DArray/Texture2DArray SRVs selecting physical layers one
and two. DATA_STATIC and DATA_STATIC_WHILE_SET_AT_EXECUTE retain their separate
initialization and replay contracts. Original DXIL samples and loads the live
layer and checks view-relative out-of-bounds loads, beside volatile UAV writes,
independent resource/sampler heap rebinding, nulls and complete guards.

The upload layout keeps all three sampled source layers disjoint from the UAV
initialization footprints. Static initialization copies all sampled layers
before binding; replay/held lifetime and exact native copy counts account for
the three-layer initialization. All sixteen processes pass. Production driver,
bridge/ABI, public advertisements and the accepted policy remain unchanged.

#### Public mixed point/linear comparison-sampler promises

Profile v183 adds twenty owned/reference processes for mixed point/linear
LESS/GREATER comparison sampler arrays through slot 2047. Original DXIL
SampleCmpLevelZero is scaled by four so independent integer oracles distinguish
exact quarter-weight PCF at interior and border coordinates. Opposing adjacent
texels vary between permitted replays. Unbounded Root Signature 1.0/1.1 and
finite static/static-while-set Root Signature 1.1 cases retain live descriptor
updates, independent heap rebinding, nulls, complete source/output guards and
held recording lifetime. Owned wrong-mode controls retain both the dormant
descriptor positive case and accessed failure/two-queue wakeup behavior.
All twenty processes pass; no production implementation, compiler bridge,
artifact ABI, feature-level advertisement or acceptance exception changed.

A preceding bounded experiment tested point/linear min/max filters with
independent scalar oracles. All eight reference controls passed; the current
owned FL11_0 route reported DXGI_ERROR_INVALID_CALL at sampler creation.
The [Microsoft feature-level table](https://learn.microsoft.com/en-us/windows/win32/direct3d12/hardware-feature-levels)
excludes min/max filters at FL11_0. Those experimental probe changes were
removed instead of raising feature-level advertisements or treating private
bridge execution as public support. The local experimental log is
`build-rel\w2-v183-reduction.log`.

#### Profile v182 full regression and inventory validation

The cached, assertions-enabled, PCH-disabled full `check-feme` passes 4,472
tests, with 15 skipped and 10 unsupported, in 1,209.90 seconds. FeMe CPU Vulkan
Device was verified in the launching shell; one worker and a 900-second per-test
timeout were used. The local log is `build-rel\w2-v182-check-feme.log`.

The complete compiler-backed public selection passes 6,537/6,537 in 1,308.90
seconds with two workers. Its local log is
`build-rel\w2-v182-public-compiler.log`. This includes the existing dimensional
typed/typeless image, sampler, buffer, binding/promise, counter/atomic, copy,
query/predication, fence/removal and residency controls, the new 1D imports and
direct/compute batch splits, and all sixteen retained diagnostic processes.
Those diagnostics still check the documented failure outcomes, not successful
execution or clean refusal.

The generated v182/bridge22/artifact20 inventory parses, has 6,508 unique
registered required gates, and all names match passing processes in that public
run. All twelve new sharing/batch-split gates and both eight-process diagnostic
lists are present and pass. Product feature level remains null and W2 remains
in progress: this validates the complete existing internal headless suite,
not the unwritten acceptance matrices or the failing broader-sharing contract.

#### Multi-list split transitions within one execution batch

Profile v182 adds eight owned/reference controls for paired texture transitions
across two lists in a single ExecuteCommandLists call, on direct and compute
queues. Upload and BEGIN execute in the first list, matching END and original
DXIL dispatch in the second. Normal cases replay the END list with fresh BEGIN
lists, including live descriptor updates and nulls. Held cases submit the whole
batch behind a fence, check untouched readback, release both list/allocator
pairs and CPU descriptors, then execute and compare complete source/output guards.
The existing same-list and cross-submission controls are unchanged. All 16 split
controls pass. This adds public state/queue acceptance evidence without changing
production state behavior or claiming complete W2(d) acceptance.

#### Shared nonarray 1D texture imports

Profile v181 extends the validated original-allocation import path to
single-mip nonarray Texture1D. With one row and one slice, the original
allocation pitch completely describes storage; no array, mip or volume stride
is inferred. The same pitch alignment, overflow, logical-span and allocation
bounds checks apply to 1D and 2D. Native controls exercise padded 1D/2D mappings,
malformed pitches, untouched original bytes and balanced locks.

Four new owned/reference R32_UINT and RGBA8_UNORM 1D controls verify exported
shape, exact guarded readback after exporter/handle release and replay.
All 23 selected sharing controls/diagnostics and the native compute/DDI fixture
pass. The former isolated unsupported-1D diagnostic now tests a 1D array;
the eight unsupported-layout diagnostics remain explicitly failure diagnostics.

A separate bounded admission investigation observed optimization flags 0x1
at shared-texture creation, 0x9 during import and 0x3 for an ordinary UAV
texture. DETERMINISTIC is therefore not a demonstrated selective shared-creation
hook. Returning a zero-size allocation description on the deterministic mip
query did not prevent successful creation/export followed by import removal.
That experiment and all temporary tracing were removed. Broader sharing remains
an unresolved W2(c) gate; the accepted static-sampler exception is unchanged.

#### Public compute-root admission and shared-layout diagnostics

Profile v180 expands the owned/reference compute-root matrix to 90
positive/negative PSO checks per process. UAV arrays now check wrong registers,
short ranges, register spaces, descriptor classes and graphics-only visibility
with a matching positive control. Ordinary/comparison descriptor-table samplers
check registers, spaces, classes and visibility alongside the existing static
sampler controls. Root Signature 1.0/1.1 rejection cases return E_INVALIDARG
without removal; matching cases create pipelines and balance 28 owned native
shader/pipeline lifetimes including device initialization. These are admission
checks, not execution evidence. All ten root and static-filter diagnostic
processes pass; the accepted filter-mode exception is unchanged.

Eight additional isolated sharing diagnostics cover mipmapped 2D textures,
2D arrays, 1D textures and volumes. Stock WARP imports each shape unchanged;
FeMe returns DXGI_ERROR_DEVICE_REMOVED (0x887a0005), reports
DXGI_ERROR_DRIVER_INTERNAL_ERROR (0x887a0020), creates no imported resource and
balances all allocations/mappings. No data transfers are claimed.

A bounded refusal experiment returned normal heap/resource private sizes for
unsupported shapes and then DXGI_ERROR_UNSUPPORTED (0x887a0004) from
OpenHeapAndResource. Temporary tracing confirmed that exact callback result;
public OpenSharedHandle still returned removal/internal-error. All production
changes and tracing from this experiment were removed. The pinned creation
and allocation-info descriptors do not expose the application's sharing choice,
so rejecting all such resources there would also remove valid unshared
resource support. A selective clean creation gate is not established by that
route.

This leaves an actual W2(c) acceptance failure, not another accepted exception:
broader sharing still needs a verified layout contract or a measured clean
public refusal. Do not infer layouts from base pitch/total size, classify
removal as refusal, or count these passing diagnostics as gate completion.

#### Profile v179 full regression validation

The cached, assertions-enabled, PCH-disabled full `check-feme` passes 4,472
tests, with 15 skipped and 10 unsupported. FeMe CPU Vulkan Device was verified
in the launching shell; one worker and a 900-second per-test timeout were used.
The run took 947.57 seconds; its local log is
`build-rel\w2-v179-check-feme.log`. This includes the typed-clear packing and
native compute/DDI fixture. Subsequent v180 changes extend standalone public
admission probes and documentation, not the production compiler/DDI code.

The final v180 standalone selection passes 1,041/1,041: 908 clear/raw-vector
controls, 104 prior narrow/wide typed image-view controls, two root-admission
processes, eleven working sharing controls and sixteen diagnostic processes.
Those diagnostics check known failure outcomes, not successful W2 acceptance.
The generated inventory parses and retains the in-progress profile and null
product feature level.

#### Structured UAV clears and counter preservation

Profile v179 admits structured UINT UAV clears. Like raw clears, they repeat
only the first input DWORD, without modifying an associated counter. The
descriptor's FirstElement and NumElements still use the structure stride, but
clear rectangle X coordinates are DWORD-relative inside that byte range.
A stock-WARP control caught the initially structure-relative rectangle oracle;
the existing checked DWORD execution path supplies the required behavior.

Forty owned/reference controls cover direct/compute queues and
4/12/16/32/2048-byte strides, both ordinary and held execution. A counter placed
after the data in the same allocation retains its distinct seed; complete
surrounding allocation and readback guards are checked. All controls replay,
release CPU descriptors before submission and verify predication. Held controls
check unchanged readback before opening the queue gate; FeMe additionally
releases the list and allocator while held to test owned snapshot retention.
The complete clear/raw-vector selection passes 908/908.

#### Typed UAV clears across admitted formats

Profile v178 extends UINT UAV clears to all 26 admitted typed formats and
FLOAT clears to the eight admitted FLOAT/UNORM formats, on typed buffers and
1D/1D-array/2D/2D-array/3D views. UINT clears retain the low bits of each
channel, including integer and floating-point views, without numeric
conversion or integer saturation. FLOAT packing reuses the shared graphics
clear conversion; normalized NaNs become zero before conversion.

Bridge22 adds a checked POD texel-packing export without changing artifact20.
Native packing controls independently check narrow signed bits, UNORM
clamping/rounding, FP16 representation and rejected inputs. Command-list
snapshots retain both the packed value and its element width; omitting the
latter initially made replay use the scalar DWORD width and was caught by
the public matrix.

All 816 new owned/reference format/API/dimension controls pass. Together with
the prior image/raw clear and raw-vector controls, the selection passes
868/868. The native compute/DDI fixture also passes. Oracles use independent
FP16 and UNORM byte patterns, nontrivial per-channel UINT bits, nonzero views,
rectangle overlays, predication, CPU-descriptor release, replay and complete
readback guards. Structured clears and the remaining W2 gates stay open.

#### Profile v177 regression validation

The final owned/reference selection passes 73/73 public tests: shared
buffers/heaps/textures, dimensional image clears, raw clears/vector loads,
compute-root validation and the eight isolated static-sampler diagnostics.
At the time of this run, those diagnostics established the rejection-policy
blocker addressed by the subsequent acceptance decision above; they do not
establish clean refusal. Generated profile v177 parses, registers all 46
texture-sharing/image-clear gate names, and retains the in-progress profile
and null product feature level.

The full cached, assertions-enabled, PCH-disabled `check-feme` passes 4,472
tests, with 15 skipped and 10 unsupported, using one worker and a 900-second
per-test timeout. FeMe CPU Vulkan Device was verified in the launching shell.
The run took 1,207.91 seconds; its local log is
`build-rel\w2-v177-check-feme.log`. Diff-scoped checkout clang-format and Git
whitespace checks pass. These results validate the incremental features, not
the remaining W2(a)-(d) acceptance gates.

#### Scalar UAV clears across admitted texture dimensions

Profile v177 extends R32_FLOAT and R32_UINT UAV clears to 1D, 1D-array,
scalar 2D and 3D views, retaining the existing 2D-array path. Volume clears
start at FirstWSlice and stop at WSize, independently of the full-mip
shader depth bound. Checked resource spans include only the selected slices;
rectangles continue to apply in view-relative X/Y coordinates.

Thirty-two new owned/reference controls cover both clear types and direct/
compute queues. They clear a nonzero mip, overlay overlapping rectangles on
a selected layer or bounded W range, suppress a predicated clear, release the
CPU descriptor heap, and replay with exact texel and transfer-padding checks.
The selected image, raw-clear and vector-load regression matrix passes all
52 cases.
Other typed clear formats and buffer view classes remain W2(b) work.

#### Shared single-mip 2D texture imports

Profile v176 extends the existing runtime-opened KMD allocation path to
single-mip nonarray 2D textures. Import validates dimensions, format, binding
permissions and physical pitch before locking, preserves original padded
rows, and checks logical texture storage independently of allocation padding.
Texture UAV permissions are now retained in exported allocation metadata too.
Buffers retain their existing import rules.

Six public owned/reference controls round-trip R32_UINT, RGBA8_UNORM and
BC1_UNORM after releasing the shared handle and exporter. They compare every
readback byte, including transfer padding and guards, on two completed
executions. Together with the existing buffer/heap controls, all eleven
selected public tests pass. The native compiler/DDI fixture additionally checks
short, misaligned and overflowing imported row pitches, preserved padded
storage and balanced allocation ownership; its existing compute test passes.
Other shared texture dimensions, arrays, mip chains, planes and cross-process/
cross-UMD interoperability remain W2(c) work. This does not close W2.

An attempted extension used a 32-byte versioned UMD layout description in
`D3D12DDICB_ALLOCATE_0022` per-resource private data, leaving the 96-byte KMD
allocation ABI unchanged. All three owned texture controls instead failed
`CreateCommittedResource` with `DXGI_ERROR_DEVICE_REMOVED`, before export.
The experimental exporter/importer and metadata structure were removed.
The DDI's optional private-data fields alone do not provide a usable layout
channel on the measured route. Base pitch and page-rounded allocation size
cannot safely identify general array/mip/volume storage; guessing a foreign
layout or changing the existing KMD ABI is not an acceptable replacement.

#### Static sampler filter-mode runtime-policy blocker

On 2026-12-02, profile v175 adds eight isolated stock-runtime diagnostics:
`os-routed-warp-compiler-{owned,reference}-static-sampler-mismatch-`
`{regular,comparison}-{1.0,1.1}`. The regular shader uses a comparison static
filter; the comparison shader uses a regular static filter. Registers, spaces,
visibility, resource tables and shader inputs otherwise match. These original
SM5.1 shaders compile through inbox conversion on the owned path. No mismatched
PSO is dispatched.

All four reference controls create the PSO with `S_OK` and retain a healthy
device. All four owned controls observe `DXGI_ERROR_DEVICE_REMOVED` from public
PSO creation, `DXGI_ERROR_DRIVER_INTERNAL_ERROR` from
`GetDeviceRemovedReason`, and the exact `pfnCalcPrivatePipelineStateSize`
diagnostic. Each owned process checks three compiled shader lifetimes, two
initialization pipeline lifetimes, no pipeline for the rejected application
shader, the usual KMD allocation lifecycle, and zero remaining objects at
device destruction. Both existing public compute-root validation controls
still pass, separately requiring clean `E_INVALIDARG` for their invalid cases.

A temporary implementation deferred compute root compatibility checking from
pipeline sizing to `pfnCreatePipelineState`. Native retained-root/DDI tests
passed, but returning `E_INVALIDARG` from that HRESULT-bearing callback still
produced public device removal. The attempt was removed rather than presented
as a fix. Inspection of the local runtime reference's DDI error-policy
declarations confirms that pipeline creation permits out-of-memory failure,
not arbitrary invalid-argument failure. No runtime source was copied or
changed, no failure was disguised as out-of-memory, and no system binary was
replaced.

This was a blocked W2(a) acceptance requirement before the accepted option 2
decision above, not a new working feature or positive mismatched-sampler
execution evidence. Clean filter-mode rejection cannot be claimed from either
measured callback. The accepted decision excludes this case from W2's
clean-refusal guarantee; the remaining W2 gates are unchanged. The generated
inventory names these diagnostics separately from clean root-validation
coverage. All ten selected public controls passed on the native ARM64 Windows
VM with SDK 10.0.26100.0, including the final formatted probe. The generated
v175 inventory parses as JSON and all eight named diagnostic tests exist.
The full assertions-enabled, sccache-backed, PCH-disabled `check-feme` passes
4,472 tests, with 15 skipped and 10 unsupported, using one worker and the
verified `FeMe CPU Vulkan Device`. Diff-scoped clang-format and Git whitespace
checks pass. No W2 milestone or sub-milestone is marked complete.

#### Public descriptor-table aliases, unbounded texture UAVs and comparison samplers

The shared root-binding parser now permits same-type descriptor ranges to share
physical table offsets at distinct shader registers or spaces. It still rejects
cross-type physical overlap and overlapping visible shader registers. Before the
fix, stock WARP executed the original DXIL on Root Signatures 1.0 and 1.1 but
FeMe rejected the valid root at pipeline creation. Owned/reference tests
exercise the aliased SRV with live heap updates, nulls, guarded replay and held
recording lifetime.

The unbounded R32_UINT 2D UAV controls load and store across two live mip
views. Later dispatches read GPU-written texels behind UAV barriers; the
oracle checks both mip readbacks, padding, source guards and null operations.
The unbounded comparison sampler controls use point `SampleCmpLevelZero`
with LESS/GREATER, texel and border comparisons, separate resource/sampler
heap rebinding, replay and held ownership. An owned-only control keeps a
wrong-mode sampler at an unused slot; selecting one at slot 2047 instead
fails after two dispatches, skips the final readback copy, and wakes both
queues in the never-opened secondary-queue case.

All 136 public promise cases, including eight alias cases and 24 new
unbounded-image/comparison cases, passed on Windows ARM64 build 26300 with SDK
10.0.26100.0. All 31 root-binding planner unit tests passed.

These are W2(a)/W2(b) slices, not general root/volatility, counter-array,
format, resource or synchronization conformance.

#### Live heap mapping validation

Map and unmap now pin the per-device pageable registry and verify heap
membership before using private storage. Native tests cover invalid handles,
unchanged map outputs and unmap error reporting. A failed deallocation still
keeps the allocation registered for cleanup retry, but a successful unlock
prevents subsequent maps. This hardens W2(c) mapping without changing public
resource admission or general residency support.

#### Public unbounded typed and structured buffer kinds

The existing all-class unbounded workload now also compiles original DXIL
for `Buffer<uint>`/`RWBuffer<uint>` and
`StructuredBuffer<uint3>`/`RWStructuredBuffer<uint3>`. Native views use
R32_UINT or UNKNOWN with an actual 12-byte stride, independently of raw
buffer preparation. Nonzero first elements, all three distinctly weighted
components, non-uniform indices through299 and GPU-copied UAV input markers
are checked against the source-based scalar oracle.

The two added kinds retain Root Signature1.0/1.1 owned/reference execution,
independent resource/sampler heaps, legal post-record replacement,
guaranteed SRV OOB defaults, nulls, full guards, fresh replay and held
recording lifetime. Their owned wrong-class and never-opened secondary
queue failure controls also pass. All **104** promise controls pass,
adding24 required gates in inventory v116. Image-UAV/counter arrays,
remaining dimension/format and data-promise cases and complete root
validation still keep W2 open.

#### Public descriptor-failure propagation to a held queue

Two additional ordinary/ordered owned controls submit the retained root-promise
workload to a second compute queue behind its own never-opened fence gate,
then trigger the accessed wrong-class descriptor on the primary queue.
Both completion events must wake at `UINT64_MAX`; source and skipped-copy
readback guards and the one-dispatch/two-copy audit must still match.
The successful path never CPU-signals the secondary gate, so clean native
queue/device teardown under the test timeout proves failure propagation,
not cleanup-assisted execution.

The two new controls pass with a 30-second per-test bound, and all **80**
finite/unbounded/failure promise controls pass together. Inventory v115
requires the two additional gates. No native driver change was needed:
the existing stock-runtime/KMD removal path retires the held queue.
Other removal sources, shader timeouts and the remaining W2 state/query/
resource/binding acceptance stay open.

#### Public invalid unbounded descriptor execution

Two owned-only ordinary/ordered controls replace the actively selected CBV
at unbounded index299 in the second resource heap with a valid raw UAV after
recording. The first dispatch completes; the accessed wrong-class descriptor
in the next dispatch reports `E_INVALIDARG` through the owned execution path.
Stock D3D12 translates that asynchronous error into
`DXGI_ERROR_DRIVER_INTERNAL_ERROR` and completes the public fence at
`UINT64_MAX`. The controls explicitly require that reason and event progress,
not merely any failed HRESULT.

Persistent mappings established before submission prove the entire upload
source is unchanged and the final readback copy was skipped. Audits require
one successfully completed dispatch, exactly two initialization copies,
balanced native code/allocation/recording lifetimes and clean device teardown.
The ordered control releases recording/code/CPU-heaps while work is held.
The invalid access is deliberately not run on reference WARP.

All **78** finite/unbounded promise gates pass, and the two invalid controls
pass sixteen additional ordinary/held repetitions. Before this addition,
the complete **5295-control** v113 compiler OS matrix passed, as did
assertions-enabled cached PCH-disabled `check-feme` (**4471 passed,
15 skipped, 10 unsupported**) with FeMe Vulkan identity verified in the
launching shell. Inventory v114 requires the two additional failure gates.
Other descriptor kinds, cross-queue failure wakeups and the remaining W2
resource/binding/synchronization acceptance are still open.

#### Count-sized static samplers and serialized root layouts

Static sampler storage now follows declared counts through native root
serialization/ownership, list state, recorded dispatches and deep submission
snapshots instead of incorrectly sharing the 64-root-parameter budget.
Native serialization and retained compiler root validation also remove
their unrelated 64 KiB root-blob caps while preserving the checked 32-bit
byte-size ABI and actual 64-DWORD root-argument limit.

The public regression declares **2033 static samplers** and deliberately
places the two used scalar samplers in the last storage rows. It retains
the existing texture workload's complete source/output/footprint guards,
live copied views, null images, fresh replay and queue-held recording/code
lifetime. All four owned/reference ordinary/ordered controls pass.
Native controls admit 2032 and 2033 declarations, reject a late duplicate
without changing private storage, and validate the greater-than-64-KiB
serialized layout against a retained shader. A malformed large-span test
now provides the actual declared input storage rather than passing a
three-byte allocation with a fictitious 65537-byte length.

The documented 2032 limit concerns **unique live sampler states**, not
declaration count. An isolated stock-WARP experiment additionally accepts
2033/2048/2049 declarations. The persistent public fixture uses only two
distinct states; it does not claim general sampler-budget exhaustion
coverage. Inventory v113 requires the four controls. Broader root validation,
other binding/resource/synchronization gates and W2 remain open.

Inventory v119 adds owned and reference 1.0/1.1 cross-root budget controls.
FeMe accounts for unique sampler states across all live roots on a device,
independent of register, space and visibility. At 2032 distinct live states
a new state fails with `E_OUTOFMEMORY`; the public device remains usable.
Duplicate roots retain the shared state until the last reference is released.
A creation that requests two new states with one slot left rolls back its
partial reservation; native controls also check untouched private output.
Stock WARP passed the within-limit controls and admitted a 2033rd distinct
state in a separate experiment, so its exhaustion behavior is not used as
an oracle. Returning `E_INVALIDARG` from the create DDI instead caused public
device removal on the tested runtime.

The v119 unbounded-counter probes exercise SM 5.1 increment, decrement,
append and consume at slots 0 and 299, including exact counter and payload
guards, post-record descriptor copies, null replacement, replay and held
recordings. Stock WARP did not consistently select the right counter with
the single non-uniformly indexed operation, so reference probes select
between two operations in a branch and retain the same scalar readback
checks. Inventory v120 adds twelve corresponding DXIL controls. The same
stock reference limitation reproduced with DXIL. All 40 finite and unbounded
counter controls pass with the branch-selected reference fixtures.

The public reserved-buffer probe verifies the unsupported tiled-resource
tier, `E_INVALIDARG`, null output and an unremoved device. Allocation info,
GPU virtual address and KMD allocation handle queries also reject stale
or foreign private resource handles via the per-device registry. Shared
committed buffers still create and export handles through the stock runtime;
reopening one caused `DXGI_ERROR_DEVICE_REMOVED` with a
`DXGI_ERROR_DRIVER_INTERNAL_ERROR` reason. Neither removing the WARP
allocation sharing bit nor returning `DXGI_ERROR_UNSUPPORTED` from an
explicit import DDI avoided this. Shared resources remain open under W2(c).
The public runtime reports `TEXTURE2D` for NV12, but a committed NV12
texture reaches the unsupported allocation-info DDI and removes the device.
This is not a clean planar-resource admission constraint; W2(c) still
requires planar support or a supported way to reject it.
Inventory v121 records zero advertised 4x quality levels for RGBA8 and
clean `E_INVALIDARG` on creation. It adds 1D R32_UINT UAVs to the unbounded
image matrix using the same two mip levels, slot 299, UAV ordering
and exact readback checks as 2D. All 24 image controls and the 4x MSAA
rejection control passed.
Inventory v122 adds owned and reference public residency controls. They
evict a committed upload buffer, request high priority and enqueue it with
`DENY_OVERBUDGET`. After the completion fence, the DXGI local budget is
nonzero and every logical buffer byte and its GPU address match the original.
This tests the in-budget path, not over-budget refusal, eviction ordering
under pressure or reservations.
Inventory v123 adds the copy-to-direct placed-buffer handoff. A copy queue
activates and fills two DEFAULT-heap placements from distinct upload
patterns. The direct queue waits on the producer fence without a CPU
wait, switches the overlapping alias, and reads both patterns. Both
owned and stock WARP pass, with four native copies and balanced owned
allocations. The same-queue mapped-upload controls also remain passing.

Inventory v124 adds the stock WARP control for the public fence fixture
and extends both routes with two independent fences and simultaneous ANY
and ALL event registrations. A queue signal completes ANY only; a CPU
signal on the other fence completes ALL. The existing future-wait and
decreasing-value checks also pass on both routes.

Inventory v125 verifies public compute PSO validation on root signature
1.0 and 1.1 with the same SM 5.1 shader. Both routes reject a shifted or
short raw SRV range, wrong space, wrong descriptor class, and pixel-only
visibility with `E_INVALIDARG` and no removal. Each version then
creates a compatible PSO. The owned audit sees only the successful
cases reach native shader and pipeline creation; these are public
runtime checks, not replacements for the retained-shader DDI tests.

Inventory v126 adds eight public finite image table controls. They use
static descriptors for raw SRVs, CBVs, sampled images, writable
`R32_UINT Texture2D` views and regular samplers. `DATA_STATIC` inputs
remain unchanged from recording onward; the sampled image is uploaded
and completed before recording. `DATA_STATIC_WHILE_SET_AT_EXECUTE`
inputs vary between replays, with the GPU upload recorded before the
binding. The UAV range uses volatile data for ordered GPU writes. Both
routes verify heap rebinding, null slots, exact image/output/source
readbacks, replay and held execution.

Inventory v127 extends the owned/reference budgeted residency controls.
Both verify a bounded 64 KiB increase in DXGI local reservation, exact
completion of `EnqueueMakeResident` under `DENY_OVERBUDGET`, restoration
of the initial reservation, and preservation of the evicted upload
buffer's data and address. The probe does not allocate to exhaustion
or claim eviction-priority behavior.

Inventory v128 exercises `ID3D12Device5::RemoveDevice` while a compute
queue and copy queue both hold recorded buffer copies behind a common
unsignaled fence. Both public routes report `DXGI_ERROR_DEVICE_REMOVED`
and wake an ALL registration at `UINT64_MAX`. FeMe executes no native
copies, leaves both mapped readback guards unchanged and tears down
cleanly. Stock WARP changed a readback guard in the same experiment,
so its control does not assert resource contents after removal.

Inventory v129 adds twelve unbounded volume UAV cases to the public
promise matrix. Original DXIL dynamically indexes two mip views of a
`Texture3D<uint>` with one W slice per view and nonzero `FirstWSlice`.
Both routes verify read-after-write results, selected slices and
untouched slices, padding, nulls, descriptor updates and replay.
The owned wrong-class cases still require clean cancellation and
resource guards after device removal.

Inventory v130 replaces the committed NV12 allocation failure with
separate, aligned luma and chroma backing in one allocation. Plane
subresource indices resolve independently for barriers and copies.
The checked SRV path maps `R8_UNORM` luma and `R8G8_UNORM` chroma to
their plane extents and storage. Public owned/reference controls
compare both copy footprints, all readback bytes and padding, exact
shader dimensions and normalized loads, and a chroma out-of-bounds
load. Secondary-plane views still reject unsupported formats and UAVs,
including null descriptors. This does not claim NV12 UAVs, video
processing or shared import.

Inventory v131 exercises a three-layer NV12 texture placed at a nonzero
heap offset. Each route uploads all six plane/layer subresources before
reading them back in reverse order, with distinct bytes, per-subresource
transitions and padding guards. Array SRVs start at layer one and expose
two layers. Both routes verify the luma view; FeMe verifies the chroma view
against exact dimensions, normalized bytes and an out-of-bounds zero.
On the tested stock WARP, the array chroma view reported luma extents and
returned different in-bounds bytes, so it is not the array chroma oracle.

Inventory v132 extends public compute PSO validation to typed buffer and
texture UAV root descriptors. Root signatures 1.0 and 1.1 reject each
root descriptor with `E_INVALIDARG` on both routes without removing the
device. Binding the same shader UAV in a descriptor table succeeds;
the FeMe audit counts only compatible shaders and pipelines.

Inventory v133 extends both public fence probes with independent progress
on a copy queue while a compute queue waits on a future value. An
under-target copy signal and its completion fence leave compute held.
The next copy signal releases compute; both routes check exact values
and an unremoved device.

Inventory v134 verifies that the unadvertised tiled-resource path
rejects a reserved RGBA8 Texture2D with 64 KiB undefined swizzle.
Like the reserved buffer control, it returns `E_INVALIDARG` and no
resource without removing the owned device.

Inventory v135 extends the two-plane layout to committed P010 and P016.
Both routes check `R16_TYPELESS` and `R16G16_TYPELESS` copy footprints,
independent plane barriers, exact copy bytes and padding, and
`R16_UNORM`/`R16G16_UNORM` shader loads including an out-of-bounds zero.
The shader reconstructs full stored words, including bits below the
high byte; P010 data leaves its low six bits clear. No planar UAVs,
video processing or shared import are claimed.

Inventory v136 extends the placed-array controls to P010 and P016.
Both routes check all six plane/layer copies, padding and the luma SRV.
Stock WARP reports luma extents for both array chroma formats, as it
does with NV12. FeMe must match the independent scalar chroma oracle,
including exact extents, complete stored words and an OOB zero.

Inventory v137 adds one boxed chroma texel upload from a nonzero
coordinate in a different layer's staging footprint. Both routes
verify that only the destination texel changed and continue to check
all six subresources and padding. FeMe's shader reads the replaced
texel and a separate untouched texel.

Inventory v138 begins the copy-source transition on the patched chroma
layer in the producer submission, waits for its fence, resets the
allocator/list and ends the transition in a second submission. Other
layers and planes use ordinary transitions. All three formats pass
the exact copy and guarded shader oracles on the applicable routes.

The packaged shared-buffer controls verify that FeMe exports a committed
shared buffer, refuses export of an ordinary buffer without removing the
device, and preserves exact copy bytes and guards after handle closure.
Stock WARP also reopens the shared buffer and reads the bytes after both
the handle and the original resource are released.

An experimental FeMe open callback saw one allocation with 96 bytes of
allocation-private data, no resource-private data, and a different KMD
allocation handle from the original. The allocation record does not
identify the originating UMD or recover all original resource flags.
Returning `DXGI_ERROR_UNSUPPORTED` from the callback surfaced as public
device removal with `DXGI_ERROR_DRIVER_INTERNAL_ERROR`. The callbacks
were not retained; neither import nor clean public refusal is verified.

FeMe and stock WARP also pass a bounded mixed residency cycle between
the producer and consumer of a cross-queue placed-buffer copy. The test
sets distinct priorities on the placed heap and committed readback
resource, evicts both, and enqueues both in reverse order with
`DENY_OVERBUDGET`. It waits for the residency fence before checking
exact bytes from both placements, including the alias handoff. This
does not show eviction ordering or budget failure under pressure.

FeMe and stock WARP pass query-driven copy predication after a fenced
handoff between two direct queues. The producer seeds two predicate
fields with opposite decisions before each execution. The consumer
resolves pipeline statistics to the default buffer, transitions it to
copy-source/predication, and uses the zero IA vertex count and nonzero
compute invocation count to suppress one copy and allow the other.
Guarded readback verifies both decisions in replay and held-queue modes;
the held FeMe case also releases the submitted lists and query heap
before unblocking the producer.

Inventory v139 adds exact linear wrap/mirror oracles for the original
DXIL texture and sampler arrays through slot 2047. Negative and
greater-than-one coordinates give opposite quarter/three-quarter
weights over a two-texel FP32 image. FeMe and stock WARP pass both
unbounded root versions and finite static/static-while-set policies
with heap rebinding, replay and held execution. The public min/max
filter experiment passed on stock WARP but returned
`DXGI_ERROR_INVALID_CALL` when creating samplers on FeMe, before its
sampler DDI validation diagnostic. No reduction admission or broader
sampling support is claimed.

Inventory v140 adds nonuniform unbounded `Texture1DArray` SRVs through
slot 299 under Root Signature 1.0 and 1.1. Distinct data in three
physical slices makes the selected singleton views of slices one and
two, as well as a mistaken slice-zero access, distinguishable.
`SampleLevel` and `Load` check exact returned values; view-relative
out-of-bounds loads must return zero even if a neighboring physical
slice exists. Both routes cover null views, heap rebinding, replay and
held execution, with owned descriptor fault and wakeup controls.

Inventory v141 adds copy-to-direct queue handoffs for placed NV12, P010
and P016 arrays. The producer starts in COMMON and implicitly promotes
all six subresources to COPY_DEST, including the boxed chroma copy.
The consumer waits on the GPU fence and relies on copy-queue decay
and implicit COPY_SOURCE promotion before transitioning for shader reads.
Both routes verify every plane, layer and padding byte plus array luma;
the owned route also verifies array chroma against the scalar oracle.

Inventory v142 checks UINT plane views alongside UNORM in the same
dispatch. Exact loads preserve NV12 bytes and full P010/P016 words.
The owned route also checks the boxed chroma replacement and an
out-of-bounds chroma load for placed arrays. Stock WARP continues to
act as a luma-only shader oracle for arrays. A second dispatch binds
standalone typed null SRVs and checks zero dimensions and loads at a
separate guarded offset. Both runtimes reject a nonzero plane slice
for a resource-less descriptor; the null control uses plane zero.

Inventory v143 adds an explicit public rejection gate for committed
single-sample 2D textures in 420_OPAQUE, NV11, P208, V208 and V408.
For each format the allocation-info query returns the invalid size
sentinel, creation returns an expected unsupported/invalid status with
no resource, and FeMe reports no removal after either operation.

Inventory v144 adds ordinary and comparison static sampler declarations
to the public compute PSO matrix. Both root versions and runtime routes
reject an incompatible register, space or graphics-only visibility
without removal and create the matching PSOs. Stock WARP also accepted
both filter-mode mismatch directions under both root-signature versions.
On FeMe the first mismatch removed the device. Moving retained binding
validation from sizing to the HRESULT-returning creation DDI still
produced `DXGI_ERROR_DEVICE_REMOVED`, so that change was not retained.

Returning zero sizes without reporting an error from the shared-import
size callback also did not decline the operation: the stock runtime
still invoked the open DDI. `E_NOTIMPL` there removed the device with
driver-internal-error status. The historical runtime source also requires
both open callbacks at device initialization and classifies open failures
under its out-of-memory-only creation policy. A null callback is not a
valid capability opt-out. No experimental import callbacks remain.

Command pool and recorder lifecycle callbacks now validate handles against
live registries before reading private storage. Pool reset, recorder
retargeting, list reset/close and submission snapshots serialize changes
to the shared pool generation and recording counts. DDI controls cover
duplicate creation, unregistered targets, and stale pool/recorder handles.
Three focused compiler/DDI fixtures and two packaged stock-runtime
selections (57 resource/synchronization and 204 promise/bundle cases)
passed on Windows ARM64.
This does not change public feature admission or close the remaining
handle-validation and conformance gates.

Command-list recording now validates the destination against the live
registry. Queue creation publishes a queue only after successful
initialization, and destruction removes it before joining the worker.
Submission and unsupported-operation reporting no longer dereference
unregistered queue handles. Direct DDI controls cover duplicate queue
creation and callbacks after list and queue destruction.

Inventory v145 adds finite Root Signature 1.1 static-descriptor
R32_UINT Texture1D UAV controls. Both routes use original DXIL and the
same checks for writable UAV data, nulls, heap rebinding, replay and held
execution as the existing Texture2D fixture. The static and
static-while-set-at-execute promises apply to the read-only ranges.

Inventory v146 extends the finite controls to R32_UINT Texture3D
UAVs, including nonzero W-slice origins in both selected mips and
byte checks of writes and untouched slices on both runtime routes.

Inventory v147 adds point comparison samplers to finite Root Signature
1.1 static descriptor tables. The eight owned/reference cases use
original DXIL `SampleCmpLevelZero` through slot 2047, two comparison
functions, and texel and border inputs. They preserve descriptors after
recording, including through heap rebinding, replay, and held execution.

The shared-open refusal test also tried returning `E_INVALIDARG` from
the 0043 open DDI. The public call still returned device removed with
driver-internal-error status. The runtime classifies open as a creation
DDI that permits out-of-memory and device-removal errors, not an
unsupported-operation or invalid-argument result. Unsupported imports
must be declined before this DDI, or the backing allocation must be
opened correctly. The experiment was removed; the owned export and
reference import controls pass unchanged.

Inventory v148 extends fence progress from signal-only checks to two
guarded copies. The copy queue completes and signals below the compute
wait; the held destination is still untouched. Only after the copy
queue reaches the wait value does the compute copy complete. Both
runtime routes check every destination byte, and the FeMe route audits
two native copies and balanced WARP allocation and mapping lifetimes.

Inventory v149 adds twelve unbounded Texture2DArray SRV gates under
Root Signature 1.0/1.1. Original DXIL uses nonuniform descriptor index
299 and sampler index 2047. The owned and reference probes distinguish
physical layers one and two, check typed nulls and zero for out-of-view
loads, and exercise replay and held execution. The owned invalid-access
controls also check descriptor fault wakeup with a second queue held.

Committed heap/resource creation now checks for live private storage before
constructing state or allocating backing memory. The native heap lifecycle
test rejects duplicate heap and resource storage independently and verifies
that neither reaches the allocation callback. All four native heap scenarios
and 35 packaged resource, fence, and residency cases passed. The
assertions-enabled `check-feme` run reported 4,472 passed, 15 skipped, and
10 unsupported.

An offline ARM64 configure of the Direct3D corpus, with package refresh
disabled, stopped before generating tests. The pinned
`Microsoft.Build.Vcpkg.2026.10.19.351-664933b8d3` package and its toolchain
file were not staged. Existing packaged WARP probes are separate from that
corpus.

The package was subsequently restored from the checkout's configured feed
into `build-rel\w2pkgs`, along with the pinned NuGet and VPack dependencies.
Keep the staging path short: NuGet extracted the same package successfully
there after rolling back under the longer session-artifact path. The
ARM64 configure succeeded in `build-rel\w2arm64` with both `-A ARM64`
and `-DPLATFORM_NAME=ARM64`; the latter selects the vcpkg target triplet.
The generated `D3DConf_12_Core` target links all six W2 test selections.
Successful configuration does not establish a deployed or passing corpus.

The native `D3DConf_12_Core.dll` built and enumerated on ARM64. Its eager
import of a D3D12 preview serializer prevents loading against the inbox
runtime. A local test-DLL relink with `/DELAYLOAD:d3d12.dll delayimp.lib`
and the generated `ThresholdRenderingFeaturesData.xml` lets applicable
tests run against stock D3D12 without supplying the missing export.
`AllocationInfo` uses `/p:Warp=true`, not `/p:UseWarp=true`; the latter
does not select its WARP device. The reference WARP run passed.

With FeMe next to an isolated native TAEF runner, the same test reached the
owned UMD and first removed the device at root signature creation when ETW
queried the unimplemented allocation diagnostics callback. FeMe now reports
the actual live heap's KMD handle and byte extent without presenting CPU
metadata or software addresses as kernel allocations. All four standalone
heap fixtures and 37 packaged tests passed. The native case now passes root
creation and fails later at graphics PSO creation on the unimplemented
input element layout DDI. `AllocationInfo` remains failing on FeMe, and
other native W2 selections are not yet qualified.

The next native smoke run selected specific methods with TAEF
`/name:<testname>` rather than running the full module. `Binding::StressBind`,
`ResourceBinding::RootConstantComputeTest`, `IndirectDraw::IndirectDispatchTest`,
and `CountersAndQueries::QueryHeapSizeTest` fail during setup on the inbox
reference route. The common feature-query helper requires `ID3D12Device16`;
the inbox device returns `E_NOINTERFACE`. The FeMe-local route hits the same
query failure for `QueryHeapSizeTest`. For the other three methods its setup
fails earlier while creating a render target. In particular, selecting a
compute method does not bypass the suite's graphics setup.

`TypedUAVLoad::AllOrNothingSubsetConformance` reports success with both
runner locations, but does not count as owned conformance. ARM64 CDB
showed the VM display UMD loaded and no `d3d10warp.dll` loaded when the
fixture passed its D3D12 device to `D3D11On12CreateDevice`. Earlier FeMe
loads came from adapter probing. The fixture takes `UseWarp` from TAEF
test data, not `/p:UseWarp=true`, and this method has no WARP data row.
The per-method logs are in
`build-rel\w2arm64\D3D12Conf\LinkDll\Debug`. A compatible corpus/runtime pair
and verified device selection are needed before qualifying these methods;
do not replace the versioned feature query with a fallback and count it as
an unmodified corpus result.

The historical ARM64 corpus from Direct3D `acd983eff` and its D3D12Conf
gitlink `e27d78e6498abcdca349730595213f6651d9448f` builds and runs with the
intended static Debug CRT (`/MTd`) and the same test-DLL-only delay link.
Stock WARP passes `AllocationInfo`; the FeMe-local run reaches the
unimplemented input element layout DDI. The historical binding, root
constants, compute-queue indirect dispatch and query methods fail in common
setup on both routes: `CreateCommandList` requests
`ID3D12GraphicsCommandListLatest` and returns `E_NOINTERFACE`. This pin
avoids the newer device query but still does not qualify those methods on
the inbox runtime. The logs are under `build-rel\w2old\D3D12Conf\LinkDll\Debug`;
use `w2-static-*-indirect-compute.log` for the one-row indirect selection,
not the earlier run where TAEF rejected the selector containing spaces.

#### Public unbounded binding admission

Inventory v150 extends the finite static-descriptor and unbounded linear
sampler controls to clamp and mirror-once. At slot 2047 and a negative U
coordinate, clamp selects the edge texel but mirror-once interpolates two
texels. An above-range coordinate verifies that both modes clamp rather than
repeat. All 20 packaged address-sampling cases passed, including owned and
stock WARP, replay, and held submissions.

The same inventory adds 24 unbounded R32_UINT Texture1DArray and
Texture2DArray UAV gates under Root Signature 1.0/1.1. Slot 299 can
select either of two singleton mip/layer views. Later dispatches read
back earlier writes; loads just outside each view return zero and
stores leave all other subresources unchanged. Both routes check
typed nulls, every mip/layer and its padding, heap rebinding, replay
and held execution. The owned wrong-class cases also verify removal
wakeups. The complete packaged descriptor-promise and profile
selection passed 260 cases.

Inventory v151 adds 16 finite Root Signature 1.1 array UAV gates using
static descriptors. Both read-only data policies retain their promises
while GPU writes change UAV data and out-of-view stores leave adjacent
layers untouched. The finite and unbounded array selection and neighboring
finite descriptor cases passed 80 tests.

The fence DDI now tracks live private storage before accessing it.
Duplicate creation and cross-device or repeated destruction are rejected;
valid storage can be reused after destruction. The stock runtime still owns
the monitored synchronization objects. Both focused compiler DDI tests and
the 280-case packaged descriptor, profile, fence and removal selection passed.

Inventory v152 extends explicit removal to held direct, compute and copy
queues on the same device. The public ALL event must wake and every fence
must report the removal sentinel; FeMe additionally checks all three guarded
readbacks after queue teardown. The owned/reference removal, fence, and
held-queue selection passed 28 cases.

Inventory v154 extends both public compute-root gates to typed buffer and
Texture2D SRVs. Root Signature 1.0 and 1.1 root descriptors return
`E_INVALIDARG` with no PSO and a healthy device. Matching SRV tables
accept the same shaders. Both routes passed; the owned audit also verified
16 balanced shader and pipeline lifetimes and no unsupported callbacks.
The assertions-enabled `check-feme` run reported 4,472 passed, 15 skipped,
and 10 unsupported.

Inventory v155 tracks live root-signature storage per device. Duplicate
creation is rejected before retaining static sampler state. Destruction,
pipeline validation, indirect signature validation, and compute root binding
resolve the handle through the registry before reading private storage.
Recorded lists still copy the root metadata they need for execution. Two
compiler DDI tests and 36 packaged binding, counter, and synchronization
regressions passed. The assertions-enabled `check-feme` run reported
4,472 passed, 15 skipped, and 10 unsupported.

Inventory v156 validates live pipeline ownership during destruction and
command-list binding, and rejects duplicate live private storage. Binding
takes its own compiled compute reference before releasing the registry
lock. An invalid rebind leaves the previous binding intact, even after
the original pipeline object has been destroyed. Two focused compiler/DDI
tests and 41 packaged binding, indirect, removal, residency and
observer-only tests passed. The assertions-enabled `check-feme` run reported
4,472 passed, 15 skipped, and 10 unsupported.

Inventory v157 admits the single-allocation, writable default-heap WARP
committed buffer shape through `OpenSharedHandle`. FeMe checks the
allocation-private metadata, logical width, mapped byte extent and
original SRV/UAV permissions. It locks the opened KMD allocation without
allocating replacement storage or clearing contents. Ownership remains
with the runtime on a failed open; success transfers the lock and
deallocation obligations to the existing heap lifecycle.

The owned and stock same-device public controls close the shared handle
and release the exporter resource before checking the imported buffer's
exact copied payload and destination guards. Five standalone heap tests and
29 packaged regressions passed. The assertions-enabled `check-feme` run
reported 4,472 passed, 15 skipped, and 10 unsupported. A separate ARM64
probe loads the selected UMD by absolute path in each process, checks the
device LUID, then uses a named share and a two-event handshake. The
consumer closes its handle and
waits for the producer to close its handle and release the exporting
resource and device before starting guarded readback. All four FeMe and
stock WARP producer/consumer combinations passed. Shared heaps, textures,
other allocation shapes and clean public refusal remain open.

Inventory v158 verifies that the same open implementation handles the
runtime's implicit buffer for a shared default buffer-only heap. The
producer writes a buffer placed one alignment unit into the heap; the
importer creates its own matching placed buffer only after the exporting
heap, resource and handles are released. Seven packaged sharing and
residency cases passed. The separate ARM64 probe passed all four
cross-process WARP combinations for this shape too. Other heap classes,
shared textures and clean public refusal remain open.

Shader lifecycle now uses a live handle registry in both bootstrap builds.
Pipeline sizing and creation reject foreign, inaccessible and destroyed
shader handles without touching their storage. An owned, registered null
stage remains valid. Creation holds the shader read lock through compiled
pipeline acquisition, so destroying the shader after PSO creation does
not invalidate the PSO. Direct DXBC compute, DXBC vertex and DXIL DDI
fixtures pass; thirteen packaged compute, sharing and residency controls
also pass. Assertions-enabled `check-feme` with verified FeMe Vulkan
device selection passed 4,472 tests, with 15 skipped and 10 unsupported.
This does not change the v158 capability inventory.

The historical runtime assigns `e_NoErrors` to pipeline sizing and
`e_AllowOutOfMemory12` to pipeline creation. This explains why moving the
static sampler mismatch error between these callbacks did not produce a
clean public rejection. The historical runtime also reconstructs shared
resource descriptors from runtime-private chunks but does not pass those
chunks to the UMD's open callback. The texture path cannot use that data
to recover simultaneous-access semantics. Neither gate is closed.

Inventory v159 covers first use of a default buffer-only heap created with
`CREATE_NOT_RESIDENT`. The copy producer waits directly on the fence from
`EnqueueMakeResident(DENY_OVERBUDGET)` before writing two placed buffers.
A direct queue waits for the producer, activates an alias, and checks exact
readback from both placements. No CPU residency wait, forced budget pressure,
or priority ordering is assumed. The owned and independent stock WARP cases
pass alongside both existing cross-queue and mixed-residency pairs.

The standalone heap DDI residency test also injects a KMD budget refusal
with `CantTrimFurther` clear. It verifies `E_OUTOFMEMORY`, unchanged
paging-fence outputs, no retained device removal, and a successful mixed
pageable retry with the buffer contents intact. This is a deterministic
callback check, not public over-budget admission evidence.

#### Independent native D3D12 checks and whole-buffer copies

The unmodified vkd3d-proton D3D12 test runner at
`55a2e43b6048304aa3f4ef0f8b71c46762a926b6` builds as ARM64 and runs against
inbox D3D12 with `--warp --feature-level 11_0`. Use `VKD3D_TEST_MATCH` to
select one method and `VKD3D_TEST_PLATFORM=windows`. Separate runner
directories use stock WARP or the app-local FeMe package. Both report the
Microsoft Basic Render Driver (`1414:008c`); native debugger breakpoints in
the app-local FeMe fence, query, indirect, and copy callbacks confirm the
owned route actually executes the test work.

Fence creation, large and decreasing fence values, CPU/GPU signaling,
timestamp/resolve ordering, root-signature creation and cost limits, and
indirect dispatch with root constants or descriptors pass without failures
or skips on both routes. Root creation, root limits and indirect root
descriptors execute 26, 7 and 36 assertions respectively. The general
descriptor-heap test reaches CPU-only RTV heap creation, which is not yet
supported on FeMe; it reports removal and then the test faults when releasing
the failed heap. This is not a pass for the general descriptor-heap method.

The compute-queue buffer copy
test initially hit the unsupported `pfnResourceCopy`, removed the device
and then faulted in the test after unchecked API failures. Inventory
v160 adds equal-width whole-buffer copies using the existing checked
recording, execution, and state path. Unchanged direct, compute and copy
queue methods each pass all 23 assertions, including a 4 MiB readback.
The packaged immediate-write controls also use `CopyResource` for the
initial buffer copy on all three supported queue types. All 31 packaged
immediate-write, atomic-copy, initial-residency and MSAA rejection
controls pass. Whole textures are still outside this callback's admitted
scope.

The independent depth/stencil planar footprint query passes, but does not
allocate or use those textures. The general footprint test has nine FeMe
failures, all on the same 4x MSAA color row; FeMe intentionally reports
no 4x sample support. Keep the public MSAA rejection gate and do not count
the whole footprint method as a pass. These results establish independent
native headless coverage, not Microsoft certification or W2 closure.

#### Whole-texture copies

Inventory v161 extends `CopyResource` to live, nonoverlapping textures
with matching dimensions, array size and mip count in one supported
format family. Prepare all subresource commands before appending them to
the list, and use the same validated pitched-copy path as
`CopyTextureRegion` so internal row/slice padding is not copied. This
does not add whole-resource support for planar, depth/stencil, MSAA or
cross-format-family copies.

The existing ARM64 pitched-copy gates now upload into one texture, copy
it as a whole, and read back mipmapped volume and array data from the
second texture. The typed and typeless BC cases cover all fourteen BC
formats. The controls retain the original region/stride/padding checks,
unlock delayed submissions only after checking untouched output, and
audit recorded copy counts on the FeMe route. Both harnesses build; all
155 selected copy, atomic, immediate-write, initial-residency and MSAA
rejection cases pass.

In the independent vkd3d-proton scope, the direct, compute and copy
buffer/image handoff methods each pass 24 assertions on both routes.
Their shared test reuses the outer loop index for its readback scan, so
they demonstrate the first readback direction only. The separate
texture-to-buffer method passes 64 assertions on both routes. Neither
method constitutes independent whole-texture `CopyResource` coverage.

Inventory v162 also admits same-format NV12, P010 and P016 whole-texture
copies. Plane selection still resolves the individual pitched formats
and geometry. The existing owned and stock planar gates copy from a
committed texture or between nonoverlapping placements in one heap,
then verify payloads, padding and downstream shader views. Placed cases
retain the boxed chroma replacement and cover a selected-plane split
barrier or a copy-to-direct fence handoff. Both ARM64 harnesses built and
all 139 selected planar and texture-copy cases passed.

#### Pending fence release

The owned and stock packaged fence controls now wait on an unsignaled
fence at `UINT64_MAX`, verify that both the CPU event and a subsequent
compute-queue signal are held, and release the final fence reference.
Both routes wake the CPU event and complete the queue signal without
device removal. This is a bounded lifetime check with no GPU workload
or shared resources.

The independent multithreaded fence waits (30 assertions), duplicate
event handle method (22), multiple-fence wait (39), and concurrent
queue signal stress (13,103) pass on both routes. The separate
`test_fence_wait_robustness` method passes on stock but removes FeMe:
its second list reverses two buffers initially in explicit COPY_SOURCE
and COPY_DEST states and can run when the producer fence is released,
without waiting for the producer batch to finish. Do not treat this
method as a standalone failure of final fence release, or relax resource
state checking to make it pass.

The same packaged fence gates now exercise two imports of one shared
fence. After the NT handle is closed and the exporter is released,
the imported objects retain the initial value. A compute-queue wait
holds its subsequent signal until a CPU signal through the sibling
import reaches the required value. The queued signal then wakes the
sibling event and both imports report the same value. Both routes
pass; cross-device and cross-process fence sharing are not inferred.

#### Split transition after a queue handoff

The owned and stock placed-buffer controls now submit the alias switch and
split begin on one direct list, then the split end and both readbacks on a
second list in the same submission. The source copy queue has already
signaled the handoff; the initial-residency and eviction/retry variants
retain their original residency waits. Both ARM64 harnesses built and 29
selected placed-buffer, residency, planar and fence cases passed.

The independent native methods for zero-work dispatch, plain multi-dispatch,
incrementing and decrementing UAV counters, and typed UAV buffers also
passed on both routes (23, 28, 107, 203 and 20 assertions respectively).
Both structured OOB methods skipped one assertion on both routes. The two
null-counter methods exercise access to a missing counter, which D3D12
documents as a device-removal case; FeMe removes the device, and the test
then faults after trying to map the readback. The large typed-array
methods hit cross-class physical root-table overlap, which D3D12 marks
invalid even though the DXBC case ran on stock. Keep rejecting that layout;
clean failure without removal on the FeMe route is not yet demonstrated.
At this revision the tested stream-output and RTV-dependent query methods
were outside the headless path.

#### Fatal submission errors wake all queues

Inventory v163 records the first fatal submission error before waking other
queue workers. Explicit DXGI device-loss codes retain their original meaning;
other submission errors log the underlying HRESULT and publish
`DXGI_ERROR_DRIVER_INTERNAL_ERROR`. Recoverable HRESULT-returning operations,
including residency budget refusal, are unaffected. The standalone
residency/removal fixture and all 60 selected packaged cases pass. The native
held-queue descriptor test confirms an execution-time `E_INVALIDARG`, a
driver-internal removal reason, and untouched skipped-copy guards.

#### Compact texture storage and legacy small placement

Inventory v164 packs nonplanar texture rows when the runtime supplies no
explicit pitch. Driver-selected row-major layout and unknown layout use
the same storage geometry. Explicit row-major pitches, planar storage,
public transfer footprints and the default 64 KiB alignment are unchanged.
Eligible nonplanar 2D textures and arrays can request legacy 4 KiB
placement in a non-RT/DS default heap. The backing buffer must contain
the full rounded allocation at the effective aligned offset.

The independent native D3D12 suite passes placement (80 assertions,
including an actual 4,096-byte allocation at 4,096-byte alignment), strict
sizing (64,804 assertions) and general allocation info (149 assertions)
on both routes. The final FeMe sizing run reports no allocation-DDI
rejections. Packaged owned and stock controls copy between two mipmapped
RGBA8 UINT arrays placed in the same 64 KiB heap, checking every mip and
layer plus transfer padding and guards. This does not add Tight Alignment,
MSAA or shared texture import.

#### Unbounded shader arrays in finite descriptor tables

Inventory v165 accepts an unbounded declaration whose base register is
covered by a compatible descriptor-table range. Recording clamps the
runtime extent to the remaining range registers and physical heap slots.
Finite shader declarations still need one covering range, and standalone
root descriptors and static samplers still cannot supply an unbounded array.

The independent native SM5.1 and DXIL bindless sampler tests now pass 99
and 100 assertions, respectively, on both routes. Previously, a legal
1,024-entry table caused FeMe to remove the device at PSO creation.
Eight packaged Root Signature 1.0/1.1 tests use the same unbounded shader
with finite CBV, SRV, UAV, image and sampler tables. Both routes verify
nonuniform accesses, descriptor changes after recording, heap rebinding,
replays, held execution and byte guards.

#### Two-result DXIL integer multiply

Inventory v166 passes the independent finite mixed-SRV table controls on
both native WARP routes: 5,973 SM5.1 assertions and 5,974 DXIL assertions.
The shaders use nonuniform StructuredBuffer and Texture2D loads with
aliased physical descriptors. Inbox conversion of the SM5.1 variant emits
two signed two-result multiplies. Expanding signed and unsigned 32-bit
multiply to a plain 64-bit product before CPU widening preserves the DXIL
high/low order and avoids an unsupported divergent call. IR tests check
the dynamic operation and the different signed and unsigned high words.

#### Headless stream-output statistics

Inventory v167 admits `SO_STATISTICS` heaps without removing the device.
Direct lists support typed intervals for streams 0 through 3, with matching
begin, end and resolve types per slot. Without stream-output draws, each
resolved record contains two zero 64-bit counters; the implementation
does not emit or count stream-output primitives.

The independent native query-heap creation test passes nine assertions on
each route. Sixteen packaged controls cover all streams on the FeMe and
stock routes with direct-queue handoff, partial resolve guards, replay,
and queue-held lifetime. An independent shader counter confirms that the
compute and indirect workload ran even though the stream counters are zero.

#### Public compute constant-buffer root validation

Inventory v168 extends the Root Signature 1.0 and 1.1 compute PSO
controls on both routes. A constant-buffer shader accepts a matching CBV
table, root CBV or four inline DWORDs. Incorrect CBV register, space,
descriptor class and compute visibility return `E_INVALIDARG` without
device removal. This is a PSO compatibility check, not an inline constant
size validation guarantee.

#### Recorded scalar 32-bit image UAV clears

Inventory v169 executes `ClearUnorderedAccessViewFloat` for `R32_FLOAT`
and `ClearUnorderedAccessViewUint` for `R32_UINT` 2D and 2D-array views on
direct and compute lists. Recording copies the
CPU UAV descriptor, clear value and rectangles; execution resolves the
live view and checks unordered-access state before touching texels.
Clears respect the captured predicate and preserve unselected texels.
Eight public controls cover a nonzero mip, a one-layer rectangular
overlay, a predicated clear, CPU descriptor heap release, replay, and
exact readback and padding guards. Other image formats and view dimensions
remain unsupported.

#### Raw UAV clears and partial raw stores

Inventory v170 adds whole-view `ClearUnorderedAccessViewUint` for raw
`R32_TYPELESS` buffer UAVs on direct and compute lists. It snapshots the
CPU view span, checks live unordered-access state, and fills the span
with the first DWORD. Four packaged controls check an aligned nonzero
view offset, a bounded overlay, predication, descriptor heap release,
replay, and readback guards on the FeMe and stock routes. Raw clear
rectangles, float clears and other buffer UAV types remain unsupported.

The independent vkd3d-proton buffer bounds tests pass 507 SM5.1 and
508 DXIL assertions on each route, with app-local and system WARP DLL
paths confirmed. Unstructured vector stores of 32-bit elements now
check each DWORD independently; structured writes retain whole-write
checks. The raw clear support lets these native tests reach dispatch.

Inventory v171 adds raw clear rectangles. Left and right select DWORDs
relative to the bound view, not to the start of the buffer. Four additional
public controls check disjoint and overlapping intervals and untouched
gaps on both WARP routes and queue types. All 16 clear controls pass,
along with both public compute root-compatibility controls.

#### Bounded fence release with an outstanding signal

Inventory v172 extends the public fence controls on both routes. A
producer queue holds a pending signal on the released fence behind a
separate gate. Dropping the last application reference wakes the CPU
event and the consumer queue without releasing the producer. Explicitly
opening the producer gate then drains that queue without device removal.
This tests lifetime and wake ordering without relying on large copies or
timing how long GPU work takes.

#### Explicit buffer state decay on a compute producer

Inventory v173 extends the placed-buffer copy handoff on both routes.
The compute producer explicitly transitions the separate placement from
COMMON to COPY_DEST before uploading. The direct consumer waits for
the producer and reads that buffer without a barrier, so the copy
requires decay to COMMON and implicit promotion to COPY_SOURCE. The
other placement still verifies alias activation and a split transition
across two lists in one submission. All ten selected placed-buffer and
residency controls pass.

#### Partial raw UAV vector loads

Inventory v174 preserves the in-view DWORDs of a vector load from an
unstructured raw UAV and zeros each out-of-view DWORD. Structured and
SRV load lowering is unchanged. The public SM5.1 controls use a bounded
nonzero-offset view and check partially and fully out-of-view reads on
direct and compute lists. All four pass on FeMe and stock WARP. The
end-to-end CPU fixture also checks the no-wrap case in JIT, linear
reference and AOT modes.

The compiler-backed adapter now reports **resource binding tier3** instead of
leaving its implemented runtime descriptor addressing behind tier1 limits.
The observer-only bootstrap remains tier1. Existing one-million-resource
and 2048-shader-visible-sampler heap limits are unchanged; product feature
level remains null, and no graphics execution is inferred.

Eight new owned/reference ordinary/ordered controls execute original DXIL
with actual Root Signature 1.0/1.1 unbounded CBV, raw SRV/UAV, image SRV and
sampler declarations. Four 300-slot resource classes share a 2400-entry
physical heap including null sections. Five non-uniform lanes access
indices 0/67/134/201/299, exceeding the former tier1 CBV/SRV/UAV limits.
Independent 2048-entry sampler heaps execute indices 0/521/1042/1563/2047
against real R32_FLOAT input and distinguish border samplers. Dormant mixed
classes in overlapping unbounded physical extents remain legal.

Post-record replacement changes both descriptor classes independently.
The workload checks resource/sampler heap rebinding, null tables, guaranteed
raw-buffer bounds, partial waves, every upload/output guard, three fresh-data
replays, and queue-held owned list/allocator/root/pipeline/both CPU-heap
teardown. Real resources and shader-visible heaps stay live until completion.
All **76 finite/unbounded public promise controls pass**. Inventory v112
requires all 76 exactly once and records the actual tier and heap limits.
Complete static-sampler/root validation, other volatility/operation/format
matrices, public invalid-access hardening and broader W2 gates remain open.

#### Live heap residency admission

Native make-resident/evict callbacks now resolve heap handles against the
same per-device live pageable registry used for descriptor/query heaps.
They no longer dereference an arbitrary caller handle to inspect its owner.
A shared registration guard pins every validated object through the KMD
paging callback and audit updates; successful heap destruction unregisters
under the exclusive guard before private storage is released. Failed
deallocation retains the registration for the existing cleanup retry.

The native residency fixture passes null, inaccessible-address, foreign-owner
and destroyed-heap rejection with unchanged fence/wait outputs and no KMD
paging calls. Existing mixed real-heap/CPU-metadata, synchronous/pending/error,
retained-removal and cleanup-retry controls still pass. This fixes live-owner
residency admission, not general stale-handle validation in other callbacks,
public residency priorities/budgets, reserved/shared resources or W2 closure.

#### Public root-signature promises and CBV padding

The original-DXIL `RootSignaturePromises.hlsl` public workload now executes
Root Signature 1.0 and 1.1 root/table CBVs and raw SRVs with overlapping register
numbers in the same space. Four root-data choices and all eleven legal
CBV/SRV range-flag combinations preserve immutable static data and descriptors,
permitted post-record changes, and independent shader-visible heap rebinding.
Volatile and static-keeping-bounds table ranges additionally check a one-past-end
buffer read. Ordinary static ranges do not depend on undefined buffer bounds
behavior, and null descriptors are exercised only through tables, not accessed
zero root GPUVAs.

All **68 owned/reference ordinary/ordered controls pass**, including five-thread
partial waves, complete source/output guards, three fresh-data replays, and
queue-held owned list/allocator/root/pipeline/CPU-heap teardown. Shader-visible
heaps and resources remain live through completion. Native DDI tests also
exercise all four range classes and reject illegal flag combinations without
modifying private outputs. In particular, `DESCRIPTORS_VOLATILE | DATA_STATIC`
now fails during both size and creation admission.

The workload exposed another real native compatibility failure: the stock
runtime copies the public CBV descriptor's unspecified trailing bytes into
the DDI's `Padding` field. Rejecting that field removed valid devices.
Creation now validates only semantic fields; a native nonzero-padding
regression and deterministic `0xcc` public padding cover the correction.
Inventory v111 requires the new public controls. Compiler bridge21/artifact20,
stock WARP KMD, public binding tier1 and product feature level null remain
unchanged. This closes the scoped CBV/raw-SRV promise matrix, not complete
W2(a) validation, other resource/sampler promises, or W2.

#### Borrowed mirrored sampler coverage

The original-DXIL borrowed-image sampler fixture now exercises mirrored-repeat
and mirror-once addressing alongside wrap, clamp and border. Independent point
and linear oracles distinguish mirrored-repeat's reflected edge texel from
mirror-once's clamped texel and interpolated pair at out-of-range coordinates.
All fourteen BC formats and RGBA8 sRGB retain decoded-value, untouched-source,
null-image and output-guard checks. The focused
`Tools/warp-compiler-samplers.hlsl` LIT test passes with the cached,
assertions-enabled Windows build. This covers the private compiler bridge;
W2(c) remains open.

#### Owned mirrored sampler addressing

The original-DXIL sRGB 2D-array fixture additionally samples beyond the
negative U edge at a non-texel-tie coordinate. Its live point sampler uses
mirrored repeat and its linear sampler uses mirror once. Independent encoded
texel and sRGB decode oracles distinguish reflected texels from the clamped
edge, while the existing selected-mip/layer, live copies, null replacement,
source/output guards, replay and queue-held CPU heap/list teardown remain.
All four owned/reference ordered/unordered OS gates pass, alongside the
existing two sRGB controls. Inventory v107 adds these four required gates;
compiler bridge 21/artifact 20, WARP KMD, advertised binding tier 1 and
product feature level null are unchanged. Other dimensions, formats and
sampling modes still keep W2(c) open.

#### Owned static mirrored sampler addressing

The same original-DXIL sRGB 2D-array fixture now also uses two scalar static
root samplers instead of a shader-visible sampler heap. The immutable point
MIRROR and linear MIRROR_ONCE definitions retain the same independent
out-of-range texel and sRGB decode oracles as the dynamic controls.
Owned/reference ordered/unordered execution passes all four new gates,
including selected live image views, null replacement, complete guards,
replay and held root/list teardown. The prior four dynamic mirrored gates
and four static-sRGB controls also pass. Inventory v108 adds the new required
gates without changing bridge 21/artifact 20, WARP KMD, advertised binding
tier 1 or product feature level null. Other dimensions, formats and sampling
combinations remain W2(c) work.

#### Owned compressed mirrored sampler addressing

The original-DXIL 2D-array mirrored controls now also sample BC1 and
BC1-sRGB views. The existing independent compressed-block texel oracle
distinguishes reflected point samples from mirror-once linear edge samples,
including sRGB decoding. All sixteen owned/reference gates pass for both
formats, dynamic and scalar static samplers, and ordinary and ordered/held
execution. Selected live views, null replacement, source/output guards and
replay remain checked. The pre-existing mirrored sRGB and ordinary BC1
regressions also pass. Inventory v109 requires the new gates with product
feature level null; bridge 21/artifact 20, WARP KMD and advertised binding
tier 1 are unchanged. Other BC formats, dimensions and sampling combinations
remain W2(c) work.

#### Complete BC-format mirrored sampler controls

The same original-DXIL 2D-array mirror fixture and independent compressed
texel oracle now cover all fourteen BC1-BC7 formats, including sRGB and
signed variants. The additional 96 owned/reference gates pass for BC2-BC7;
all 112 BC mirrored gates pass across dynamic and scalar static samplers,
ordinary execution and ordered/held execution. The mirrored-repeat point
and mirror-once linear samples retain distinct out-of-range oracles, selected
live views, null replacement, complete source/output guards and replay.
Inventory v110 requires the full BC mirror matrix and keeps product feature
level null. Compiler bridge 21/artifact 20, WARP KMD and advertised binding
tier 1 remain unchanged. Other dimensions and filter/address combinations
remain W2(c) work; W2 is not complete.

#### Shared descriptor-backed CBV prerequisite

The shared CPU compiler now lowers finite byte-array-backed CBVs independently
of inline constants. CBV register namespace 3 preserves distinct b/t/u identities;
artifact ABI 9 admits that namespace and rejects older artifacts. Existing
callers retain single-CBV inline inference by default, while a compile option
allows descriptor-driven frontends to disable inference. Explicit inline
selection is still preserved.

Each homogeneous 128-bit row is reconstructed from independently bounded
16/32/64-bit components. Declared element extents, runtime descriptor extents,
dynamic row indices and finite descriptor-array indices are all checked.
Unsupported layout-backed CBVs and unsupported handle uses remain unchanged.
The new execution fixture compares scalar, JIT widths 4/8 and native AOT
results, including partial rows, short descriptors, doubles and output guards.

Full assertions-enabled, cached, PCH-disabled `check-feme`: **4403 passed,
15 skipped, 10 unsupported**. The launching shell verified the owned FeMe
Vulkan identity. This is a compiler prerequisite, not yet owned D3D12 root-CBV
or complete W2 acceptance.

#### Owned root-CBV binding

The stock-runtime frontend now accepts root CBVs alongside SRV/UAV roots,
with 256-byte GPUVA alignment and live logical-allocation bounds. The owned
compiler disables single-CBV inline inference. Recorded commands retain root
addresses, not constant-buffer contents; submission reads current data after
kernel readiness. Unused roots may remain unset, and valid extra root bindings
are filtered from shader materialization. Missing required bindings, duplicate
bindings and non-raw CBVs are still explicit errors.

Native execution covers one and multiple CBVs, different register spaces,
overlapping b/u register numbers, dynamic rows, short descriptors, updates
between executions and concurrent pipelines. Four stock-runtime gates cover
owned legacy SM 5.1, original DXC DXIL, independent system WARP and held
cross-queue execution/pending teardown. Two upload CBVs use 256-byte offsets,
poisoned alternate storage and post-record data writes; root changes after
dispatch must not alter the recorded bindings. An unused b9 root is exercised
both unset and bound. Every output and guard word is checked.

Validation: **4403** full-suite passes, **65/65** callback passes and **55/55**
stock-runtime passes. Generated inventory **v4** contains nineteen OS gates,
the distinct CBV alignment and existing native fixtures; complete feature
level remains null. Inline constants, tables/static samplers, complete
shader/root compatibility and the other W2 resource/synchronization work
remain open.

#### Owned inline constants and root-cost enforcement

Multiple inline parameters now use explicit b-register/space mappings into
the shared descriptor-backed CBV lowering. Each command owns its constant
bytes; submission cloning rebases all corresponding descriptor pointers into
the submission's own storage. This preserves replay and pending teardown
without borrowing recording-state or application setter memory. Single and
bulk setters validate indices, offsets, null inputs and subtraction-checked
ranges; partial writes preserve the other recorded values.

Root layouts enforce the aggregate 64-DWORD cost: each buffer root costs two,
and inline parameters cost their declared count. Up to 64 one-DWORD parameters
are accepted, while empty inline parameters, over-budget layouts and overlapping
CBV/inline register identities are rejected. The tests use named cbuffer fields,
not dynamically indexed cbuffer arrays, for the root-constant contract.

Native DDI tests exercise setter failure boundaries, a legal no-op setter,
64-parameter admission, root-cost overflow and same-b-register rejection.
Four more stock-runtime gates cover owned SM 5.1/DXIL, independent system WARP,
and held cross-queue execution with recording-object release. Two five-DWORD
blocks in different spaces use bulk/partial writes and poisoned source storage;
post-dispatch root writes must not modify the recorded command.

Validation: **4403** full-suite passes, **65/65** callback passes and **59/59**
stock-runtime passes. Inventory **v5** records twenty-three OS gates, 64 root
parameters and multiple inline constants. Full W2 remains open for descriptor
heaps/tables/static samplers, complete root compatibility, images/resource
classes and the remaining synchronization/query/indirect contract.

#### Stage-specific root visibility and compute isolation

Root signatures retain conventional vertex/hull/domain/geometry/pixel
visibility. Register/space/namespace collisions are legal only for disjoint
stage visibility; ALL and same-stage overlaps remain errors, including
descriptor-table ranges overlapping root descriptors. Root cost and finite
binding limits remain unchanged. Compute preparation ignores non-ALL-visible
parameters before descriptor resolution or inline binding materialization.

The native matrix checks all five conventional stages, disjoint admission,
same-stage/ALL rejection and table/root overlaps. Four stock-runtime controls
use identical b99/space999 inline registers in separate vertex/pixel roots,
with distinct recorded values, alongside live compute constants. Owned DXBC,
original DXIL, independent WARP and held execution preserve the compute byte
oracle, guards, root snapshots, replay and pending lifetime. Without compute
isolation the two irrelevant inline roots become duplicate borrowed bindings.

Validation: native selectors **4/4**, new controls **4/4**, full FeMe
**4413** passed / **15** skipped / **10** unsupported, callbacks **65/65**,
stock-runtime/coexistence **359/359** after shared DLL relinking, with confirmed
FeMe ICD identity. Inventory **v17** contains **323** unique required OS gates
and **11** native fixtures; bridge 4/artifact 11 remain unchanged.
This does not complete shader/root compatibility, static samplers, general
heaps, graphics execution or W2.

#### Owned finite texture UAV views and DXIL stores

Owned texture allocations now admit unordered-access storage. Copied 1D/2D
UAV descriptions reuse SRV geometry validation with write permission and one
selected mip, preserving independent live image preparation. Buffer counter
fields are inspected only for buffer descriptors. Native UAV bindings set the
shared Direct3D integer-store saturation flag. Volume UAV views still reject
until selected W-slice behavior is proven.

The first owned fixture exposed missing DXIL texture-store canonicalization:
divergent vector operands reached SIMD still attached to the raised intrinsic.
Supported writable non-ROV FP32/i32 1D/array, 2D/array and 3D stores now lower
to existing image-store helpers, padding narrow payloads without changing type.
Shared admission reports unsupported handle/coordinate/texel shapes explicitly.
Focused lowering tests cover every dimension, scalar/vector payloads, untouched
invalid/read-only/ROV inputs, idempotence and divergent per-lane stores.

Four original-DXIL owned/reference controls execute 2D-array stores/loads with
selected mip/layers, post-record CPU descriptor copies, OOB/null accesses,
dimensions from a live view, replay and queue-held recording teardown. Readback
checks all twelve subresources plus physical padding and shader-output guards;
unaddressed mips/layers/texels and upload bytes remain unchanged. Normal controls
execute three dispatches and 52 copies; held controls execute one and 26.
Resources, GPU heaps, roots and PSOs remain alive through completion.

Validation: focused **8/8**, full FeMe **4432** passed / **15** skipped /
**10** unsupported, callbacks **65/65**, stock-runtime/coexistence **391/391**,
with confirmed FeMe ICD identity. Inventory **v24** retains bridge 5/artifact 12
and a null complete product FL. Native narrow formats, volume/dimensional views,
the remaining image/sampling matrix and general W2 contracts stay open.

#### Executed missing-counter validation

The shared counter-update helper now invokes the existing counter-access
guard for actual operations on non-null structured UAVs before testing for
missing counter storage. Native counter-resource validation can report these
errors without declaration-wide rejection of ordinary loads/stores or dormant
counter branches. Null/OOB/inactive operations remain unpolled; absent guards
retain existing zero/no-op behavior. No descriptor layout or ABI change occurs.

Actual-runtime tests cover missing storage, recorded failure, guarded real
counters, null/masked/OOB operations, concurrent updates and unguarded behavior.
Original-DXIL five-thread controls retain valid/denied counters and add live
counter removal, zero groups, source/counter guards, ordinary loads beside a
dormant counter branch, later accessed missing-counter denial and null/default
behavior. Focused runtime tests pass **3/3** in0.842s and the original-DXIL file
passes in3.79s. A fixture setup error initially retained the callback context
after clearing its callback; clearing/restoring the pair fixes that explicit
ABI rejection rather than changing descriptor admission.

Full assertions-enabled FeMe passes **4466** / **15** skipped /
**10** unsupported in544.45s; strict MSVC callbacks pass **65/65** in11.59s;
full native/reference/coexistence passes **5129/5129** in492.00s.
Both broad phases confirm FeMe CPU Vulkan Device/vendor0x10000.
Profile106 audits5093 unique required OS gates/5129 registrations,
23 required compiler fixtures and mandatory placement/residency callbacks.
Changed-line LLVM formatting and staged whitespace pass. Bridge21/artifact20,
stock WARP KMD ABI, binding tier1, product FL null and Vulkan advertisements
remain unchanged. Complete counter/root/volatility/public, owned native MSAA/
planes and broader W2 acceptance remain open.

#### Borrowed multisample image preparation

Bridge21 admits checked borrowed2DMS/2DMSArray SRVs with one plane, one mip,
mapped uncompressed formats and power-of-two sample counts up to32. Existing
CPU sample-count/stride fields address tightly interleaved samples; checked
row/slice/allocation geometry covers all samples and array layers. MS UAVs,
compressed MS formats, malformed extents and non-MS multiple samples reject
before execution. Original SM6.0 bound resource metadata now retains declared
sample counts and reconstructs MSTexture handles; annotated handles and the
existing load.ms/dimension lowering retain their paths.

The original-DXIL five-thread fixture exercises uint4 loads, float4 MS-array
loads, runtime dimensions, nulls and independent coordinate/layer/sample OOB
cases. Retained pipelines survive shader/wrapper destruction. Source and
layout updates, inaccessible-source denial, thirteen malformed preparations
and complete source/output guards execute. Phase tests cover legacy scalar
metadata/vector-width reconstruction, arrays, malformed sample metadata and
idempotence. Focused phase/execution tests pass **2/2** in3.77s.

Full assertions-enabled FeMe passes **4465** / **15** skipped /
**10** unsupported in311.81s; strict MSVC callbacks pass **65/65** in10.97s;
full native/reference/coexistence passes **5129/5129** in487.06s.
Both broad phases confirm FeMe CPU Vulkan Device/vendor0x10000.
Profile105 audits5093 unique required OS gates/5129 registrations,
23 required compiler fixtures and mandatory placement/residency callbacks.
Changed-line LLVM formatting and staged whitespace pass. CPU artifact20,
stock WARP KMD ABI, binding tier1, product FL null and Vulkan advertisements
remain unchanged. Owned native MSAA allocation/views, public quality levels,
planes, complete format/sampling/root/volatility/public and broader W2
acceptance remain open.

#### Native image view shape compatibility

Retained original DXIL image kinds now distinguish nonarray1D/2D and single-
cube declarations from live multilayer/multicube native views. Array shaders
still accept singleton views because native DDI dimensions erase public
singleton arrayness. Volume behavior is unchanged. Shape checks run before
metadata preparation; dormant mismatches retain explicit errors while
accessed live two-layer2D replacements return E_INVALIDARG before output.
The finite and raw/structured/typed/comparison runtime fixtures include a
dormant wrong-shape slot and post-record active replacement. Twenty raw,
twenty-two structured, twenty-two typed, twenty comparison and sixteen finite
null/non-null output variants retain real inputs, live rebinding, zero extents,
partial failure, full allocation guards and balanced lifetimes.

The focused image file reached its cumulative480-second limit during final
comparison cases without earlier functional failures. Full `check-feme`
without that short override passes **4464** / **15** skipped /
**10** unsupported in1026.54s, including every shape case. Strict callbacks
pass **65/65** in14.61s, and full native/reference/coexistence passes
**5129/5129** in962.30s, including existing scalar/array/singleton/cube views.
Both broad phases confirm FeMe CPU Vulkan Device/vendor0x10000.
The instructions now clarify cumulative LIT file timeouts on this shared host.
Profile104 audits5093 unique required OS gates/5129 registrations and preserves
mandatory placement/residency callbacks. Changed-line LLVM formatting and
staged whitespace pass. Bridge20/artifact20, stock WARP KMD ABI, binding tier1,
product FL null and Vulkan advertisements remain unchanged. Plane/MSAA,
complete format/sampling/root/volatility/public and broader W2 acceptance
remain open.

#### Typed native descriptor component compatibility

Bridge20 retains original typed buffer/image scalar class (float/normalized,
uint, sint) through owned requirements and command/submission snapshots,
including alias consistency. Finite/runtime table resolution compares live
SRV/UAV view formats before metadata preparation. The shared native format
classifier admits only supported typed formats; unknown/typeless formats do
not default to float. Raw/structured kind/stride rules stay independent.
Dormant component mismatches retain explicit errors without rejecting dispatch;
active mismatches fail before reads, including otherwise valid null views.

Original-DXIL `Buffer<uint>` runtime arrays now execute actual source/output
allocations and valid live rebinding beside float image/sampler arrays and an
independently raw sentinel. Signed-buffer and unsigned-image replacements fail
after recording, while dormant counterparts remain legal. Eighteen raw,
twenty structured, twenty typed, eighteen comparison and fourteen finite
null/non-null output variants retain zero extents, partial failure, full64KiB
allocation guards and balanced lifetimes. Root capture covers scalar classes
through vector types and reachable helpers for typed buffers, textures and
multisample texture metadata.

Root tests **30/30** and the focused original-DXIL fixture pass (368.63s).
Full assertions-enabled FeMe **4464** passed / **15** skipped /
**10** unsupported in610.52s, strict MSVC callbacks **65/65** in12.10s and
full native/reference/coexistence **5129/5129** in529.28s pass. Both broad
phases confirm FeMe CPU Vulkan Device/vendor0x10000. Profile103 audits5093
unique required OS gates/5129 registrations and preserves mandatory placement/
residency callbacks. Changed-line LLVM formatting and staged whitespace pass.
Artifact20, stock WARP KMD ABI, binding tier1, product FL null and Vulkan
advertisements remain unchanged. Arrayness, plane/MSAA, complete format/
sampling/root/volatility/public and broader W2 acceptance remain open.

#### Accessed finite native table descriptor validation

Finite owned table rows now use the retained shader heap class for class-
specific preparation, rather than deriving class from current slot contents.
The optional descriptor callback is connected whenever a table is present.
Finite namespace/class, buffer kind/stride, image base dimension and sampler
comparison mode mismatches retain explicit errors and only fail on executed
access. Mixed/uninitialized dormant slots no longer cause eager preparation
failure or become accepted invalid nulls. Direct root descriptors and
root-validated static samplers retain their existing paths.
Bridge19/artifact20 and the stock WARP KMD ABI are unchanged.

The original-DXIL finite300-row and retained901-row controls include dormant
wrong-class, uninitialized, wrong-dimension and wrong-mode slots. Twelve
finite null/non-null output variants check actual raw/image inputs, valid
live descriptor replacement, active class/kind/dimension/mode denial,
unchanged source allocations, full64KiB guards, root destruction, pool-reset
submission ownership and balanced teardown. Existing runtime ordinary/
structured/comparison controls retain independent extents and partial failure.
This is not complete finite type, visibility/volatility or public admission.

Initial focused original-DXIL acceptance passes in212.15 seconds; the final
dormant-uninitialized extension also passes in the full assertions-enabled
FeMe suite: **4463** passed / **15** skipped / **10** unsupported in607.94
seconds. Strict MSVC callbacks **65/65** in12.65 seconds and full native/
reference/coexistence **5129/5129** in1027.18 seconds pass, with confirmed
FeMe ICD before both broad phases. Profile102 audits5093 unique required OS
gates/5129 registrations and preserves mandatory placement/residency callbacks.
Changed-line LLVM formatting passes. Binding tier1, product FL null and Vulkan
advertisements remain unchanged; broader W2 and CTS acceptance remain open.

#### Accessed runtime sampler comparison modes

Bridge19 exports the existing original shader sampler mode0 ordinary/1
comparison and retains it in command/submission rows and alias consistency.
Execution-time runtime sampler classification compares it to the live filter
reduction mode. Minimum/maximum reduction remain ordinary, rather than being
misidentified by a nonzero reduction mask. Dormant mismatches carry explicit
errors without rejecting dispatch; actual accesses fail before output.
Older/truncated PODs are rejected. Artifact20 and the WARP KMD ABI stay.

Original-DXIL SampleLevel and SampleCmpLevelZero arrays exercise both shader
modes, dormant mismatches and live active ordinary/comparison replacement.
Sixteen raw ordinary, eighteen structured ordinary and sixteen raw comparison
native output variants execute null/non-null inputs, point/linear filtering,
ordinary min/max reduction and live comparison-function changes with exact
output. Prior class/kind/stride/dimension failures, empty extents, partial-wave
completion, unchanged source allocations, full64KiB guards and balanced
lifetime remain covered. Output failures now identify the case and first
mismatching word instead of returning an unexplained false.

The initial focused original-DXIL fixture passes in160.52 seconds; the final
min/max reduction extension passes in the full assertions-enabled suite.
Full FeMe **4463** passed / **15** skipped / **10** unsupported in466.31 seconds,
strict MSVC callbacks **65/65** in13.76 seconds and full native/reference/
coexistence **5129/5129** in601.69 seconds pass. Both broad phases confirm
FeMe ICD identity. Profile101 audits5093 unique required OS gates/5129
registrations and preserves placement/residency callbacks. Changed-line LLVM
formatting passes. Binding tier1, product FL null and Vulkan advertisements
are unchanged; full sampling/root/volatility/public and other W2 acceptance
remain open, CTS absent.

#### Accessed runtime texture base-dimension compatibility

Bridge18 appends the original DXIL texture resource kind to retained binding
requirements. Capture follows reachable helpers and preserves ordinary,
multisample and feedback kinds independently of heap class. Owned command
and submission rows retain this value and include it in alias consistency.
Execution-time runtime image classification compares the live SRV/UAV base
dimension to the shader1D/2D/3D/cube family before metadata preparation.
Unsupported kinds and mismatches carry explicit descriptor errors; dormant
slots do not fail and actual accesses report E_INVALIDARG before reads.
Older/truncated bridge PODs are rejected; artifact20 and stock WARP KMD stay.

Original-DXIL raw/structured runtime fixtures now retain a dormant null1D view
inside their2D range and repeat active live wrong-dimension replacement.
Fourteen raw and sixteen structured native null/non-null output variants
preserve real input/output allocation guards, zero extents, live rebinding,
partial failure and balanced lifetime. Active dimension mismatch writes no
output and does not invent device removal. The native DDI shares one base
dimension between array/nonarray views; this is not arrayness, component type,
plane or multisample compatibility acceptance.

Root capture **29/29** and focused original-DXIL image/runtime acceptance
pass in81.46 seconds. Full assertions-enabled FeMe **4463** passed /
**15** skipped / **10** unsupported in409.33 seconds, strict MSVC callbacks
**65/65** in11.47 seconds and native/reference/coexistence **5129/5129**
in585.13 seconds pass. Both broad phases confirm FeMe ICD identity.
Profile100 audits5093 unique required OS gates/5129 registrations and retains
placement/residency callbacks. Changed-line LLVM formatting passes.
Binding tier1, product FL null and Vulkan advertisements remain unchanged;
complete runtime image/type/format/volatility/public and other W2 acceptance
remain open; CTS absent.

#### Owned structured runtime arrays and accessed stride validation

The original-DXIL runtime image fixture adds unbounded
`StructuredBuffer<uint3>` arrays. Retained12-byte shader stride, two-element
views and a nonzero element load execute through fourteen null/non-null native
output variants. An independent raw sentinel uses the same backing allocation
with its own raw descriptor kind. Existing mixed dormant slots, active all-class
and kind rejection, valid live rebinding, heap-end zero extent, partial-wave
completion, full64KiB allocation guards and balanced teardown remain covered.
An otherwise valid structured descriptor with16-byte stride replaces an
accessed slot after recording; execution returns E_INVALIDARG before reading
it, without device removal or output writes. Null and non-null cases both pass.

Focused original-DXIL image/runtime acceptance passes in74.84 seconds.
Full assertions-enabled FeMe **4462** passed / **15** skipped /
**10** unsupported in535.46 seconds, strict MSVC callbacks **65/65** in11.21
seconds and full native/reference/coexistence **5129/5129** in303.12 seconds
pass. Both broad phases confirm FeMe ICD identity. Profile99 audits5093
unique required OS gates/5129 registrations and placement/residency callbacks.
Changed-line LLVM formatting passes. Bridge17/artifact20, stock WARP KMD ABI,
binding tier1, Vulkan advertisements and product FL null are unchanged.
Complete structured/typed runtime format, counter, root/volatility and public
higher-tier acceptance remain open, as do the other W2 contracts; CTS absent.

#### Non-null owned runtime inputs and live rebinding

The original-DXIL native runtime fixture now repeats all six null-input
variants with actual raw buffer and two-mip R32_FLOAT2D resources.
Distinct callback allocation handles share one device owner; scoped callback
installation/restoration supports their creation and destruction without
changing ordinary fixture behavior. Five lanes select different buffer views,
point/linear samplers and selected mips. Valid post-record buffer, image and
sampler replacement changes actual output, proving live resolution rather than
record-time descriptor snapshots. Active class/kind rejection, empty extents
and preserved first-wave output are repeated with these real inputs.
All three64KiB allocation guards are checked; both input allocations remain
byte-for-byte unchanged, including unused texels, mips and padding.
Each allocation locks/unlocks/deallocates exactly once and shared-owner
resource/heap/context/fence counts balance.

The initial focused image/runtime fixture passes in39.15 seconds; the final
live-rebinding extension passes in the full assertions-enabled FeMe suite:
**4462** passed / **15** skipped / **10** unsupported in669.71 seconds.
Strict MSVC callbacks **65/65** pass in11.28 seconds and full native/reference/
coexistence **5129/5129** in1038.08 seconds, with confirmed FeMe ICD before
both broad phases. Profile98 audits5093 unique required OS gates/5129 native
registrations and retains required placement/residency callbacks.
Bridge17/artifact20, stock WARP KMD ABI, binding tier1, Vulkan advertisements
and product FL null are unchanged. This is scoped native DDI allocation
evidence, not public higher-tier admission or complete runtime format/dimension/
volatility/resource-lifetime coverage; W2 and CTS remain open.

#### Live owned unbounded heap extents

Bridge17 retains original shader heap class, buffer view kind and structured
stride, independently of register namespace. Owned recording derives dense
extents from the live table base, range offset, heap capacity and register
domain; a heap-end offset yields a legal zero extent. It never enumerates
UINT32_MAX. Extents are deduplicated and deep-copied into submission snapshots.
Execution-time preparation under the descriptor lock keeps explicit errors
for mixed/uninitialized slots. The cooperative callback translates physical
indices into original class-specific input indices and rejects actual invalid
accesses before descriptor/data reads; dormant invalid slots remain legal.

Original-DXIL native buffer/image/sampler arrays beside a finite UAV execute
five lanes across two waves. The existing allocation fixture supplies real
owned output and checks every byte of its64KiB backing. Controls cover live
wrong buffer/image/sampler class, wrong buffer kind, empty adjacent extents,
source-root destruction, pool-reset snapshots and balanced lifetime. An
invalid sampler in the second wave preserves the first four lanes' writes.
E_INVALIDARG reports an error without inventing device removal. Independent
fixture cases reset fake fence IDs only after contexts/fences are torn down.
Borrowed callback identity and invalid opt-in tests also pass.

Root capture **28/28** and compiler **12/12** (53.44 seconds) pass. Full FeMe
**4462** passed / **15** skipped / **10** unsupported in209.65 seconds,
callbacks **65/65** in10.68 seconds and native/reference/coexistence
**5129/5129** in342.28 seconds pass. Standalone MSVC /W4 /WX builds pass;
both broad phases confirm the FeMe ICD. Profile97 audits5093 unique required
OS gates/5129 registrations and required placement/residency callbacks.
Artifact20, stock WARP KMD ABI, binding tier1, default Vulkan behavior and
product FL null remain unchanged. Non-null owned runtime image inputs, complete
volatility/resource-lifetime and public higher-tier acceptance remain open,
as do the other W2 contracts; this is not W2 closure or CTS evidence.

#### Executed-descriptor validation compiler prerequisite

Artifact20 appends an optional class/physical-index callback to the cooperative
compute guard. SIMDize threads its argument before widening actual operations;
EntryWrapper reuses it instead of appending a second argument. Callback effects
remove incompatible function attributes and keep uniform consumer chains
lane-aware. Validation occurs after runtime bound lookup, per active in-heap
buffer/image/sampler operation, including unmasked metadata. Dormant handles,
inactive/OOB indices and samplers beside OOB images do not poll.
Failure records the first error and substitutes an OOB index/false mask before
descriptor/data reads; null callbacks and valid OOB sampler defaults preserve
behavior. Dispatch bytes, bridge16 PODs and stock WARP KMD ABI are unchanged.

CPU fixtures cover callback-dependent uniform results, partial waves, dormant
mixed runtime slots, active buffer/image/sampler rejection, query-level/sample
metadata and complete output guards. Three new compiled-stage cases plus
extended image/sampler coverage pass with the existing CPU controls: **35/35**.
The new SIMDize/EntryWrapper phase fixture passes both pipelines. Initial
development exposed a missing guard argument at SIMD lowering; early threading
and wrapper reuse resolve the crash. The metadata fixture also explicitly
provides a non-null data identity, matching existing query semantics without
reading the pointed-to data.

Full assertions-enabled FeMe **4462** passed / **15** skipped / **10** unsupported
in217.07 seconds, callbacks **65/65** in11.92 seconds and full native/reference/
coexistence **5129/5129** in348.45 seconds pass. Both broad phases confirm FeMe
ICD identity. Profile96 audits5093 unique registered OS gates and required
placement/residency callbacks. Changed-line LLVM formatting passes.
Owned native slot classification, live unbounded extents, volatility and
higher-tier public admission remain open. This is a compiler prerequisite,
not W2 closure; binding tier1, Vulkan advertisements, product FL null and
CTS status remain unchanged.

#### Count-sized native root table ranges

Native validation, public serialization conversion, owned root storage and
command-list snapshots no longer share a fixed64 table-row budget.
Checked count accumulation precedes fallible allocation; separate root
parameter/DWORD and existing static-sampler limits remain unchanged.
Root creation allocates before private publication; changing a command-list
root stages its deep copy before replacing prior metadata or clearing bindings.
Source-root destruction cannot invalidate retained recording ranges.
Protocol counts, available memory and the existing64KiB serialized-root
guard still bound preparation. Bridge16/artifact19 and WARP KMD ABI do not change.

The existing901-binding native control additionally uses an81-range table
plus three other tables. Caller metadata mutation after root creation and
source-root destruction before dispatch recording preserve root/pipeline/list
snapshots. Submission copies survive source-pool reset and execute with
balanced resource/context/fence teardown. Late overlap and combined row-count
overflow reject native size/creation with untouched private output bytes.
This is native finite metadata/recording evidence, not higher-tier public or
owned unbounded dispatch acceptance.

Focused root/image controls **2/2** pass in18.04 seconds and all compiler
controls **12/12** in50.57 seconds. Full FeMe **4458** passed / **15** skipped /
**10** unsupported in210.98 seconds; callbacks **65/65** in10.79 seconds and
full native/reference/coexistence **5129/5129** in303.08 seconds pass.
Both broad phases confirm FeMe ICD identity. The initial MSVC /WX standalone
build detected a shadowed local introduced by validation; renaming it fixes
the build without changing behavior, and compiler/native controls then pass.
Profile95 audits5093 unique registered OS gates/5129 registrations and retains
required placement/residency callbacks. Vulkan advertisements, binding tier1
and product FL null remain unchanged; full W2 and CTS remain open.

#### Explicit native borrowed runtime range extents

Bridge16 appends class/namespace/space/register/count extent metadata to the
private dispatch POD, retaining artifact19 and the stock WARP KMD ABI.
The native compiler enables checked runtime lookup only for unbounded compute
declarations. DXC encodes these declarations as zero counts; retained root
coverage and requirement enumeration now canonicalize those to UINT32_MAX.
No finite declaration count is inferred or substituted.

Borrowed preparation requires exactly one explicit extent for each reflected
variable declaration. It checks metadata size/identity, register/physical
overflow, duplicate/missing/unknown/finite rows and necessary input counts
before allocation/execution. Dense nonempty ranges require all descriptors;
zero extents remain valid. Count-sized descriptor storage and checked shared
preparation own the actual range table. Caller callback indices remain stable.

Original-DXIL unsized buffer/image/sampler arrays plus a second adjacent
buffer range execute beside a finite output. Supplied rows stay unchanged
while explicit300/299/zero extents change independently across classes.
Five-thread partial waves, reversed inputs, indices258/299, point/linear LOD,
rebinding, dormant accesses and complete source/output guards pass.
The shrunken buffer range cannot spill into the following sentinel range.
OOB images/buffers stay zero; OOB samplers retain the valid nearest/repeat
default instead of incorrectly forcing a valid image sample to zero.

Owned unbounded root metadata and retained pipeline validation pass, but
recording explicitly returns E_NOTIMPL before finite enumeration. Its rejected
list executes zero dispatches and balances queue/context/fence ownership.
Live owned extents and accessed mixed/uninitialized descriptor validation
remain open; dense borrowed execution is not higher-tier/public acceptance.
No dormant invalid native slot is silently substituted with a null descriptor.

All12 compiler controls pass (40.79 seconds before the final adjacent-range
extension, which also passes in the full suite). Full assertions-enabled FeMe
**4458** passed / **15** skipped / **10** unsupported in234.64 seconds;
callbacks **65/65** in10.95 seconds and native/reference/coexistence
**5129/5129** in343.30 seconds pass with confirmed FeMe ICD identity before
both broad phases. Profile94 audits5093 unique registered OS gates and5129
registrations, preserving required placement/residency callbacks.
Binding tier1, Vulkan advertisements and product FL null stay unchanged.
W2 remains open; CTS absent.

#### Dynamic native finite binding storage

Bridge15 removes fixed256 arrays from native recording, execution resolution
and borrowed descriptor preparation, retaining artifact19 and the C POD byte
layouts. Recording grows through owned fallible arrays. Submission snapshots
deep-copy only used rows before retaining pipelines/query ownership; failed
copies cannot destroy borrowed handles. Live descriptor classification under
the existing lock determines exact class counts for descriptors, image layouts
and executed-access spans before pointers are published.

Borrowed inputs, reflected finite prefixes, bindings, layouts, decode storage
and access contexts/guards are count-sized. Sorted input identity indices keep
the caller's callback indices stable and avoid quadratic matching. Recording
sorts/deduplicates aliased identities once, rejecting inconsistent targets.
Native allocation errors propagate E_OUTOFMEMORY; checked shared preparation
errors propagate instead of reaching cantFail. General compiler/JIT allocation
recovery is not promised.

Original-DXIL300-element buffer/image/sampler arrays exercise reversed input
order, indices258/299, a five-thread partial wave, point/linear explicit LOD,
callback identities, dormant descriptors, rebinding and source/output guards.
A native901-row all-null control additionally executes after source-pool reset,
testing recording growth, deep submission snapshots, live resolution and
balanced teardown. Null native resources are labeled separately from non-null
borrowed execution and existing application-resource controls.

Focused storage and all12 compiler controls pass (49.19 seconds). Full FeMe
**4458** passed / **15** skipped / **10** unsupported in254.46 seconds;
callbacks **65/65** in10.70 seconds and full native/reference/coexistence
**5129/5129** in365.45 seconds pass. FeMe ICD identity was confirmed before
both broad phases. Profile93 audits5093 unique registered OS gates,21 existing
fixture sources and5129 registrations, preserving required placement/residency
callbacks. Binding tier1, normative root/heap limits,
Vulkan advertisements, WARP KMD ABI and product FL null stay unchanged.
Native unbounded extent contracts/execution, higher-tier public acceptance and
W2 remain open; CTS absent.

#### Opt-in runtime-backed compute binding indices

Artifact19 consumes two reserved compute slots for the owned physical range
pointer/count without changing argument byte size or preceding offsets.
Compute modules explicitly enabling feme.cpu.unbounded_bindings normalize
zero/UINT32_MAX declarations into reflection-index lookups, not fixed slots.
SIMDize checks the table pointer/count, each runtime extent and index addition,
retaining lane-aware consumer chains and existing OOB resource semantics.
Default CPU/Vulkan admission stays unchanged; CompiledStage rejects malformed
flags, reference/noncompute opt-ins, missing range tables and conflicting
reserved marker symbols (including aliases, without an unsafe function cast).

End-to-end CPU tests execute multiple divergent raw-buffer ranges beside finite
and native-dynamic bindings, plus divergent image/sampler arrays with explicit
LOD, point/linear filtering, partial waves, rebinding and complete output guards.
The sampler OOB oracle preserves the existing valid nearest/repeat default,
not a zero sample from a valid image. Initial implicit compute sampling was
correctly unsupported; explicit LOD and valid mip layout/count fix the fixture
without broadening sampling admission. Phase coverage checks reflection IDs
across all classes while finite-only/default rejection controls remain.

Validation: affected CPU **32/32**, normalization **15/15**, full FeMe **4457**
passed / **15** skipped / **10** unsupported in187.59 seconds, callbacks
**65/65** in10.68 seconds and native/reference/coexistence **5129/5129**
in315.81 seconds. Both broad phases confirm FeMe ICD identity. A preceding
full repeat exposed a seed325 differential-harness mismatch; the isolated
test and the full repeat then passed without code changes. This transient
is recorded, not asserted fixed. Compiled ABI
assertions compare the previous artifact18 struct's byte size and preceding
offsets and verify exactly two reserved-slot positions. Profile **v92** retains
bridge14, the native capacity/tier, stock WARP KMD ABI, Vulkan advertisements
and product FL null. Native WARP explicitly rejects an enabled source flag until
live root-heap recording/resolution and bridge preparation are connected.
Native unbounded execution, fixed binding storage removal and W2 acceptance
remain open; CTS remains absent.

#### Checked runtime-backed bound-range materialization

CPU host preparation now materializes multiple reflected UINT32_MAX buffer,
image and sampler ranges using actual supplied descriptor counts, after finite
and native-dynamic slots. It owns descriptor copies and reflection-ordered
physical range extents without reserving UINT32_MAX slots or guessing a finite
shader declaration. Missing variable bindings have empty extents. Finite
padding, qualified register namespaces and dynamic indices stay unchanged;
finite-only dispatches do not allocate a range table.

Checked dispatch preparation validates all physical sizes, finite prefix bounds,
register extents, root-constant size and ambiguous variable bindings before
descriptor copies. JIT dispatch returns errors instead of aborting through the
retained low-level contract API. Focused cases cover all three classes, multiple
variable ranges, rebinding, owned descriptor snapshots, missing bindings,
namespace ambiguity, SIZE_MAX/uint32 and combined-range overflow, and unchanged
output when dispatch preparation fails.

Validation: focused **29/29**, full FeMe **4453** passed / **15** skipped /
**10** unsupported in234.07 seconds, callbacks **65/65** in10.89 seconds,
and native/reference/coexistence **5129/5129** in348.45 seconds, with confirmed
FeMe ICD identity before both broad phases. Profile91, bridge14/artifact18,
native binding capacity, stock WARP KMD ABI, default Vulkan advertisements and
product FL null remain unchanged. This is the materialization prerequisite,
not unbounded shader execution: normalization/runtime lookup, entry-ABI
plumbing, live root-heap recording/resolution and native capacity/acceptance
remain open. W2 remains open and CTS absent.

#### Opt-in pure unconditional compute self-loops

Linearize now preserves a side-effect-free unconditional self-loop only in an
opt-in compute entry function and only at the whole-function walk boundary.
Both validation and mutation stop at the same self-loop instead of revisiting
it as a second divergent root (the reproduced L375 rejection). EntryWrapper
then supplies the cooperative exit. Default CPU/Vulkan, noncompute/helper and
side-effectful/general no-exit admission is not broadened.

A phase test checks successful opt-in preservation, unchanged default,
noncompute and side-effectful rejection, no spurious diagnostics and valid IR.
A CompiledStage test cancels a literal unconditional self-loop tagged noreturn
and memory(none), exercising callback-compatible attribute removal. The existing
original-DXIL fixture also adds a validated runtime-GroupID loop with an
observable recurrence that is genuinely nonterminating for the dispatched group.
The existing cancellation harness checks all four causes, positive status and
unchanged outputs/padding. Literal HLSL while(true) without a break is rejected
by DXC validation; no disabled-validation fixture or system WARP hang is used.

Validation: phase **1/1**, CPU guards **5/5**, compiler **12/12** in47.18 seconds,
callbacks **65/65** in10.77 seconds, full FeMe **4449** passed / **15** skipped /
**10** unsupported in225.98 seconds, and native/coexistence **5129/5129**
in331.42 seconds. Both broad phases confirm FeMe ICD identity. Profile **v91**
audits **5093** unique registered OS gates / **21** existing native sources /
**5129** registrations, preserving the two required callback gates.
Bridge14/artifact18, dispatch layout, stock WARP KMD ABI, default Vulkan behavior/
advertisements and product FL null remain unchanged. General loop/barrier,
removal/resource and W2 acceptance remain open; CTS remains absent.

#### Cooperative compute loop and wave cancellation

Private bridge14/artifact18 adds optional borrowed execution guards and consumes
one reserved compute-dispatch pointer without changing the argument byte size
or stock WARP KMD ABI. Only compute modules enabling
`feme.cpu.cooperative_execution = 1` are instrumented. Polls are added after
barrier outlining at supported natural loop headers and before/after each
wave/region call. Persistent first failure unwinds the whole group before later
waves/regions and their spill reads; completed writes are not rolled back.
Callback-incompatible memory/termination attributes are removed from guarded
functions, and helper identity is local to the pass rather than trusted from
input function attributes.

Owned WARP dispatches enable cooperative polling. Borrowed bridge callers
retain group-only polling by default; explicit flags require an execution
callback. Unknown flags, old/truncated descriptors and invalid compute guard
callbacks/module flags/reference use reject explicitly. Zero groups do not
poll, positive status normalizes to E_UNEXPECTED and an earlier resource-access
failure wins over execution cancellation.

Four focused CPU tests cover a genuinely nonterminating resource-free loop,
a supported uniform barrier loop across partial waves, opt-in/callback
validation and malformed/reference flags. Existing original-DXIL/DXBC fixtures
add long pure loops, denied access followed by a pure loop, all four removal
causes, positive status, no-work, unchanged buffers/padding, cancellation before
a barrier and exact completed first-wave writes with later waves untouched.

Validation: CPU guard tests **4/4**, compiler fixtures **12/12** in35.51 seconds,
callbacks **65/65** in10.75 seconds, full FeMe **4447** passed / **15** skipped /
**10** unsupported in240.94 seconds, and full native/coexistence **5129/5129**
in335.89 seconds. Both broad phases confirm FeMe ICD identity. Profile **v90**
audits **5093** unique registered OS gates / **21** existing unique native
sources / **5129** registrations and the two existing required callback gates.
Vulkan behavior/advertisements and product FL null remain unchanged; CTS is
absent. Unconditional no-exit cycles and rotated/nonuniform barrier shapes still
fail existing CPU admission; blocking runtime calls and arbitrary native
preemption are not implemented. Broader removal/resource and W2 acceptance
remain open.

#### Native removed-device resource operation rejection

Valid resource/heap creation, placed-alias publication, make-resident and evict
entries now return the first retained removal cause before constructing caller
private outputs, publishing logical resources or invoking KMD callbacks.
CPU-only pageable metadata also cannot publish successful residency outputs
after removal. Destruction and failed-cleanup retries remain available.
These entry checks do not serialize or preempt already in-flight operations.

Existing owned callback/compiler fixtures cover all four removal HRESULTs,
allocation/residency/eviction callback counts, unchanged private-output
sentinels and paging fence/wait-mask outputs, no placed-alias publication,
CPU-metadata-only residency, every unchanged backing byte and balanced release.
The wake-failure fixture now uses an independent device rather than manually
resetting retained removal, and later creation verifies first-cause rejection
without another allocation callback.

Validation: compiler fixtures **12/12** in47.13 seconds, callbacks **65/65**
in10.85 seconds, full FeMe **4443** passed / **15** skipped / **10** unsupported
in215.87 seconds, and full native/coexistence **5129/5129** in358.40 seconds.
Both broad phases confirm FeMe ICD identity. Profile **v89** retains **5093**
unique registered OS gates / **21** existing unique native sources / **5129**
registrations and the two existing required callback gates.
Bridge13/artifact17, WARP KMD ABI, Vulkan behavior/advertisements and product
FL null remain unchanged. CTS is absent; broader removal/resource and W2
acceptance remain open.

#### Native callback-observed device removal retention

One shared owned-device helper now retains the first DXGI removal/hung/reset/
driver-internal error from supported context/fence and heap allocation/lock/
unlock/deallocation/make-resident/evict callbacks, not just queue execution.
Returned HRESULTs wake every shared-event readiness waiter without requiring
a SetError notification or an existing queue. Ordinary failures do not remove
the device. Wake errors are explicitly reported without replacing the cause.
Cleanup retains a later removal even when an earlier ordinary failure remains
the operation's returned/reported error.

Existing owned callback fixtures cover all four causes through allocation,
lock, unlock, deallocation and residency, unsuccessful paging outputs, shared
waiters, first-cause preservation, explicit wake failure and balanced cleanup
retry. The real held-queue fixture adds a returned context-creation failure,
bounded teardown, post-removal rejection and balanced contexts/fences/events.
Repeated testing exposed a fixture race between claiming the first worker
failure and notifying the runtime; notification is now checked after worker
join. Twenty synchronized DXBC DDI repeats pass.

Validation: compiler fixtures **12/12** in34.42 seconds, final affected
compiler fixtures **3/3** in5.73 seconds, callbacks **65/65** in10.64 seconds,
full FeMe **4443** passed / **15** skipped / **10** unsupported in293.84 seconds,
and full native/coexistence **5129/5129** in379.81 seconds. Both broad phases
confirm FeMe ICD identity. Profile **v88** retains **5093** unique registered
OS gates / **21** existing unique native sources / **5129** registrations and
requires the existing residency callback gate as well as placement.
Bridge13/artifact17, WARP KMD ABI, Vulkan behavior/advertisements and product
FL null remain unchanged. CTS is absent. Other removal sources, resource-free/
nonterminating group preemption, full residency/shared/reserved/DRED and broader
W2 acceptance remain open.

#### Native cooperative workgroup and resource-access removal polling

Private bridge **13** appends an optional borrowed execution-status callback.
Dispatch polls before and after every workgroup, returning an explicit failure
and stopping later groups. Native status reads the retained device removal
result; actual buffer/image/counter access also checks it inside a group.
Zero-group dispatches do not poll. Positive HRESULTs normalize to E_UNEXPECTED
and earlier resource-access failures retain precedence.

Existing original DXBC/DXIL 30-thread partial-wave fixtures exercise cancellation
before any group, immediately after the first completed group, unchanged later
tiles/padding, zero-work no-poll behavior, positive-result rejection, first-error
precedence and successful polling across all six groups. ABI12/truncated PODs
and context-only callbacks are rejected before dispatch. This adds no new
fixture source or runtime descriptor/artifact layout.

Validation: compiler fixtures **12/12** in47.92 seconds, callbacks **65/65**
in10.65 seconds, full FeMe **4443** passed / **15** skipped / **10** unsupported
in227.59 seconds, and full native/coexistence **5129/5129** in349.69 seconds.
Both broad phases confirm FeMe ICD identity. Profile **v87** audits **5093**
unique registered OS gates / **21** existing unique native sources / **5129**
registrations. Artifact17, existing WARP KMD ABI, default Vulkan behavior/
advertisements and product FL null remain unchanged. CTS is absent.

This is cooperative cancellation at workgroup and actual data-access boundaries,
not preemption inside resource-free or nonterminating groups. Other removal
sources, complete residency/shared/reserved/DRED and broader W2 acceptance
remain open.

#### Native execution-batch state history and promotion/decay

One owned execution scope spans each complete ExecuteCommandLists submission.
Actual CBV/non-pixel SRV/UAV/counter/copy/predicate/query/indirect/immediate
spans carry their required state; metadata/inactive/OOB/empty spans do not
promote. Lazy per-resource/subresource history retains initial states and
validates complete before-state masks before atomic transition updates.
Split ends publish their after-state; pending entries survive batch completion.

COMMON promotion supports eligible reads and exclusive writes, including
combined implicit read states but excluding implicit ordinary-texture UAV
writes. Explicit COMMON barriers accept promotable before-states. Completion
decays only actually touched buffer/simultaneous/copy-queue/implicit-read
subresources, never between lists or on unrelated resources. Explicit ordinary
texture states persist. Checked serial allocation and allocation errors cannot
become successful accesses. Cleanup walks the live registry rather than storing
resource pointers across commands.

Existing owned callback/compiler fixtures cover ordinary and combined history,
incompatible accesses, exact before states, atomic whole-span/whole-resource
failures, independent mips, all admitted decay classes, empty batches, pending
splits and serial exhaustion. The selected-mip original-DXIL image fixture now
uses batch-aware guards and a matching read-to-COMMON split after promotion.
An initial fixture build used an incorrect SDK enum name; replaced the needless
casts with the SDK's typed flag operators before running the corrected binary.

Validation: corrected compiler fixtures **12/12** in81.81 seconds, callbacks
**65/65** in10.90 seconds, focused native **216/216** in7.81 seconds,
full native/coexistence **5129/5129** in333.01 seconds, and full FeMe
**4443** passed / **15** skipped / **10** unsupported in190.63 seconds.
Both broad phases confirm FeMe ICD identity. Profile **v86** audits **5093**
unique registered OS gates / **21** existing unique native sources / **5129**
registrations. Bridge12/artifact17, existing WARP KMD ABI, default Vulkan
behavior/advertisements and product FL null remain unchanged. CTS is absent.
Broader root/resource/sampling/queue/removal contracts keep W2 open.

#### Native executed shader image guards and lazy BC decoding

Image descriptors now borrow the same optional resource guard as buffers.
All nineteen central runtime texel fetch/store/atomic address helpers validate
after existing bounds/mask checks. Metadata, null/OOB/inactive accesses and
border-only samples do not consume data. Native dispatch retains original image
resource handles and validates exact physical byte spans through the borrowed
resource-access context; selected mips/layers remain independent.

Guarded BC bindings allocate decoded storage without reading compressed bytes.
Actual texel access maps back to the original block, validates its span, then
decodes/cache-publishes that block under a per-image lock. Cached accesses still
validate source permission. This handles permission becoming available between
preparation and execution without an eager read or deferred-zero fallback.
Unguarded BC bindings retain existing eager decoding.

Protected PAGE_NOACCESS fixtures cover denied/empty/dormant bindings for all
fourteen BC formats, with existing independent numeric/source/output oracles.
An isolated original-DXIL five-thread owned texture fixture checks two selected
mip texels, three OOB lanes, dormant dimensions, independent pending mips,
denied selected-mip access, zero groups and matching-END restoration. Its first
run exposed buffer-shaped mock KMD allocation expectations; the fixture now
requires the precise texture dimension/height/array/mip shape, without weakening
the mock. Conditional declarations preserve unrelated entry-point reflection.

Artifact ABI **17** changes image descriptor stride from80 to88 bytes on ARM64
and requires rebuilding older hosts/artifacts. Private bridge **12** rejects
old/truncated image callback PODs. Buffer guard semantics, existing WARP KMD ABI,
default Vulkan behavior and capability advertisements remain unchanged.

Validation: compiler fixtures **12/12** in48.81 seconds, callbacks **65/65**
in10.82 seconds, full FeMe **4443** passed / **15** skipped / **10** unsupported
in197.59 seconds, and full native/coexistence **5129/5129** in338.94 seconds.
Both broad phases confirm FeMe ICD identity. Profile **v85** audits **5093**
unique registered OS gates / **21** existing unique native fixtures / **5129**
registrations, with bridge12/artifact17 and product FL null. CTS remains absent.
Ordinary state history/promotion/decay, broader resource/root/format/sampling
contracts and remaining removal/residency/shared/reserved/DRED acceptance keep
W2 open.

#### Native executed shader buffer/counter access guards

Optional CPU descriptor guards validate actual buffer byte spans only after
kind, bounds, active-lane and UAV checks. Counter updates validate their own
four-byte storage before the atomic operation. Metadata-only dimensions,
null/OOB/inactive accesses and zero-group dispatches do not consume data.
Data and counter pointers remain actual storage pointers; validation failures
invoke an explicit failure recorder. The native bridge returns the first
recorded error after the group and stops subsequent groups.

Native validators borrow the existing locked resource-access context and
check exact handle/GPUVA/counter spans against pending splits. Inline constants
are explicitly private storage; absent spans do not become successful accesses.
The default-null descriptor guard preserves Vulkan behavior. Artifact ABI
**16** changes buffer descriptor stride and requires rebuilding dependent
hosts and artifacts; bridge **11** rejects old/truncated dispatch layouts.
The existing WARP KMD ABI is unchanged.

Existing DXBC/DXIL fixtures cover denied accesses without buffer writes,
30-thread partial-wave callback counts, inactive CBVs, zero groups, owned
pending-buffer rejection and matching-END restoration with complete padding
guards. An isolated original-DXIL five-thread counter-only entry checks the
counter flag and exact extent, denied-counter preservation, no callbacks for
inactive lanes, stopping later groups, and unchanged payload/counter padding.
Its declaration is conditional so unrelated entry-point reflection stays
unchanged. The first full run exposed the coupled old ABI15 unit expectation;
updated it to ABI16 without changing other expectations.

Validation: compiler fixtures **12/12**, counter/ABI focused controls pass,
callbacks **65/65**, focused native **216/216**, and corrected full FeMe
**4443** passed / **15** skipped / **10** unsupported in 202.82 seconds.
Full native/coexistence passes **5129/5129** in 572.75 seconds; both broad
phases confirm FeMe ICD identity. Profile **v84** audits
**5093** unique registered OS gates / **21** existing unique native fixtures
and **5129** registrations, with product FL null. Vulkan advertisements
remain unchanged and CTS remains absent.

Pending shader image accesses and eager BC materialization, ordinary state
history/promotion/decay, other removal/residency/shared/reserved/DRED contracts
and broader W2 acceptance remain open. This is not W2 closure.

#### Native queue-observed device-removal wakeups

The first queue-observed DXGI removed/hung/reset/driver-internal error now
latches an owned device-wide result and signals a shared manual-reset event.
Every queue retains that event under the device queue lock; the last reference
closes only after worker/context/fence cleanup. Readiness waits select either
removal or Ready, so another queue cannot remain blocked indefinitely on an
unsignaled readiness event after observed removal. Normal destruction still
drains pending work. Removed submissions skip owned commands, retain the
completion handshake, and subsequent queue creation/submissions report the
retained status.

Completion-side removal propagates independently of an earlier queue-local
failure. Existing compiler/DDI fixtures now use isolated devices and two fence
pairs to hold a second queue's readiness event. They bound teardown, test
readiness-side removal and completion-side removal after a failed wait, verify
post-removal rejection, and balance queue/context/fence/event references.
An intermediate propagation refactor incorrectly nested ordinary failure
reporting inside removal handling: the extended compiler/DDI run failed
**3/3**. Corrected the block structure without relaxing failure expectations;
the rebuilt fixtures pass **3/3**.

Validation: callbacks **65/65**, compiler/DDI **3/3**, focused native
**216/216**, full FeMe **4443** passed / **15** skipped / **10** unsupported
in 225.46 seconds, and full native/coexistence **5129/5129** in 341.80
seconds. Both broad phases confirm FeMe ICD identity. Profile **v83** audits
**5093** unique registered OS gates / **21** existing unique native fixtures.
Bridge **10** / artifact **15**, the existing WARP KMD, product FL null and
Vulkan advertisements remain unchanged. CTS remains absent.

Other removal sources, in-dispatch cancellation, complete residency/shared/
reserved resources and DRED remain open. Pending shader-access checks,
ordinary state history/promotion/decay and broader W2 acceptance also remain
open; this is not full removal or W2 closure.

#### Native pending nonshader data-access guards

Recorded copies/atomic primary elements, predicates, query resolves, immediate
writes and executed indirect argument/count reads now validate their nonempty
data spans against pending splits. Physical texture mip/layer overlaps reuse
the existing shared layout calculation; metadata queries, empty spans and
disjoint subresources remain legal. Matching partial ends restore only their
own spans. Shared transition locks protect pending metadata.

GPUVA metadata retains the largest eligible live logical extent. Actual data
requires a permitted logical alias covering the complete requested span; a
pending larger alias cannot shadow an allowed smaller alias, and implicit
placement backing cannot supply permission. Indirect maximum bounds remain
metadata-checked before the count-buffer read and actual clamped argument
access, including the no-count-buffer path. Zero executed records do not read
the argument buffer.

Existing heap fixtures cover pending metadata/data/empty distinctions,
disjoint mip/layer access, partial-end restoration and pending GPUVA aliases.
Initial builds caught SDK depth integer promotion and a callback-only unused
parameter; both were corrected before executing rebuilt binaries. Review
also caught and corrected argument checking inside the optional count-buffer
branch rather than after it.

Validation: callbacks **65/65**, compiler/DDI **3/3**, focused native
**216/216**, full FeMe **4443** passed / **15** skipped / **10** unsupported
in 219.67 seconds, and full native/coexistence **5129/5129** in 328.09
seconds. Both broad phases confirm FeMe ICD identity. Profile **v82** audits
**5093** unique registered OS gates / **21** native fixtures. Bridge **10** /
artifact **15**, the existing WARP KMD, product FL null and Vulkan
advertisements remain unchanged. CTS remains absent.

This scope covers recorded nonshader data commands, not shader descriptor
materialization or dynamic shader accesses. Ordinary state history,
promotion/decay, pending shader checks, removal and broader W2 acceptance
remain open.

#### Native live split pairing and retained barrier descriptions

Complete transition/UAV/ranged barrier descriptions now survive recording and
kernel-routed submission copies. Execution revalidates transition masks/
subresources and ranged metadata against live owned resources. Per-resource
SRW locks protect lazily allocated pending mip/layer entries. End-only
transitions require matching before/after states; duplicate begins and
conflicting ordinary transitions fail explicitly. Whole-resource validation
precedes every update, so failures cannot consume partial pending entries.
Separate logical resources retain independent metadata, and either split
half retains the existing stronger full CPU fence. Private UMD sizes are
negotiated normally; the 96-byte WARP KMD and compiler/Vulkan ABIs are unchanged.

Four new owned/reference normal/held controls complete split transitions in
separate submissions before original-DXIL SRV execution. Existing same-list
controls remain. The first focused run passed **7/8**: normal replay reused
captured END_ONLY commands without fresh begins. The probe now records fresh
matching begin preambles before replay; pairing checks were not relaxed.
Live copied/null descriptors and every source/output guard remain exact.

Validation: callbacks **65/65**, compiler/DDI **3/3**, split controls **8/8**,
full FeMe **4443** passed / **15** skipped / **10** unsupported in 204.84
seconds, full native/coexistence **5129/5129** in 315.20 seconds. Both broad
phases confirm FeMe ICD identity. Profile **v81** audits **5093** unique
registered OS gates / **21** native fixtures. Bridge **10** / artifact **15**,
product FL null and Vulkan advertisements remain unchanged. CTS remains absent.
Ordinary state history, promotion/decay, pending GPU-access checks, removal
and broader W2 acceptance remain open.

#### Native initial and transition state-mask validation

Owned initial resource states and both transition before/after masks now
reuse checked common/read/copy/UAV admission. Read-only combinations remain
legal; writes must be exclusive and UAV state requires resource eligibility.
Unknown bits report E_INVALIDARG; known unsupported graphics/depth/resolve/
video/ray/shading-rate states report E_NOTIMPL rather than being ignored.
Normal/split descriptions retain checked ownership and selected physical
subresources. CPU ordering and KMD/compiler/Vulkan ABIs are unchanged.
This validates masks, not execution-time state history or split pairing.

Validation: callbacks **65/65**, compiler/DDI **3/3**, selected native copy/
indirect/load controls **1432/1432**, full FeMe **4443** passed /
**15** skipped / **10** unsupported in 189.11 seconds and full native/
coexistence **5125/5125** in 300.97 seconds. Both broad phases confirm FeMe
ICD identity. Profile **v80** audits **5089** unique registered OS gates /
**21** native fixtures without expanding the matrix. Bridge **10** /
artifact **15**, unmodified WARP KMD, product FL null and Vulkan advertisements
remain unchanged. The CTS checkout remains absent. State tracking, promotion/
decay, split pairing, removal and broader W2 acceptance remain open.

#### Native mapped 1D and 3D SRV loads

Another 648 typed/typeless owned/reference normal/held controls extend all
26 mapped uncompressed formats and RGBA8 sRGB to 1D/array and 3D loads.
Dimension-specific bounds cover negative/upper x, upper array layer/full
volume depth and mip ranges; scalar 1D additionally checks negative mip.
Volume SRVs preserve zero origin and full selected-mip depth. Existing
independent numeric/signed/mapping/default oracles retain live dimensions,
nulls, fresh replay, held lifetime and every source/physical/output guard.
Compressed loads remain 2D-only and cube Load remains rejected.
No production runtime, ABI or Vulkan behavior change is needed.

Validation: expanded original-DXIL **1/1**, new native controls **648/648**,
callbacks **65/65**, full FeMe **4443** passed / **15** skipped /
**10** unsupported in 344.86 seconds, complete native/coexistence
**5125/5125** in 516.46 seconds. Both broad phases confirm FeMe ICD identity.
Profile **v79** audits **5089** unique registered OS gates / **21** native
fixtures: **1080** mapped uncompressed/sRGB dimensional loads plus
**224** BC loads, **1304** total. Bridge **10** / artifact **15**, existing
WARP KMD, product FL null and Vulkan advertisements remain unchanged.
The CTS checkout remains absent. Optional/depth/stencil/plane/MSAA, sampling
and broader resource/binding/synchronization acceptance keep W2 open.

#### Native mapped integer SRV loads

All eighteen mapped scalar/RG/RGBA 8/16/32-bit UINT/SINT formats now execute
288 owned/reference normal/held scalar/array2D Load controls on typed/typeless
storage. Existing original-DXIL fixtures include signed int4 variants and
explicit negative/upper coordinate, layer and mip bounds. Independent low-bit
extraction and sign-extension oracles cover negative signed 16/32-bit sources
and mixed signed-byte patterns. Blue/red selection, forced one/zero,
missing/OOB alpha defaults, nulls, selected live views and dimensions retain
exact source/subresource/footprint/upload/output guards through fresh replay
and held lifetime. Integer selectors reject non-integer format names.
No production runtime, bridge/artifact/KMD ABI or Vulkan behavior change.

Validation: expanded original-DXIL fixture **1/1**, new native integer loads
**288/288**, callbacks **65/65**, full FeMe **4443** passed /
**15** skipped / **10** unsupported in 200.03 seconds, complete native/
coexistence **4477/4477** in 370.73 seconds. Both broad phases confirm FeMe
ICD identity. Profile **v78** audits **4441** unique registered OS gates /
**21** native fixtures. All 26 mapped uncompressed formats, RGBA8 sRGB and
fourteen BC formats now have guarded typed/typeless scalar/array2D Load
execution: **656** controls total. Bridge **10** / artifact **15**,
unmodified WARP KMD, product FL null and Vulkan advertisements remain unchanged.
The CTS checkout remains absent; no CTS or W2 closure is claimed. Other
dimensions/optional formats and broader W2 acceptance remain open.

#### Native uncompressed floating SRV loads and OOB defaults

The eight mapped FP32/FP16/UNORM formats and RGBA8 sRGB now execute 144
owned/reference normal/held scalar/array2D Load controls on typed/typeless
storage. Independent FP32, half-bit and UNORM/sRGB oracles cover selected live
mips/layers, dimensions, blue/red mappings, forced one/zero and missing channels.
Negative/upper x, upper y/layer and mip bounds retain original-format OOB
defaults: absent alpha bypasses the SRV's alpha-zero mapping. Windows now opts
uncompressed SRVs into the same existing flag as compressed SRVs. Null/masked
and Vulkan results remain zero; no runtime implementation or ABI changes.
Fresh replay, held recording lifetime and every source/subresource/footprint/
upload/output guard remain exact.

Uncompressed and BC loads share selector parsing, fixture/oracle logic and
one registration loop. The first CMake generation caught a duplicated loop
inside dynamic/static sampling; moving these controls into the existing load
registration fixes it without running stale binaries. The float oracle uses
the mapped source channel rather than the output channel. Profile **v77**
audits **4153** unique registered OS gates / **21** native fixtures, with
**144** new uncompressed loads and **224** retained BC loads.

Validation: compiler/DDI/original-DXIL **5/5**, focused native **208/208**
(144 new loads plus 64 retained BC sRGB loads), callbacks **65/65**,
full FeMe **4443** passed / **15** skipped / **10** unsupported in
183.90 seconds, complete native/coexistence **4189/4189** in 272.29 seconds.
Both broad phases confirm FeMe ICD identity. Bridge **10** / artifact **15**,
unmodified WARP KMD, product FL null and Vulkan advertisements remain unchanged.
The CTS checkout remains absent. Other dimensions, integer/optional formats and
broader W2 acceptance stay open.

#### Native RG16 FLOAT buffers and texture views

Windows now maps R16G16_FLOAT through the existing shared two-channel FP16
packer/unpacker and four-byte element geometry. Matching R16G16 typeless views
and family-compatible bit copies are admitted; equal-size R32-family views
and typed-resource reinterpretation remain rejected. Existing generic float2/
half original-DXIL fixtures add 12 typed/mapped buffer SRV/UAV controls, 40
typed/typeless dimensional texture UAV controls and 112 dynamic/static
typed/typeless 1D/array, 2D/array, 3D and cube/array sampling controls.
Independent half-bit, missing-channel and FP32 border oracles, exact stored
bytes, selected views, dimensions, live descriptors, nulls, fresh replay and
complete guards retain normal/held lifetime coverage. No shared conversion,
Vulkan behavior or bridge/artifact/KMD ABI change is needed.

Validation: compiler/DDI/samplers **4/4**, new native controls **164/164**,
callbacks **65/65**, full FeMe **4443** passed / **15** skipped /
**10** unsupported in 433.12 seconds, complete native/coexistence
**4045/4045** in 320.52 seconds. Both broad phases confirm the FeMe ICD.
Profile **v76** audits **4009** unique registered OS gates / **21** native
fixtures. The mapped typed set is now 26 formats, with eight uncompressed
filterable formats plus sRGB. Bridge **10** / artifact **15**, existing WARP
KMD and complete product FL null remain unchanged. The CTS checkout remains
absent; both Vulkan inventories/report retain actual local regression scope
without a CTS claim. W2 remains open.

The first broad shell stopped before building because PowerShell's array
`-notmatch` guard returned unrelated summary lines despite the required device
being present. Joining the captured lines fixes the guard; the instruction
document records this process issue. It was not an ICD/device failure.

#### Native compressed texture loads and original-format OOB defaults

All fourteen BC1-BC7 typed/typeless scalar/array2D Load formats now execute
224 owned/reference normal/held controls. Existing encoded blocks and
independent first-row float oracles cover normalized16 channels, signed/HDR
values, palettes and sRGB. Original-DXIL float loads also exercise blue/red
component selections, forced one/zero, missing channels, selected 4x2 logical
tails and live layer ranges. Negative/upper x, upper y/layer and mip OOB
coordinates remain memory-safe. Source/readback/upload/footprint/output guards
remain exact through fresh replay and held recording teardown. The BC format
name table is shared with existing copy/sampler selectors.

The first selection passed 176/224 but failed 48 stock BC4/BC5/BC6 controls:
their OOB alpha is one even when the SRV maps alpha to zero. FeMe matched the
incorrect zero oracle. The authorized WARP decoder also supplies absent alpha
as one for these formats. Windows now opts compressed SRVs into the existing
OOB-default flag, and the shared float OOB helper respects the retained original
compressed component mask instead of deriving channels only from the decoded
format. This is essential for BC6's wider RGBA16 decode target. OOB defaults
bypass SRV swizzling; null and masked results remain zero. Existing typed-UAV
behavior and Vulkan's unopted zero OOB semantics remain unchanged.

One focused runtime test additionally checks original channel masks on narrow
and widened decode targets, null/masked loads, negative/upper x, y, layer and
mip bounds and unchanged Vulkan defaults. Borrowed BC OOB oracles now also
expect the original missing-alpha default. No bridge/artifact/KMD ABI or
Vulkan advertisement change is introduced.

Validation: focused runtime **2/2**, compiler/DDI/original-DXIL **5/5**,
native BC loads **224/224**, callbacks **65/65**. Profile **v75** verifies
**3845** unique registered OS gates / **21** native fixtures, including
**896** BC sampler gates. Full FeMe **4443** passed / **15** skipped /
**10** unsupported in 394.03 seconds with confirmed FeMe ICD identity.
Complete native/coexistence **3881/3881** passes in 466.93 seconds, including
all **1120** BC load/sampler controls. Both broad shells verify FeMe ICD
identity. Bridge **10** / artifact **15**, unmodified WARP KMD and complete
product FL null remain unchanged. The prescribed CTS checkout remains absent;
the CTS report and both Vulkan inventories retain actual local scope and
unchanged advertisements, not a CTS claim. Broader W2 acceptance remains open.

#### Native BC1-BC7 compressed cube and cube-array views

Native compressed SRVs now admit cubes in addition to 2D views. Existing
square geometry, selected mip/physical-face validation and shared BC
materialization already implement the required layout; no decoder or ABI
change is needed. All fourteen formats on typed/matching typeless storage
add 448 dynamic/static owned/reference normal/held controls. Existing encoded
blocks and independent first-row RGB565/normalized16/half-bit/UNORM oracles
cover all six face orientations at point/linear texel centers on selected
square 4x4 mips. Logical cube dimensions, two four-lane waves, live view/sampler
copies, nulls and replay remain checked. Complete source blocks and physical
footprint/readback/upload/output guards remain exact. Normal cube/cube-array
controls execute 100/292 copies; held controls execute 50/146.

DDI fixtures admit null cube/cube-array descriptions for every BC format and
reject zero/oversized cube counts, unaligned/out-of-range first faces, invalid
mip ranges and unsupported resource LOD clamps without modifying output
storage. Compressed buffers/UAVs/1D/3D remain rejected. The compiler bridge,
artifact ABI, unmodified WARP KMD and Vulkan behavior remain unchanged.

Validation: compiler/DDI **4/4**, all BC sampling **896/896**, callbacks
**65/65**, full FeMe **4442** passed / **15** skipped / **10** unsupported.
Profile **v74** verifies **3621** unique registered OS gates / **21** native
fixtures. Complete native/coexistence **3657/3657** passes with confirmed FeMe
ICD identity; full FeMe took 188.74 seconds and native 409.09 seconds. Bridge
**10** / artifact **15** and product FL null remain unchanged. The prescribed
CTS checkout remains absent; these are local regressions, not CTS evidence.
Cube seams/edges, broader sampling/planes/MSAA, general roots/volatility
and full state/query/residency/resource acceptance keep W2 open.

#### Native BC6/BC7 HDR and alpha sampled views

Native BC6 unsigned/signed HDR and BC7 UNORM/sRGB typed/matching typeless
scalar/array2D SRVs now execute another 128 dynamic/static owned/reference
normal/held controls. Independent encoded-block and half-bit/UNORM first-row
oracles cover unsigned BC6 modes2/10/12, signed modes9/11/13 and BC7
modes0/1/4/6: subsets, delta/reversed fields, P-bits, rotation/index selection,
alpha and subnormals. Existing shared decoders/materialization suffice.
Original sRGB-before-filtering, linear alpha, FP32 borders, default channels,
dimensions, nulls, live copies, replay and held recording teardown remain
covered, with every source block and physical/readback/upload/output guard exact.

HDR values require an arithmetic tolerance measured in FP32 ULPs rather than
one fixed small absolute error over the entire range. Only BC6 permits two
ULPs above the existing 1e-6 floor; other float tolerances and byte guards are
unchanged. Shared sampling-oracle sRGB conversion is reused across BC7 and
existing compressed/uncompressed controls. DDI fixtures admit null BC6/BC7
views while retaining untouched rejected compressed dimensions/UAVs. No vendor
code, decoder duplication, Vulkan semantic change or ABI change is introduced.

Validation: compiler/DDI **4/4**, all fourteen-format native BC1-BC7 matrix
**448/448**, callbacks **65/65**, full FeMe **4442** passed / **15** skipped /
**10** unsupported, complete native/coexistence **3209/3209**. Broad shells
verified FeMe Vulkan identity. Profile **v73** verifies **3173** unique
registered OS gates / **21** native fixtures. Bridge **10** / artifact **15**,
existing WARP KMD and null complete product FL remain unchanged. The prescribed
CTS checkout is still absent; both Vulkan inventories and the CTS report
record actual local regressions, unchanged advertisements and no CTS claim.
Compressed cubes and broader decode-mode/sampling/plane/MSAA, root/volatility
and complete state/query/residency/resource contracts remain open.

#### Native BC4/BC5 normalized16 sampled views

Native BC4/BC5 UNORM/SNORM typed and matching typeless scalar/array2D SRVs
now reuse the guarded compressed sampler workload. One hundred twenty-eight
additional dynamic/static owned/reference normal/held controls confirm
normalized16 precision against stock WARP, including independent seven-step/
six-value interpolation, signed positive/negative values, extrema, original
negative128 mode comparison and missing-channel defaults. Logical tail mips,
live copied views/samplers, point/linear and FP32 custom/opaque-black borders,
dimensions, nulls, replay and held recording teardown retain strict tolerances.
Every source subresource and physical footprint/readback/upload/output guard
remains exact. Shared materialization already supplies the needed precision;
no decoder or bridge/artifact/KMD ABI change is required.

BC4 uses eight-byte blocks, BC5 sixteen. Existing alpha-index packing is shared
with BC3 fixture construction rather than duplicated. DDI fixtures admit null
views for the four formats while preserving untouched rejected compressed
cube/1D/3D and UAV descriptors; compressed buffers remain rejected. Initial
MSVC /WX failures in the probe caught shadowed local names and implicit byte
narrowing. Explicit channel names/casts fix those warnings before any stale
binary execution.

Validation: compiler/DDI **4/4**, complete native BC1-BC5 matrix **320/320**,
callbacks **65/65**, full FeMe **4442** passed / **15** skipped /
**10** unsupported, complete native/coexistence **3081/3081**. Broad shells
verified FeMe Vulkan identity. Profile **v72** verifies **3045** unique
registered OS gates / **21** native fixtures. Bridge **10** / artifact **15**,
existing WARP KMD and null complete product FL remain unchanged. The prescribed
CTS checkout remains absent; the CTS report and both Vulkan inventories retain
unchanged advertisements and no CTS claim. Native BC6/BC7, compressed cubes,
broader sampling/planes/MSAA, general roots/volatility and complete
state/query/residency/resource contracts still keep W2 open.

#### Shared BC4/BC5 normalized16 sampling precision

The authorized WARP reference retains normalized16 BC4/BC5 channels rather
than quantizing interpolated values to eight bits. Shared `BC45Precision`
selects `Normalized16` explicitly for Windows materialization and its matching
R16/RG16 UNORM/SNORM targets. Existing Vulkan callers retain `Packed8`.
The common interpolation table now accepts scaled endpoint numerators and a
divisor: unsigned endpoints scale by 257, signed by 32767/127, with one
truncating rational division after interpolation. Signed mode selection uses
original endpoint bytes before clamping -128 for Normalized16; Packed8 preserves
its existing clamped comparison. No decoder duplication or ABI change is added.

Existing shared tests retain packed8 results and additionally check all eight
normalized16 selectors, signed positive/negative interpolation, extrema,
negative128 mode selection, dual-channel packing and unaligned output guards.
Borrowed original-DXIL BC4/BC5 controls now exercise independent seven-step/
six-value interpolated and extreme values, not only endpoints, while retaining
source/span/output/border/default-channel guards.

Validation: shared BC **23/23**, compiler/DDI **4/4**, native BC1-BC3 **192/192**,
full FeMe **4442** passed / **15** skipped / **10** unsupported, complete
native/coexistence **2953/2953**. An earlier concurrent native matrix reported
110 failures without command diagnostics; an exact isolated control, unchanged
192-case selection and full native rerun passed. No cause is inferred.
`.instructions.md` now requires verbose native failure diagnostics and clean
full reruns. Broad shells verified FeMe Vulkan identity. The prescribed
`C:\dev\VK-GL-CTS` checkout is absent; no CTS run is claimed, and both Vulkan
inventories record unchanged advertisements and the actual regression scope.
Profile **v71** verifies **2917** unique registered OS gates / **21** native
fixtures. Bridge **10** / artifact **15**, existing WARP KMD and null complete
product FL remain unchanged. Native BC4/BC5 admission and stock controls are
next; native BC6/BC7, cubes and the remaining W2 contracts stay open.

#### Native BC1-BC3 palette and transparency parity

All four color selectors now run through the existing 192 typed/typeless,
dynamic/static, owned/reference normal/held native sampler controls. BC1
additionally covers three-color transparency and equal endpoints, including
transparent linear-filter contributions. Complete source blocks, padded
footprints and readback/upload/output guards remain exact.

Stock BC2/BC3 controls exposed a genuine exact-third interpolation mismatch:
WARP floors the signed endpoint difference scaled by 85/256. The authorized
reference implementation confirms this mathematical behavior and BC1's strict
`color0 > color1` four-color comparison. The shared `BCColorInterpolation`
policy selects `Fixed8` explicitly for Windows; Vulkan retains its existing
`Exact` default and equality convention. The implementation uses portable
integer arithmetic for negative deltas. Independent native FP64/floor oracles,
borrowed Windows expectations and existing shared tests cover both delta signs,
all palette selectors and equality/transparency without weakening tolerances.
No vendor code, duplicate decoder or bridge/artifact/KMD ABI change is added.

Validation: shared BC **23/23**, compiler sampler fixture **1/1**, native BC1-BC3
**192/192**, full FeMe **4442** passed / **15** skipped / **10** unsupported,
complete native/coexistence **2953/2953**. Callback implementation is unchanged
from the preceding **65/65** run. Broad shells verified FeMe Vulkan identity.
Profile **v70** verifies **2917** unique registered OS gates / **21** native
fixtures. Bridge **10** / artifact **15**, existing WARP KMD and null complete
product FL remain unchanged. Native BC4-BC7, compressed cubes, broader sampling,
planes/MSAA, general roots/volatility and complete state/query/residency/resource
contracts remain open; this is not W2 closure.

#### Native BC2/BC3 alpha sampling and WARP rounding

Native BC2/BC3 UNORM/sRGB 2D scalar/array SRVs now admit typed and matching
typeless storage. One hundred twenty-eight additional dynamic/static owned/
reference normal/held controls reuse the BC1 live-descriptor and complete
source-block/footprint/readback/upload/output guard workload. Independent
explicit BC2 alpha and seven-step/six-value BC3 alpha oracles preserve strict
point/linear, sRGB, FP32 custom/opaque-black border, null, dimension, replay and
held-lifetime expectations. Other compressed native formats and cube views,
buffers and UAVs remain rejected.

The initial stock BC3 control exposed a real rounding difference: code 6 on a
255-to-0 alpha ramp produces 73 in WARP, not the shared Vulkan decoder's
truncated 72. The shared decoder and sampling bridge now expose
`BC3AlphaRounding`; Windows selects `Nearest`, while existing Vulkan callers
retain the `Truncate` default. Native and borrowed Windows oracles use the
measured result without weakening tolerances. Shared tests cover all eight
selectors, preserved truncating results and nearest seven-step/six-value modes.
No decoder duplication or bridge/artifact/KMD ABI change is introduced.

Validation: shared BC **23/23**, compiler/DDI fixtures **4/4**, complete native
BC1-BC3 matrix **192/192**, callbacks **65/65**, full FeMe **4442** passed /
**15** skipped / **10** unsupported, complete native/coexistence **2953/2953**.
Broad shells verified FeMe Vulkan identity. Profile **v69** verifies **2917**
unique registered OS gates / **21** native fixtures. Bridge **10** / artifact
**15**, existing WARP KMD and null complete product FL are unchanged. Native
BC4-BC7, compressed palette/edge/transparency/cube coverage and broader W2
contracts remain open.

#### Native BC1 typed/typeless sampled views

Native BC1 UNORM/sRGB 2D scalar/array SRVs now admit typed and matching typeless
storage. Typeless shader formats, typed-resource reinterpretation, other BC
shader formats, compressed cube/1D/3D views, buffers and UAVs remain rejected.
Existing shared dispatch materialization handles the live compressed descriptors
without new decoders or ABI fields.

Sixty-four owned/reference dynamic/static normal/held controls reuse the
original-DXIL sampler workload. Independently encoded RGB565 endpoints and block
bytes cover selected logical 4x2 tail mips, point/linear filtering, sRGB transfer
before filtering, linear alpha and original FP32 custom/opaque-black borders.
Every source subresource is copied back after sampling, preserving exact blocks
and all physical footprint/readback/upload/output guards. Live post-record
descriptor copies, dimensions, null replacement, replay and held recording/
CPU-heap teardown pass. DDI fixtures check null BC1 views and untouched rejected
compressed dimension/UAV descriptors. An initial independent seed encoded the
wrong green endpoint; correcting its RGB565 bytes, not relaxing the expected
numeric values, made stock and owned controls agree.

Validation: focused native BC1 **64/64**, callbacks **65/65**, complete native/
coexistence **2825/2825**, clean full FeMe **4442** passed / **15** skipped /
**10** unsupported. The first full FeMe run terminated with an abruptly
terminated worker pool and no identified failing test; the complete unchanged
rerun passed. The interruption is not counted as a completed regression and is
recorded in `.instructions.md`. Broad shells verified FeMe Vulkan identity.
Profile **v68** verifies **2789** unique registered OS gates / **21** native
fixtures. Bridge **10** / artifact **15**, existing WARP KMD and null complete
product FL are unchanged. Native BC2-BC7, cube views, transparency sampling and
remaining W2 contracts stay open.

#### Shared BC sampled-image materialization

The private compiler admits all fourteen DXGI BC1-BC7 sampled formats through
an API-neutral `FeMeImage` bridge. Vulkan's existing sampling-target and block
dispatch table now forwards to the shared implementation. An initial direct
compressed descriptor experiment returned zeros because CPU runtime texel
fetches require uncompressed formats; dispatch now decodes validated sources
into owned temporary uncompressed mip/array storage retained through execution.
Block pitches and spans validate first, logical tail texels clip correctly, and
allocation failures report out-of-memory. Decoder implementations and ABI are
unchanged; compressed buffers, UAVs and 1D/3D images remain rejected.

Independent borrowed original-DXIL controls cover all fourteen formats with
point/linear sampling, loads, clamp/wrap/custom borders, sRGB-before-filtering,
linear alpha, BC1 transparency, BC2/BC3 alpha, BC4/BC5 signed/default channels,
BC6 signed/unsigned finite HDR and BC7 palettes. Original compressed border
precision/default channels survive materialization without inheriting temporary
RGBA8 UNORM border quantization. Null replacement, source/output guards, six
malformed span/dimension cases per format and concurrent retained pipelines
are checked. Shared image coverage independently tags blocks across padded
mips/array layers and logical 7x5, 3x2 and 1x1 tails.

Validation: shared BC tests **23/23**, compiler fixtures **4/4**, final
border-focused sampler fixture **1/1**, callbacks **65/65**, complete native/
coexistence **2761/2761**, final full FeMe **4442** passed / **15** skipped /
**10** unsupported. Broad shells verified FeMe Vulkan identity. Profile **v67**
verifies **2725** unique registered OS gates / **21** native fixtures; bridge
**10** / artifact **15**, existing WARP KMD and null complete product FL are
unchanged. Native compressed shader-view/reference sampling and remaining W2
contracts remain open; borrowed compiler execution is not native BC closure.

#### BC typed/typeless allocation and copying

BC1-BC7 allocation and pitched copies now share 4x4 block geometry with
eight/sixteen-byte units. Shared subresource layouts and copy walks count block
rows/slices, not pixels. Selected physical tail mips round to whole blocks;
logical dimensions are unchanged. Region offsets and partial-block edge
conditions, block pitches and complete source/destination spans are checked.
Compressed 1D/3D, UAV and multisample resources remain rejected.

One hundred twelve owned/reference normal/held controls cover all fourteen
typed BC formats on typed and typeless 2D-array storage. Public copyable-footprint
queries, five selected mips down to logical 1x1, exact independent block bytes,
aligned subregions and all readback/upload guards pass. DDI fixtures cover all
twenty-one typed/typeless allocation formats, meaningful large mip/array sizes,
short block pitches and misaligned offsets/extents. No compressed shader views,
typed buffers or decoder admission follows from this storage-first slice.

Validation: BC **112/112**, DDI/compiler **2/2**, retained copy matrix
**124/124**, callbacks **65/65**, complete native/coexistence **2761/2761**,
clean full FeMe **4441** passed / **15** skipped / **10** unsupported.
The first full FeMe run failed before test execution in a Windows LIT `rm`
cleanup access violation; the unchanged CTS-runner fixture passed in isolation
and the full suite passed on rerun. This handling is recorded in `.instructions.md`;
the failed run is not counted as passing. Broad shells verified FeMe Vulkan
identity. Profile **v66** verifies **2725** unique registered OS gates / **21**
native fixtures. Bridge **10** / artifact **15**, existing WARP KMD and null
complete product FL are unchanged. Compressed sampling and remaining W2
contracts stay open.

#### Mapped typeless sampler dimensional execution

Three hundred eighty-four additional owned/reference dynamic/static normal/held
controls sample seven mapped filterable formats and sRGB on typeless 1D,
1D-array, 2D-array, 3D, cube and cube-array storage. Together with the retained
scalar2D controls, all admitted image dimensions have mapped typeless sampling
proof. The explicit narrow 2D-array selector carries the typeless storage flag
without changing array semantics.

Existing original-DXIL shaders, physical depth/face and numeric/transfer-function
oracles, selected views, typed family copies, live descriptors, nulls, dimensions,
fresh replay, held ownership and complete guards are reused. No runtime decoder
or ABI changes are needed.

Validation: new dimensional sampler **384/384**, full FeMe **4441** passed /
**15** skipped / **10** unsupported, callbacks **65/65**, complete native/
coexistence **2649/2649**, with verified FeMe Vulkan identity. Profile **v65**
verifies **2613** unique registered required OS gates; bridge **10** / artifact
**15**, WARP KMD and null complete product FL are unchanged. Other sampler
operations/filter/address modes, optional/BC/depth/stencil/plane/MSAA formats
and general W2 contracts remain open.

#### Mapped typed/typeless UAV dimensional execution

Eight hundred additional owned/reference normal/held controls execute all
25 mapped typed UAV formats on typed and typeless 1D, 1D-array, 2D and 3D
storage. The shader chooses signed/float/UINT texel type independently of
dimension, fixing the former dimensional UINT-only declarations. Twelve
numeric/dimensional original-DXIL variants are explicit native dependencies;
compiler fixtures cover signed and floating dimensional lowering.

The volume oracle now packs extra writes at actual texel size and models
UNORM/integer saturation and FP16/FP32 conversion. It preserves missing-channel
defaults in extra reads. Floating extra reads are cast before unsigned
accumulation, avoiding loss of integer result bits. Selected W origins and
in-resource accesses beyond WSize retain exact expected physical bytes.
Live views, nulls, dimensions, replay, held ownership and every subresource/
padding/upload/output guard remain checked. No CPU decoder or ABI changes
are needed.

Validation: dimensional UAV **800/800**, original-DXIL compiler fixture
**1/1**, full FeMe **4441** passed / **15** skipped / **10** unsupported,
callbacks **65/65**, complete native/coexistence **2265/2265**, with verified
FeMe Vulkan identity. Profile **v64** verifies **2229** unique registered required
OS gates and **21** native fixtures. Bridge **10** / artifact **15**, WARP KMD
and null complete product FL are unchanged. Broader typeless sampling,
optional/BC/depth/stencil/plane/MSAA formats and general W2 contracts remain
open.

#### Native typeless typed-UAV format execution

One hundred additional owned/reference normal/held controls execute 2D-array
typed UAV loads/stores for all 25 mapped formats on typeless storage.
UAV descriptions remain typed, while upload/readback footprints exercise
same-family bit copies. The existing independent workload checks signed/
unsigned saturation, FP32/FP16/UNORM conversion, missing/OOB default channels
versus null zeros, live selected mips/layers, replay, held lifetime and every
subresource/padding/upload/output guard. No new CPU decoder, resource
representation or ABI is needed.

The first matrix run passed96 controls and rejected all four explicit
UINT32x4 selectors: that name was missing because prior coverage used the
default-format fixture. Adding the checked name mapping yields100/100;
the original default UINT32x4 gates are retained without duplicate registration.

Validation: focused native typeless UAV **100/100**, full FeMe **4441** passed /
**15** skipped / **10** unsupported, callbacks **65/65**, complete native/
coexistence **1465/1465**, with verified FeMe Vulkan identity. Profile **v63**
verifies **1429** unique registered required OS gates and **21** native fixtures.
Bridge **10** / artifact **15**, WARP KMD and null complete product FL remain
unchanged. Other-dimensional native typeless execution, BC/depth/stencil/plane/
MSAA formats and general W2 contracts remain open.

#### Mapped typeless texture families, views and copies

Native mapped uncompressed textures now share canonical typeless family
geometry for R8/RG8/R16/RG16/RGBA8/R32/RG32/RGBA16/RGBA32. Allocation and
pitched-copy walks reuse existing checked layouts and the unchanged WARP KMD
ABI. Typed views may reinterpret only a matching typeless resource family;
typeless shader views and reinterpretation of already-typed resources remain
rejected. Copies preserve bits within a mapped family, not merely between
equal byte sizes. Typed-buffer admission and sRGB UAV rejection are unchanged.

Sixty-four dynamic/static owned/reference normal/held scalar2D sampler controls
execute seven mapped filterable formats and sRGB from typeless storage.
Typed upload footprints exercise typed-to-typeless copies. Independent
conversion/filtering oracles, selected mips, live copied views, nulls,
dimensions, replay, held ownership and every source/output guard remain checked.
DDI fixtures cover all nine typeless allocation families and the compatibility
rules, including equal-size incompatible families. No shared CPU decoder or
bridge/artifact ABI change is needed.

Validation: native typeless gates **64/64**, compiler/image/sampler **8/8**,
full FeMe **4441** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, complete native/coexistence **1365/1365**, with verified FeMe Vulkan
identity. Profile **v62** verifies **1329** unique registered required OS gates
and **21** native fixtures, bridge **10** / artifact **15**. WARP KMD and null
complete product FL are unchanged. Native typeless UAV/other-dimensional
execution, BC/depth/stencil/plane/MSAA formats and general W2 contracts remain
open.

#### Native mapped cube sampler formats

One hundred twenty-eight additional dynamic/static owned/reference normal/held
controls sample seven mapped FP32/FP16/UNORM formats and sRGB through cube/
cube-array views. The existing six-face texel-center coordinates, selected
logical cubes and non-uniform sampler choice execute across two four-lane
waves. Float outputs preserve missing-channel defaults and sRGB linear alpha.
Independent FP16 decoding derives physical face and within-face X separately,
so the opposite face is not incorrectly treated as an X offset. Live copied
views, nulls, dimensions, replay, held ownership and every guard reuse the
existing workload; four original-DXIL variants are native dependencies and
compiler fixtures. No runtime helper or ABI changes are needed.

Validation: mapped cube gates **128/128**, compiler/image/sampler **8/8**,
full FeMe **4441** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, complete native/coexistence **1301/1301**, with verified FeMe Vulkan
identity. Profile **v61** verifies **1265** unique registered required OS gates
and **21** native fixtures, bridge **10** / artifact **15**. WARP KMD and null
complete product FL are unchanged. Cube seam/edge filtering, other sampler
operations/formats and the general W2 contract remain open.

#### Native filterable sampler dimensions

The existing dynamic/static sampler fixture now selects scalar/array 1D,
scalar 2D and 3D shader resources, coordinates and dimension queries.
Two hundred fifty-six additional original-DXIL owned/reference normal/held
controls execute seven mapped FP32/FP16/UNORM formats and sRGB through
selected native mip/layer/depth views. Volume FP16 upload seeds include
physical Z, preventing identical slices from masking depth-selection errors.
Independent format/filtering/transfer-function oracles, live descriptor copies,
null replacement, replay and exact source/output guards reuse the existing
workload. Invalid dimensional selectors report an explicit exit2 diagnostic.
Generated shader variants are native target dependencies and compiler fixtures.
No runtime helper, resource representation, bridge or artifact ABI changes
are needed.

Validation: dimensional gates **256/256**, compiler/image/sampler **8/8**,
full FeMe **4441** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, complete native/coexistence **1173/1173**, with verified FeMe
Vulkan identity. Profile **v60** verifies **1137** unique registered required
OS gates and **21** native fixtures, bridge **10** / artifact **15**. WARP KMD
and null complete product FL are unchanged. Cube-format, remaining sampler
operation/filter/address-mode and general W2 contracts remain open.

#### Native mapped filterable sampler formats and border conversion

Fifty-six additional original-DXIL owned/reference normal/held controls sample
R32/RG32/RGBA32 FLOAT, R16/RGBA16 FLOAT and R8/RGBA8 UNORM through
dynamic/static 2D-array views. Uploads now use physical format sizes instead of
the default sixteen-byte FP32 path. Independent conversion/filtering oracles
check selected mips/layers, default channels, custom/opaque-black borders,
live descriptor copies, nulls, replay and every source/output guard.

Reference controls exposed two distinct expectations: missing border channels
use format defaults, and RGBA8 UNORM quantizes border colors. Scalar R8 UNORM,
FP16 and sRGB instead preserve FP32 borders, including nonrepresentable half
colors. `FEME_IMAGE_D3D_BORDER_CONVERSION` opts SRVs into RGBA8-only shared
conversion after default-channel expansion; Vulkan leaves it clear. Artifact
ABI 15 invalidates older helpers; bridge 10 and the WARP KMD ABI are unchanged.
One CPU regression checks both opt-in states and all five relevant formats.
The existing artifact-version assertion was updated after the first full run
identified its stale version14 expectation.

Validation: CPU border **8/8**, compiler/image/sampler **8/8**, mapped-format
and sRGB native gates **64/64**, full FeMe **4441** passed / **15** skipped /
**10** unsupported, callbacks **65/65**, complete native/coexistence **917/917**.
Broad Vulkan/coexistence shells verified FeMe CPU Vulkan Device/vendor0x10000.
Profile **v59** verifies **881** unique registered required OS gates and **21**
native fixtures. Integer and unknown sampler formats reject with exit2 and
explicit diagnostics. Other dimensions/formats/operations and W2 remain open;
the complete product feature level stays null.

#### Native static sRGB sampler parity

Four additional owned/reference normal/held controls execute the existing
sRGB 2D-array shader with copied scalar static samplers. The independent
floating oracle distinguishes static opaque-black alpha from dynamic custom
border colors while preserving RGB-before-filter conversion, linear alpha,
selected mip/layers, null replacement, dimensions, exact output/upload guards
and replay. The compiler fixture also lowers this original-DXIL static sRGB
variant; generated dynamic/static shaders are explicit native target dependencies.
No new runtime decoder or ABI field is needed.

Validation: compiler sampler fixtures **2/2**, dynamic/static sRGB gates **8/8**,
full FeMe **4440** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, complete native/coexistence **861/861**, with verified FeMe Vulkan
identity. Profile **v58** verifies **825** unique registered required OS gates
and **21** native fixtures. Bridge **10** / artifact **14**, null complete
product FL and WARP KMD are unchanged. Other sampler formats/dimensions and
the complete W2 contracts remain open.

#### Native sRGB texture storage and sampler views

Native RGBA8 sRGB texture geometry now admits read-only storage independently
of typed-buffer format admission. Allocation, selected SRV materialization and
exact-format pitched/subresource copies reuse existing shared layouts and copy
walks through the unchanged WARP allocation ABI. sRGB resource UAV flags and
UAV descriptions are explicitly rejected; typed-buffer admission stays unchanged.
DDI allocation fixtures cover both read-only success and UAV rejection.

Four original-DXIL owned/reference normal/held controls reuse the native sampler
workload with two mipmapped 2D-array textures, four-byte physical texels, selected
mips/layers and post-record CPU descriptor/sampler copies. Independent sRGB
transfer-function oracles check point/linear RGB filtering and linear alpha,
including fractional weights and linear custom-border colors, within 1e-6.
Dimensions, every output guard and unchanged upload storage remain byte-exact
through null replacement, replay and held recording lifetime.

The inherited FP32 fixture's border values2/3/5/7 produced reference-only
failures because stock WARP clamped normalized border values to1. The public
D3D12_SAMPLER_DESC contract requires border colors within [0,1]. The sRGB
fixture now uses1/4,3/8,5/8,7/8; its independent oracle still distinguishes
linear border colors from incorrectly sRGB-decoded values. Existing FP32
controls are unchanged. The generated sRGB shader is an explicit dependency
of the native fixture target.

Validation: compiler/image/sampler **8/8**, sampler controls **84/84**, full
FeMe **4440** passed / **15** skipped / **10** unsupported, callbacks **65/65**,
complete native/coexistence **857/857**, with verified FeMe Vulkan identity.
Profile **v57** verifies **821** unique registered required OS gates and
**21** native fixtures; bridge **10** / artifact **14**, null complete product
FL and the existing WARP KMD are unchanged. Static samplers, typeless
reinterpretation, remaining dimensions/formats and full W2 remain open.

#### Borrowed sRGB image compiler prerequisite

Image preparation now maps read-only RGBA8 sRGB independently of typed-buffer
admission, using the existing shared four-byte image decoder and sampler.
sRGB UAVs are explicitly rejected; typed-buffer format admission is unchanged.
The existing sampler fixture adds an original-DXIL float4 variant with two
independent concurrent retained pipelines after shader/original-pipeline
destruction. Four passes cover point/linear wrap/clamp sampling, loads on both
sides of the RGB transfer-function breakpoint, linear alpha, OOB reads, null
replacement/restoration, changed source bytes and guarded pitched storage.
An independent double-precision transfer-function oracle verifies all channels
within 1e-6; source bytes and every output guard remain exact. Extra sRGB UAV
and typed-buffer bindings fail without touching output.

Validation: compiler/image/sampler fixtures **6/6**, full FeMe **4440** passed /
**15** skipped / **10** unsupported, callbacks **65/65**, complete native/
coexistence **853/853**, with verified FeMe Vulkan identity. Bridge **10**,
artifact **14**, profile **v56**, **817** required OS gates and **21** native
fixtures remain unchanged. Native texture storage/view/copy integration and
owned/reference sRGB controls are not claimed by this compiler-only step.
W2 remains open.

#### Native occlusion and binary-occlusion intervals

OCCLUSION heaps now retain typed occlusion/binary-occlusion slots independently
of runtime private memory. Generic begin/end interval commands preserve query
type and validate heap family, direct-list capability, ranges, duplicate begins,
unmatched/mismatched ends and closing with active intervals. Execution checks
active slot type and requires every selected resolve slot to be initialized
with the requested type before writing any result bytes. Binary results
normalize the interval's sample count to zero or one. The admitted headless
stream has no raster commands; compute invocations do not create raster samples.

Sixteen owned/reference normal/held controls reuse the statistics workload's
nested intervals, predicated/direct/indirect dispatches, 30-thread groups,
zero work, partial cross-list resolves and explicit direct-queue handoffs.
All three query results are exact UINT64 zero values, while the independent
shader atomic counter remains420. Every payload/guard byte and unchanged upload
is checked on replay. Owned held execution releases query/code/list/allocator
definitions before completion. Reference query resolution retains the existing
stock WARP predication workaround and application lifetimes.

DDI fixtures check both query types, wrong type/family, ranges, duplicate begins,
missing/mismatched ends and incomplete intervals. The previous unsupported
occlusion-heap oracle now uses the still-unsupported stream-output heap instead.
Validation: compiler **4/4**, interval controls **24/24** including statistics,
full FeMe **4440** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, complete native/coexistence **853/853**, with verified FeMe Vulkan
identity. Profile **v56** verifies **817** unique registered required OS gates
and **21** native fixtures. Bridge **10** / artifact **14**, null complete product
FL, existing WARP KMD and advertisements are unchanged. Nonzero raster sample
accumulation remains W3 work; other query classes and full W2 remain open.

#### Generation-safe native root identity

Native command-list root coalescing and indirect signature identity no longer
use a borrowed driver-private address. Each successfully serialized root receives
a checked monotonic generation, captured by lists/signatures/recording snapshots.
Private storage reuse therefore refreshes root metadata instead of retaining
the previous definition's namespace, constants or table layout. Exhaustion
fails explicitly; identities never wrap or require an extra allocation.

The existing native DDI fixture now deliberately reconstructs CBV, SRV and UAV
roots in one storage block without an intervening unbind. Both DXBC and DXIL
fixtures reproduced SRV/UAV null-setter failures before the fix; the four
adjacent compiler fixtures pass afterward. Restoring the original root only
after the loop preserves later tests without hiding address reuse.
This is owned snapshot hardening, not a new public application-lifetime promise.

Validation: compiler **4/4**, full FeMe **4440** passed / **15** skipped /
**10** unsupported, callbacks **65/65**, complete native/coexistence **837/837**,
with verified FeMe Vulkan identity. Profile **v55**, **801** required OS gates,
**21** native fixtures, bridge **10** / artifact **14** and null complete
product FL are unchanged. The remaining W2 contracts stay open.

#### Retained structured-root GPUVA alignment

Shader binding capture owns structured element byte strides from the original
module's data layout. Unsized, scalable, empty and overflowing element layouts
are explicit errors. Private compiler bridge **10** adds a retained shader/
pipeline address-validation entry point without exposing LLVM types or changing
artifact ABI **14**. Direct recording and direct/indirect execution validate
every matching declaration: CBV alignment256, raw SRV/UAV alignment4, and
structured SRV/UAV alignment equal to the declared stride. Null clearing remains
valid; unsupported structured root strides fail explicitly.

Twenty-four new owned/reference original-DXIL normal/held controls execute
structured SRV/UAV roots at strides **20**, **32** and **2048**. Record addresses
are aligned absolutely, not relative to their allocation; four separated records
retain all payload padding and guard bytes. Mixed partial constants, packed
GPUVAs, optional counts, zero groups, inherited bindings and explicit direct
rebinding reuse the previous indirect controls. Fresh upload contents are written
after recording and change on replay. Held owned execution releases signature,
root, pipeline, list and allocator definitions before completion. The simple
maximum-stride root reads also pass stock WARP, independently of the previously
isolated maximum-stride append/consume JIT failure.

Shared unit coverage captures actual structured layouts. Compiler fixtures retain
pipelines after destroying their shaders and reject four-byte-but-not-stride-
aligned addresses, unaligned bytes, invalid namespaces and null objects.
Initial native provenance failures correctly identified the missing new export
in the probe's exact compiler list; the list was updated without weakening
count or non-forwarding checks.

Validation: root binding units **28/28**, compiler **4/4**, indirect controls
**40/40**, full FeMe **4440** passed / **15** skipped / **10** unsupported,
callbacks **65/65**, complete native/coexistence **837/837**, with confirmed
FeMe CPU Vulkan Device/vendor0x10000. Profile **v55** verifies **801** unique
registered required OS gates and **21** native fixtures. Bridge **10** /
artifact **14**, product FL null; no WARP KMD or advertisement changes.
General root volatility/unbounded binding, the remaining resource/sampling/
atomic/residency matrices, complete state/barrier validation, removal wakeups
and other query classes keep W2 open.

#### Native indirect root buffer arguments

Native signatures admit root CBV/SRV/UAV arguments mixed with partial constants
before DISPATCH. Compatible ALL-visible root parameters and packed field extents
validate before acquisition. Each command resolves live owned GPUVAs and UAV
permissions without retaining or mutating caller arrays/recorded bindings.
Submission-local binding preparation runs per command; modified buffer roots
reset to null while inherited roots survive. Null root setters are valid clearing
operations, including the stock runtime's automatic post-indirect resets.

The first public controls isolated two real admission issues: stock D3D12
requires increasing root slots and nonoverlapping constant offsets, confirmed
with a process-local debug-layer reproducer; and its automatic null root resets
must not be treated as invalid GPUVAs. Matching native validation/null handling
now passes. Raw root addresses additionally use the published four-byte alignment
rather than the earlier artificial 16-byte restriction; CBVs remain aligned256.

Twelve owned/reference original-DXIL normal/held controls mix a partial constant
with each root buffer type. The packed eight-byte address starts at offset four.
Raw input and rebound GPUVAs are four-byte but not 16-byte aligned. Count limits,
zero groups, multiple live addresses, inherited output/constant bindings,
post-indirect buffer rebinding, exact output and complete unchanged root-source/
upload bytes pass across fresh replay and held signature/root/pipeline/list/
allocator lifetime. Compiler fixtures compile/release all three original-DXIL
variants. DDI fixtures validate typed signatures, ordered partial constant spans,
null setters and failed creation preserving output bytes/ownership counts.

Validation: compiler **4/4**, indirect controls **16/16** including the existing
four constant controls, full FeMe **4439** passed / **15** skipped / **10**
unsupported, callbacks **65/65**, and complete native/coexistence **813/813**,
with verified FeMe CPU Vulkan Device/vendor0x10000. Profile **v54** verifies
**777** unique registered required OS gates and **21** native fixtures,
bridge **9** / artifact **14**, product FL null.
Structured-root stride/volatility validation, graphics signatures and other W2
contracts remain open.

#### Native indirect inline-constant ranges

Native signatures admit packed CONSTANT arguments followed by DISPATCH, with
up to 64 constant actions, owned/matching root identity, ALL-visible constant
parameters, checked partial spans and sufficient padded stride. Signatures
copy the action layout rather than retaining caller descriptors. Recording
captures inherited values and resets only modified DWORDs afterward. Each
submitted indirect command updates submission-local constants from live argument
storage, leaving recorded snapshots and unmodified inherited values intact.

Four original-DXIL owned/reference normal/held controls update two partial root
ranges before dispatch. Padded command strides retain tightly packed fields;
execution-time counts select three, one and zero commands, including a zero-group
entry. An independent direct dispatch proves modified ranges reset to zero while
other DWORDs survive. Descriptor/value arrays are overwritten after API calls,
source data changes only after recording and on each replay, complete output
guards and unchanged uploads are checked, and owned held execution releases
signature/root/pipeline handles before completion. Reference retains its code
objects through completion.

Compiler DDI fixtures additionally check valid partial signatures, foreign and
mismatched roots, zero counts, parameter/span/offset overflow, missing roots and
short strides. The new original-DXIL compile/release fixture uses compile-only
mode because its required resources are supplied by the native execution probes,
not by the resource-free compiler lifecycle fixture.

Validation: focused compiler fixtures **4/4**, native indirect controls **4/4**,
full FeMe **4439** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, and complete stock-runtime/coexistence **801/801**, with confirmed
FeMe CPU Vulkan Device/vendor0x10000.
Inventory **v53** verifies **765** unique registered required OS gates and **21**
native fixtures, bridge **9** / artifact **14**, product FL null.
Indirect root descriptors, graphics signatures
and the remaining W2 contracts stay open.

#### Native atomic buffer copies and dependent ranged barriers

The pinned command-list table's atomic-copy member uses
PFND3D12DDI_COPYBUFFERREGION_0003, not separate UINT/UINT64 callback signatures.
Native primary copies validate four/eight-byte size, natural source/destination
alignment, logical bounds and owned buffer identities using the shared
ordinary-copy recorder. Execution uses Windows interlocked load/exchange rather
than memmove. Ranged cache barriers now admit ordinary, aliasing and atomic-copy
qualifiers and acquire/release halves with conservative unpredicated fences.
Unknown flags and simultaneous halves remain rejected.

Twelve stock-runtime owned/reference direct/compute/copy controls execute both
UINT and UINT64 primary elements with two dependent resource ranges and zero
dependencies. Independent first-primary/payload snapshots precede repeated
replacement; exact final bytes include signed-high-bit patterns, last elements,
all guards and unchanged source storage. Caller dependency arrays are cleared
after recording, fresh source/guard seeds change each replay, direct/compute
predication suppresses both widths, and held queues preserve list/allocator
snapshots. Copy queues omit unsupported predication. Native real heap fixtures
also validate aligned last-element copies and reject non-primary sizes,
unaligned addresses, logical padding, overflowing offsets, null/foreign resources
and texture primary resources.

Validation: atomic controls **12/12**, compiler DDI **3/3**, callbacks **65/65**,
full FeMe **4438** passed / **15** skipped / **10** unsupported, and complete
stock-runtime/coexistence **797/797**, with confirmed FeMe CPU Vulkan Device/
vendor0x10000. Inventory **v52** verifies **761** unique registered required OS
gates and **20** native fixtures, bridge **9** / artifact **14**, product FL null.
No 64-bit shader atomic capability, general contention conformance or complete
W2 closure is inferred from these copy controls.

#### Finite row-major texture ranged barriers

Native 0022 ranged aliasing barriers now admit finite byte ranges for
well-specified row-major textures. Selected subresource bounds use the physical
slice pitch and selected mip depth, including default 256-byte row and
512-byte slice alignment. Array layers retain independent extents; 3D mip
depth shrinks. Whole-resource ranges exclude backing heap padding. Textures
with adapter-dependent layouts retain the published full-range requirement.

The existing real heap callback fixtures also build as a compiler DDI test
library rather than duplicating mock texture allocations. Five ordinary
1D/2D scalar/array and 3D shapes test all three mips, selected last bytes,
adjacent-subresource rejection, whole-resource bounds, malformed intervals,
invalid indices, foreign owners and stale resources. Real command pool,
recorder and list DDIs independently exercise finite aliasing admission and
rejection. Standalone heap scenarios remain intact and all allocations balance.

Validation: compiler DDI fixtures **3/3**, callbacks **65/65**, full FeMe
**4438** passed / **15** skipped / **10** unsupported, stock-runtime/coexistence
**785/785**, with confirmed FeMe CPU Vulkan Device/vendor0x10000.
Inventory **v51** retains **749** required OS gates, **20** native fixtures,
bridge **9** / artifact **14** and a null complete product FL. Finite byte-range
evidence is at the native DDI, not a new public API or full W2 closure.
Atomic-copy dependencies and complete state/barrier validation remain open.

#### Checked finite ranged aliasing barriers

Native 0022 aliasing barriers now admit checked finite buffer byte ranges,
including placed resources and overlapping aliases with different logical
extents. The end byte is exclusive; empty, reversed, out-of-bounds/padding,
foreign/stale resource and invalid buffer-subresource inputs are rejected.
The existing full-range marker is preserved, and full texture ranges reuse
native subresource validation. Finite texture ranges remain unsupported.

Null resource handles denote a global cache operation and ignore nonempty
range/subresource hints. All admitted ranges reuse the existing conservative
unpredicated full CPU fence, not a layout conversion or asynchronous cache
operation. Atomic-copy flags and full transition/state/split validation remain
open. Semantics follow the published
[0022 ranged-barrier](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/ns-d3d12umddi-d3d12ddi_resource_ranged_barrier_0022)
and [byte-range](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d12umddi/ns-d3d12umddi-d3d12ddi_range)
definitions, not copied vendor implementation.

Validation: real placed/alias resource bounds through existing callback tests
**65/65**, native compiler DDI fixtures **3/3**, full FeMe **4438** passed /
**15** skipped / **10** unsupported and stock-runtime/coexistence **785/785**,
with confirmed FeMe CPU Vulkan Device/vendor0x10000. Inventory **v50** verifies
the unchanged **749** unique required OS gates and **20** native fixtures,
bridge **9** / artifact **14**, product FL null. The OS matrix preserves
existing public whole-resource aliasing behavior; finite byte-range evidence
is the native callback/DDI boundary, not a new public range API.

#### Native comparison sampler execution

Original-DXIL R32_FLOAT 2D-array SampleCmpLevelZero now has **72**
owned/reference controls: all eight comparison functions with point and linear
filtering, table and copied static samplers, normal and held execution, plus
mixed less-equal/greater samplers. Equality and unequal references and exact
quarter-weight results independently verify comparison-before-filtering.
The scalar FP32 fixture uses packed texel bytes rather than converting packed
float bits through the ordinary four-component sampler seed path.

Live view/sampler copies after recording select mip/layers and border/clamp.
Null images return zero even for ALWAYS; every output/upload byte and fresh
replay seed is checked, and gated controls release recording/CPU heaps before
completion. Existing shared comparison helpers, root compatibility and private
ABI are reused without changing driver capability advertisements.

Validation: compiler sampler fixture **1/1** with six original-DXIL variants,
comparison controls **72/72**, full FeMe **4438** passed / **15** skipped /
**10** unsupported and stock-runtime/coexistence **785/785**, after confirming
FeMe CPU Vulkan Device/vendor0x10000. Inventory **v49** verifies **749** unique
registered required OS gates and **20** native fixtures, bridge **9** /
artifact **14**, product FL null. Other sampling operations/dimensions/formats,
anisotropy/reduction and remaining W2 contracts stay open.

#### Complete finite shader SRV arrays
Prepared native binding capacity and borrowed compiler buffer/image/sampler
capacity now share a 256-element private-ABI limit instead of borrowing the
64 root-parameter budget. Root parameter/DWORD limits remain unchanged, as do
bridge/artifact POD layouts and versions. Oversized input counts still fail
before reading caller storage.

Four owned/reference controls execute a complete 128-element original-DXIL
SRV declaration, selecting divergent live indices126/127. Every descriptor is
initialized and copied; selected mip/layer metadata, null replacement, all
guards, replay and held recording lifetime reuse existing independent oracles.
The compiler fixture verifies the retained 128-element requirement after shader
destruction. Repeated identical requirements from helper uses are expected and
native preparation deduplicates them rather than shortening the declaration.

Validation: compiler **11/11**, full-array controls **4/4**, full FeMe **4438**
passed / **15** skipped / **10** unsupported, and stock-runtime/coexistence
**713/713** with confirmed FeMe CPU Vulkan Device/vendor0x10000.
Inventory **v48** has **677** required OS gates and **20** native fixtures,
bridge **9** / artifact **14**, product FL null. Advertised binding tier1 is
unchanged; unbounded shader arrays, higher-tier binding and the remaining W2
contracts stay open. No KMD, system-driver, Vulkan advertisement or CTS changes.

#### Conservative split texture transitions

Native transition barriers now accept individual BEGIN_ONLY/END_ONLY flags
without bypassing resource/subresource validation. The stable CPU resource
layout and serial executor conservatively use a full memory fence for each
half; simultaneous begin/end flags are rejected. Other unsupported barrier
flags/types remain explicitly rejected.

Four owned/reference original-DXIL texture-view controls issue split upload
transitions around independent resource copies. Exact selected-view metadata,
all data/guard bytes, null replacement, replay and held recording lifetime
reuse the existing harness. Native DDI fixtures reject missing split resources
and simultaneous flags.

Validation: native DDI **3/3**, split controls **4/4**, full FeMe **4438**
passed / **15** skipped / **10** unsupported and stock-runtime/coexistence
**709/709**, with confirmed FeMe CPU Vulkan Device/vendor0x10000. Inventory
**v47** adds four required gates, retaining bridge **9** / artifact **14**,
**20** native fixtures and a null complete product FL. Complete state,
promotion/decay, split validation and the remaining barrier/W2 matrix stay
open; no KMD, system-driver, Vulkan advertisement or CTS changes.

#### Dimensional scalar texture atomics

The scalar R32_UINT/R32_SINT atomic path now additionally admits 1D/array,
2D-array and 3D coordinates and selects the matching existing shared image
helpers. Checked coordinate widths reject unsupported shapes without changing
buffer handling. CPU lowering cases exercise add and compare-exchange for all
five admitted dimensions; the rejected CAS success-flag case remains.

Thirty-two additional owned/reference original-DXIL controls extend the native
atomic chain to all four new dimensions. Selected mip/layer/W origins, divergent
images, OOB coordinate/layer/depth zeros, live null replacement, independently
checked previous values and final texels, fresh replay, held recording lifetime
and every subresource/footprint/output/upload guard reuse the same harness.

Validation: lowering **16/16**, all native atomic controls **40/40**, full FeMe
**4438** passed / **15** skipped / **10** unsupported, and stock-runtime/
coexistence **705/705** with confirmed FeMe CPU Vulkan Device/vendor0x10000.
Inventory **v46** contains **669** required OS gates and **20** native fixtures,
bridge **9** / artifact **14**, complete product FL null. ROV, 64-bit atomics
and the remaining W2 matrices are still open. No KMD, system-driver, Vulkan
advertisement or CTS changes.

#### Scalar 2D texture atomics

DXIL raising reconstructs writable non-ROV scalar-i32 plain-2D texture
pointers; checked atomicrmw/cmpxchg users reuse existing shared masked image
helpers. Compare-exchange preserves the original value without exposing its
LLVM success flag. Atomic-only legacy texture width inference is scalar;
historical typed-buffer inference remains unchanged.

Borrowed-image signed/unsigned original-DXIL controls verify add, bitwise,
signed/unsigned min/max, exchange, successful/failed compare-exchange/store,
final texels, null/OOB zeros, complete guards and fresh retained replay.
Eight additional owned/reference stock-D3D12 controls reuse the native
texture-view harness with live copied selected mip descriptors and independent
previous-value/final-storage oracles. Recorded image/output reseeding prevents
stale atomic results across three replays; separate x/y OOB and live null
replacement remain zero. Full subresources, physical padding, unchanged
uploads and held list/allocator/CPU-heap release are checked. Resources,
GPU heaps, roots and PSOs remain alive through completion.

Validation: compiler/typed-buffer fixtures **12/12**, native atomic controls
**8/8**, full FeMe **4438** passed / **15** skipped / **10** unsupported, and
stock-runtime/coexistence **673/673** with confirmed FeMe ICD identity.
Inventory **v45** verifies **637** unique registered required OS gates and
**20** native fixtures, bridge **9** / artifact **14**, complete product FL
null. Other dimensions, ROV, 64-bit atomics and the full atomic/resource matrix
keep W2 open. No KMD, system-driver, Vulkan advertisement or CTS changes.

#### Wide root ranges and live declaration preparation

Bridge 9 exposes owned primitive compute binding requirements through a
caller-owned POD enumerator. Native preparation intersects complete finite
declarations with root ranges instead of visiting every descriptor in a range;
repeated helper uses do not duplicate prepared bindings. Root validation uses
checked register intervals, including unbounded ends and APPEND cursor rejection,
without conflating root range length with the 64 prepared-binding budget.

Four owned/reference original-DXIL controls exercise 128-descriptor SRV tables
with small live heaps, selected mip/layer metadata, nulls, exact guards, replay
and held lifetime. Native root tests cover 65/4096/unbounded ranges, retained
input snapshots, too-short replacement roots and failed-output ownership.
The stock runtime rejects large/unbounded UAV roots under advertised binding
tier 1 before native root creation; no tier advertisement was raised.
Unbounded shader arrays, higher-tier binding and the other W2 contracts remain
open. Inventory v44 verifies 629 unique registered required OS gates and19
native fixtures, bridge9/artifact14 and a null complete product FL. Validation:
compiler10/10, wide controls4/4, full FeMe4435 passed/15 skipped/10 unsupported,
callbacks65/65 and stock-runtime/coexistence665/665 with confirmed FeMe ICD.
No CTS, system-driver, KMD or Vulkan advertisement changes.

#### Structured record stride boundaries

Six new positive gates extend append/consume payloads to 32-byte records on
owned/reference and the maximum 2048-byte structured stride on owned.
Tagged uint4 array padding accompanies existing uint/uint2/float fields;
independent per-word and unordered-record oracles verify every byte of selected
payloads. Dynamic resource sizes retain all leading/trailing guards and separate
4096-byte-aligned counter storage. All replay iterations reseed readback.

The legacy compiler rejects dynamic aggregate-array l-values marked with loop,
so finite padding operations are explicitly unrolled. Both scalar-array and
uint4-array 2048-byte forms execute correctly on owned but crash stock ARM64
WARP with 0xc0000005 after submission. An isolated debugger run identifies
JIT code under PixelJITProcessor::ExecuteJIT: a low-address spill store follows
an add using xzr instead of sp. The manual reference CLI reproducer remains;
reference 2048-byte cases are not counted as positive parity or required gates.
No vendor/system driver was patched or replaced.

Record selectors **10/10** and stock-runtime/coexistence **661/661** pass
with confirmed FeMe ICD identity; unchanged compiler baseline is FeMe **4435**
passed / **15** skipped / **10** unsupported and callbacks **65/65**.
Inventory **v43** verifies **625** unique registered required OS gates and
**19** native fixtures, bridge **8**, artifact **14**, complete product FL null.
Other payload/atomic combinations and the reference maximum-stride limitation
remain open. No CTS or KMD/Vulkan advertisement changes.

#### Same-type cross-queue timestamp handoffs

Twelve owned/reference controls extend existing timestamp acceptance to
distinct direct/direct, compute/compute and copy/copy queues. Together with
the existing direct/compute and compute/direct controls, all five admitted
pairings use explicit producer signal/consumer wait and consumer completion,
not a CPU handoff wait. Direct/compute pairs use ordinary timestamp heaps;
copy/copy uses COPY_QUEUE_TIMESTAMP and omits unsupported copy predication.

Both clock domains/calibrations, fresh CPU execution bounds, selected partial
results, all output guards, unchanged uploads, three-submit replay and gated
retained query ownership reuse the existing oracles. The consumer's wait is
queued before producer execution; holding the producer prevents initial copies
and resolved results. Owned definitions for both lists/allocators and query heap
can be released after submission; reference heaps remain alive.

All query selectors **48/48** and stock-runtime/coexistence **655/655** pass
with confirmed FeMe ICD identity. Unchanged compiler baseline remains full
FeMe **4435** passed / **15** skipped / **10** unsupported and callbacks
**65/65**. Inventory **v42** verifies **619** unique registered required OS
gates and **19** native fixtures, bridge **8**, artifact **14** and a null
complete product FL. No compiler/KMD or Vulkan advertisement changes and no
CTS claim. Remaining query classes and general W2 contracts stay open.

#### Compatible cross-queue pipeline-statistics resolves

Four owned/reference controls resolve completed statistics intervals on a
second direct queue using an explicit producer signal/consumer wait, not a
CPU wait. A producer gate leaves both completion fences at zero and all
consumer output untouched; owned submissions retain query/code snapshots after
both lists/allocators and heap/root/PSO/signature definitions are released.
All resources remain alive through completion.

Every replay reseeds output bytes, preventing stale results from satisfying the
existing full-structure, partial-range, guard and independent atomic-counter
oracles. The documented reference counts690/120/390 versus owned420/0/240
remain explicit; both execute420 atomic increments. The authorized reference
runtime's compute resolving mask contains only timestamp heaps, so statistics
use direct-to-direct queues rather than an incompatible compute path.

All statistics selectors **8/8** and stock-runtime/coexistence **643/643**
pass with confirmed FeMe ICD identity; unchanged compiler baseline is full
FeMe **4435** passed / **15** skipped / **10** unsupported and callbacks
**65/65**. Inventory **v41** verifies **607** unique registered required OS
gates and **19** native fixtures, retaining bridge **8**, artifact **14** and
a null complete product FL. No compiler/KMD or Vulkan advertisement changes,
and no CTS claim. Other query classes and W2 remain open.

#### Finite compute shader/root compatibility

Bridge **8** captures owned primitive shader requirements before resource
normalization. The shared RootBindingPlan function checker and retained
requirement checker use the same matching implementation; no duplicate
validation or retained LLVM context is introduced. Native Root Signature 1.1
creation owns a public-SDK serialized blob, with explicit DDI field conversions
and normalized inactive sampler fields. Compute pipeline size/creation checks
the snapshot before acquiring a pipeline, without changing the WARP KMD.

An original-DXIL fixture proves valid tables, raw UAV roots, CBVs, inline
constants and static samplers. Wrong spaces/visibility, short and fragmented
arrays, texture root UAVs and mismatched comparison samplers return
E_INVALIDARG. Malformed/truncated/null/oversized roots are rejected.
Compatibility survives original shader/pipeline destruction; native caller
root mutations do not affect the snapshot. Invalid native pipeline size queries
report errors, creation preserves every byte of private output storage, and
ownership counts return to zero.

Native compiler fixtures **10/10**, full FeMe **4435** passed / **15** skipped /
**10** unsupported, callbacks **65/65** and stock-runtime/coexistence **639/639**
pass with confirmed FeMe CPU Vulkan Device/vendor0x10000. The compiler-backed
shim builds with /W4 /WX. Inventory **v40** verifies **603** unique registered
required OS gates and **19** native fixtures, bridge **8**, artifact **14** and
a null complete product FL. No CTS, driver installation, vendor copying or
Vulkan advertisement changes. General/unbounded roots, full volatility and
the remaining validation matrix keep W2 open.

#### Mixed-record append/consume payloads

Four owned/reference controls append and consume mixed 16-byte records with
uint/uint2/float fields using the existing generic compiler and native structured
counter preparation. Separate pipelines share a selected view that starts after
two guard records and a separate 4096-byte-aligned counter. Explicit buffer
transitions and UAV ordering separate append and consume work.

Independent unordered-record oracles verify all sixteen records exactly once
in append storage and raw consumed output, including unsigned high-bit fields
and exact FP32 weight bits. Every byte outside the selected payload ranges,
all counter padding, final zero count and unchanged source upload are checked.
Three-submit replay resets guarded resources and counters before each execution.
Gated controls prove no early writes; owned root/PSO/list/allocator release
stresses retained code while descriptor heaps and resources remain alive.
Reference controls retain all definitions through completion.

The initial MSVC build caught WRL's overloaded address-of operator in the
resource-holder loop. It now uses std::addressof, with the distinction recorded
in `.instructions.md`; no casts or disabled checks were added. Four focused
controls, full FeMe **4434** passed / **15** skipped / **10** unsupported and all
**639/639** stock-runtime/coexistence gates pass, along with callbacks **65/65**
and confirmed FeMe ICD identity. Inventory **v39** verifies **603** unique
registered required OS gates and **18** native fixtures, retaining bridge **7**,
artifact **14** and a null complete product FL. Other payload
sizes/types, the complete atomic/counter matrix and general W2 contracts stay
open. No native compiler, KMD or Vulkan advertisement changes were needed.

#### Compatible cross-queue timestamp resolves

Eight owned/reference controls issue ordinary timestamp queries on direct or
compute queues and resolve on the other compatible queue. The consumer submits
its wait before producer execution, then the producer signals an explicit
handoff fence and the consumer resolves and signals completion. This avoids
CPU-wait substitution for the tested cross-queue dependency.

Both queue frequency/calibration domains agree with QPC. Each replay requires
newly sampled results within CPU execution bounds, monotonic values, exact
partial-range locations, unchanged uploads and complete output guards. Holding
the producer behind a separate gate leaves every output byte untouched and
consumer completion unsignaled. Owned held controls release query/list/allocator
definitions for both queues before gate release; retained snapshots continue.
Reference controls retain the query heap and omit predicated resolves to avoid
the documented stock discrepancy.

The controls reuse the existing timestamp harness and native retained query
storage, without changing KMD or inventing direct/compute resolution of copy-only
heaps. Issuing and resolving lists use compatible public heap masks.
Validation: all query selectors **32/32**, full FeMe **4434** passed / **15**
skipped / **10** unsupported, callbacks **65/65**,
stock-runtime/coexistence **635/635**, with confirmed FeMe ICD identity.
Inventory **v38** verifies **599** unique registered required OS gates and
**18** native fixtures; bridge **7**, artifact **14**, Vulkan advertisements
and null complete product FL are unchanged. Other query classes and the remaining W2 contracts stay
open; no CTS or W2 closeout claim.

#### Native compute pipeline statistics

Direct-list PIPELINE_STATISTICS heaps now own retained typed slot storage.
Recording rejects mismatched heaps/list types, duplicate begins, unmatched
ends, invalid ranges/alignment and closing with open intervals. Begin/end
pairs stay in one list, matching the inspected runtime's open-query contract.
Completed results may resolve in a later compatible list. Resolve validates
all selected initialized slots before writing any full 88-byte structure.

Successful direct and count-buffer indirect dispatches increment a serial
queue's logical invocation counter using the retained PSO's authoritative
group size. Recorded dispatches snapshot that size; zero and suppressed work
contribute no invocations. Non-compute counters remain zero for this path.
Begin/end/resolve commands bypass predication. Overlapping intervals report
420/0/240 for 30-thread groups, including partial SIMD waves, while a separate
shader atomic counter independently verifies exactly 420 executed threads.

Stock WARP instead reports 690/120/390, counting suppressed dispatches despite
the same 420 scalar increments. Reference expectations capture this measured
discrepancy explicitly rather than claiming predicated statistics parity.
Reference resolves also avoid the previously recorded predication deviation.
Owned/reference controls check every result/guard byte, unchanged arguments,
later-list resolves and predicate reset, three-submit replay and gated work.
Owned held controls release heap/list/allocator/signature/root/PSO definitions
before execution; reference controls retain them through completion. This is
owned lifetime hardening, not a public application-lifetime guarantee.

Initial controls reproduced shared-allocator concurrent-recording rejection
and Close rejection for cross-list begin/end intervals in both implementations.
The controls now use sequential recording and same-list intervals; the native
DDI tests use a distinct recorder for simultaneously open lists. These
constraints and the statistics discrepancy are recorded in `.instructions.md`.

Validation: native DDI **3/3**, adjacent statistics/timestamp/immediate selectors
**40/40**, full FeMe **4434** passed / **15** skipped / **10** unsupported,
callbacks **65/65**, stock-runtime/coexistence **627/627**, with confirmed FeMe
ICD identity. Inventory **v37** verifies **591** unique registered required
OS gates and **18** native fixtures. Bridge **7**, artifact **14**, WARP KMD,
Vulkan advertisements and null complete product FL are unchanged. No CTS run.
Graphics statistics, other query classes, compatible cross-queue timestamp
evidence and the remaining W2 contracts stay open.

#### Authoritative compute threadgroup metadata

Private compiler bridge **7** extends shader-info PODs with logical XYZ group
dimensions obtained from CompiledStage. Compute metadata is not rounded to
the four-lane wave size; non-compute stages report zero dimensions. Strict
size/version validation rejects older bridges and truncated shader-info
structures before compilation acquires an object. Dispatch compatibility
tests also reject bridge 5/6 descriptors.

Existing DXBC/DXIL grouped controls now verify 5x3x2 metadata, exercising
30-thread groups with partial four-lane waves and retained/concurrent pipelines.
Singleton DXIL compute and DXBC vertex controls check 1x1x1 and zero metadata,
respectively. Historical CRLF test spans were preserved while changed checks
use LF. This is an authoritative prerequisite for compute pipeline statistics;
statistics query execution was still open at this step and is implemented above.

Validation: compiler selectors **9/9**, full FeMe **4434** passed / **15**
skipped / **10** unsupported, callbacks **65/65**, stock-runtime/coexistence
**623/623**, with confirmed FeMe ICD identity. Inventory **v36** verifies
**587** unique registered required OS gates and **18** existing native fixtures.
Artifact ABI **14**, WARP KMD, Vulkan advertisements and null complete product
FL are unchanged. The application-local shim was rebuilt against bridge 7 and
its freshly packaged compiler.

#### Null predication validation

Native SetPredication now rejects a null resource unless offset is zero and
operation is EQUAL_ZERO, matching the inspected stock runtime validation.
The check precedes command allocation/appending; valid disable retains its
recorded execution-time behavior. Added native invalid NOT_EQUAL_ZERO, aligned
nonzero offset and maximum offset cases alongside a valid disable.

The new cases reproduced failures in both DXBC and DXIL DDI fixtures before
the fix, then all focused DDI **3/3** passed. Full FeMe **4434** passed /
**15** skipped / **10** unsupported, callbacks **65/65** and stock-runtime/
coexistence **623/623** pass with confirmed FeMe ICD identity. Inventory v35,
bridge **6**/artifact **14**, KMD and advertisements are unchanged. W2 remains
open.

#### Native copy-queue timestamp admission

The compiler-backed shim now reports CopyQueueTimestampQueriesSupported in
eligible options structures. Existing checked COPY_QUEUE_TIMESTAMP heaps and
QPC execution reuse the same typed CPU-metadata residency and retained slot
storage as direct/compute timestamp heaps. Native DDI controls reject ordinary
timestamp heaps on copy issuing lists and copy heaps on compute issuing lists.

Four owned/reference copy controls validate public feature support, queue
frequency/calibration, execution-time clock bounds, partial ranges, guards,
three-submit replay, unchanged uploads and queue-held teardown. Copy lists omit
all public predication, which this runtime/DDI path rejects; the second copy
has its own expected bytes and command audit. Initial controls accidentally
left the second predication-disable call in the copy path; both owned and
reference Close failed. Removed it without relaxing native validation.
Reference heaps remain alive through completion; early heap release remains
owned hardening only.

Validation: all timestamp/snapshot selectors **20/20**, full FeMe **4434**
passed / **15** skipped / **10** unsupported, callbacks **65/65** and
stock-runtime/coexistence **623/623**, with confirmed FeMe ICD identity.
Inventory **v35** verifies **587** unique registered required OS gates and
**18** existing native fixtures. WARP KMD, bridge **6**/artifact **14**, Vulkan
advertisements and null complete product FL are unchanged. Other query classes,
cross-queue resolves and complete synchronization remain open; no CTS/W2
closeout is claimed.

#### Native direct/bundle immediate buffer writes

Immediate-write support now covers direct and bundle command lists as well as
compute/copy. Bundles use the runtime's separate list type/table and the same
three queue flags as direct lists. ExecuteBundle checks live handle/owner/type,
closed recording and current pool epoch, and snapshots supported commands into
the parent without borrowing bundle private memory or resetting predication.
Top-level submission rejects bundles and uses the same retained-command copier.
Other stateful bundle commands stay explicitly unsupported; this is not a
general graphics bundle implementation.

The pinned runtime also initializes bundle graphics PSOs and zero descriptor
heaps. These callbacks accept the existing initialization PSO/neutral heap state;
compute bundle PSOs and nonempty heaps remain unsupported. Initial tests caught
the omitted callbacks, then a patch anchored in the wrong table block; corrected
the actual bundle table and added focused native rejection/initialization cases.

Eight new owned/reference direct/bundle controls join the eight compute/copy
controls. They cover copied arrays, all modes, last-word/untouched guards,
three-submit replay and held work. Bundles preserve exact first-execution bytes,
suppress a second execution against changed target values, preserve parent
suppression afterwards and execute parent writes after predication is disabled. Owned
held controls release bundle/allocator storage before submission as recording
snapshot hardening; reference controls retain it through completion.

Validation: DDI **3/3**, immediate writes **16/16**, full FeMe **4434** passed /
**15** skipped / **10** unsupported, callbacks **65/65**, stock-runtime/
coexistence **619/619**, with confirmed FeMe ICD identity. Inventory **v34**
verifies **583** unique registered required OS gates and **18** existing native
fixtures. Direct/bundle/compute/copy immediate support is advertised; KMD,
bridge **6**/artifact **14**, Vulkan advertisements and null complete product
FL remain unchanged. No CTS or W2 closeout is claimed.

#### Native compute/copy immediate buffer writes

WriteBufferImmediate validates every argument's mode, four-byte alignment and
live logical GPUVA extent before appending any command in the batch. Recordings
copy each address/value/mode; execution resolves the live destination again and
checks its exact four-byte extent. Default and marker-in/out writes obey the
captured predicate; the serial CPU worker provides legal stronger ordering for
both markers. Zero count and null mode arrays preserve their API semantics.

Eight owned/reference compute/copy controls cover mixed modes, repeated marker
destinations, caller-array clobbering, the last valid DWORD, untouched bytes,
three-submit replay, held list/allocator release and unchanged upload bytes.
Compute controls also modify predicate storage after capturing zero and verify
that writes retain the decision, then suppress all three modes. Copy controls
omit predication: this runtime/DDI path rejects it, and copy lists cannot
transition the default buffer into PREDICATION state.

The first oracle seeded only the low DWORD of its 64-bit predicate with zero;
zeroed both DWORDs. A signed/unsigned support-flag warning was corrected by
using the SDK flag type. Copy controls were fixed to stay within the runtime's
supported command/state contract rather than relaxing production validation.

Only compute/copy write-support bits are advertised. The DDI 3D bit maps to
both direct and bundle support; it stays clear until both execution paths have
implementation and evidence. This is not full WriteBufferImmediate closeout.

Validation: focused DDI **3/3**, immediate writes **8/8**, full FeMe **4434**
passed / **15** skipped / **10** unsupported, callbacks **65/65**,
stock-runtime/coexistence **611/611**, with confirmed FeMe ICD identity.
Inventory **v33** has **575** unique existing required OS gates and **18**
native fixtures. Bridge **6**/artifact **14**, unchanged KMD and null complete
product FL are preserved; no shared-runtime, Vulkan advertisement or CTS
changes. Direct/bundle writes, other queries and the rest of W2 remain open.

#### Execution-time predicate value snapshots

SetPredication now records a command which captures the live aligned 64-bit
value when it executes. Later buffer writes cannot change that decision;
another SetPredication or a command-list boundary resets it. Submission copies
mark each list's first command, preserving independent initial state when
multiple lists are submitted together. Queries and barriers remain unpredicated.
Copy-list disable recording is validated with a separate command recorder.

Eight owned direct/compute equal/not-equal-zero controls resolve a timestamp
into predicate storage after capturing zero. Copies must still obey the
original decision. A followup list must execute its initially unpredicated
copy despite the first list ending with suppression enabled. Exact bytes,
gaps/guards, three-submit replay and held heap/list/allocator release pass.
Both equal and not-equal mutation oracles were reproduced failing against an
isolated copy of the preceding owned shim, then pass with the fix. Temporary
baseline binaries are removed after validation.

These mutation controls are not reference parity evidence: stock WARP's
query-resolve predication deviation precludes the same sequence. Existing
owned/reference direct/indirect predication and timestamp controls still pass.
An initial copy-list DDI fixture reused an in-use recorder; it was corrected
to use its own recorder rather than relaxing production recording ownership.

Validation: focused DDI **3/3**, predicate/timestamp selectors **24/24**,
full FeMe **4434** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, stock-runtime/coexistence **603/603**, with confirmed FeMe ICD
identity. Inventory **v32** has **567** unique existing required OS gates and
**18** native fixtures; bridge **6**/artifact **14**, unchanged KMD and null
complete product FL are preserved. No shared-runtime, Vulkan advertisement
or CTS changes. Other query classes, copy-queue advertisement, broader
predication operations and remaining W2 contracts stay open.

#### Native direct/compute timestamp queries

Timestamp heap definitions participate in the live, type-checked CPU-pageable
registry; they create no KMD allocation. Separately reference-counted slot
storage survives recording snapshots, submission copies and owned early heap
release, without retaining a device pointer. EndQuery captures QPC on execution.
Resolve checks bounds/alignment/live destination storage and validates the
entire initialized source range before writing any results. Invalid ownership,
heap types, ranges, timestamp BeginQuery and stale handles fail explicitly.

Eight normal/held owned/reference controls cover direct and compute queues,
frequency/calibration, execution-time clock bounds, selected query ranges,
three-submit replay, untouched gaps/guards and unchanged upload storage.
Owned held controls release heap/list/allocator storage while the queue is
blocked; reference controls retain the query heap through completion.
The unchanged WARP KMD already exposes the required QPC frequency/calibration
domain, so no downlevel table or driver modification is needed.

The [public predication contract](https://learn.microsoft.com/en-us/windows/win32/direct3d12/predication)
excludes BeginQuery, EndQuery and ResolveQueryData. Owned queries honor it.
Stock WARP suppresses resolves under false predication; reference controls
therefore disable predication before resolve, while still executing EndQuery
under false predication. They are not evidence of reference resolve parity
under predication. Early query-heap destruction is additional owned hardening,
not a supported application-lifetime promise or a reference control.

Validation: focused DDI **3/3**, timestamp controls **8/8**, full FeMe **4434**
passed / **15** skipped / **10** unsupported, callbacks **65/65**, and
stock-runtime/coexistence **595/595**, with confirmed FeMe ICD identity.
Inventory **v31** has **559** unique existing required OS gates and **18**
native fixtures; bridge **6**/artifact **14** and complete product FL null
remain unchanged. Copy-queue advertisement, other query classes, predicate
value snapshots and general barriers/removal/indirect/root/resource contracts
remain open. W2 is not complete.

#### Complete currently mapped texture-UAV format execution

The remaining twelve mapped formats now have original-DXIL owned/reference
normal and held controls: seven FP32/FP16/UNORM formats and five 32-bit integer
scalar/vector formats. Together with the preceding integer controls, every
currently mapped typed format (25 total) executes 2D-array UAV loads/stores.

Independent byte oracles encode exact FP32 and representable FP16 payloads,
UNORM clamping/nearest-even midpoint conversion, and preserved 32-bit integers.
Separate numeric readback oracles check decoded loads, signed results,
missing/OOB defaults and null zeros. Selected mip/layers, post-record descriptor
copies, replay, held lifetime, every subresource/footprint guard and unchanged
uploads reuse the existing harness. The signed oracle avoids a 32-bit
left-shift overflow when calculating the destination range.

Validation: new format selectors **48/48**, original-DXIL/AOT fixture **1/1**,
full FeMe **4434** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, stock-runtime/coexistence **587/587**, with confirmed FeMe ICD
identity and refreshed application-local compiler. Inventory **v30** verifies
**551** unique existing required OS gates and **18** native fixtures. Bridge
**6**/artifact **14** and null complete product FL remain unchanged. No shared
runtime, Vulkan advertisement or CTS changes. Other optional formats, the
full cross-dimensional/sampling/plane/MSAA matrix and general W2 contracts
remain open.

#### Native cube and cube-array sampler execution

Eight owned/reference normal and held controls execute original FP32
`SampleLevel` DXIL on cube/cube-array views. Eight-thread workgroups use two
four-lane waves and check all six face orientations through both point and
linear samplers at exact texel centers. Two selected cube-array elements
distinguish physical face ranges from logical cube dimensions.

The existing normalizer and cube runtime are reused. The harness now allocates
actual cube face/mip footprints and independently encodes expected face texels,
dimensions, shader guards and copy provenance. Post-record image/sampler copies,
null images, replay, held recording teardown and unchanged uploads are checked.
The first replay correctly exposed an outdated rectangular-height oracle;
square selected-mip dimensions are now checked for both paths.

Validation: cube selectors **8/8**, original-DXIL/AOT fixture **1/1**, full
FeMe **4434** passed / **15** skipped / **10** unsupported, callbacks **65/65**,
stock-runtime/coexistence **539/539**, with confirmed FeMe ICD identity and
refreshed application-local compiler. Inventory **v29** verifies **503** unique
existing required OS gates and **18** native fixtures. Bridge **6**/artifact
**14** and null complete product FL are unchanged. No shared runtime, Vulkan
advertisement or CTS changes. Seam/edge/filter/format coverage and the full
sampling matrix remain open, as do the other W2 acceptance contracts.

#### Native scalar/array image-dimension execution

Forty new owned/reference normal and held gates execute original DXIL through
1D/2D scalar and array SRVs/UAVs, singleton 1D/2D array UAVs and selected 3D
SRVs. Scalar resources use two actual subresources; arrays retain six, and
singleton array shaders still guard out-of-range layers. Selected 3D SRVs
retain full mip depth and zero storage origin, unlike the UAV's FirstW view.

The existing texture normalizer, image bridge and runtime required no new
implementation. The harness now selects the correct resource/view dimensions
and independently derives expected copy counts from the number of subresources.
Live copied views, mappings, nulls, dimensions, replay and held recording
teardown remain checked. UAV readback checks every subresource, untouched
texels, placed-footprint padding and upload guards. DXIL/AOT fixture runs
include the new scalar, 1D-array and volume SRV variants.

The initial scalar controls passed shader/readback checks but exposed obsolete
array-only provenance copy counts. A later 3D SRV extension accidentally
selected a UAV root range; an isolated stock-runtime PSO and per-process debug
messages identified the harness mismatch. Both errors were corrected, all
temporary diagnostics removed, and the complete suite rerun.

Validation: dimensional selectors **40/40**, original-DXIL/AOT fixtures **2/2**,
full FeMe **4434** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, stock-runtime/coexistence **531/531**, with confirmed FeMe ICD
identity. Inventory **v28** verifies **495** unique existing required OS gates,
**18** native fixtures, bridge **6**/artifact **14** and null complete product
FL. No shared runtime, Vulkan advertisement or CTS changes. Cube and remaining
format/sampling/plane/MSAA coverage and general W2 acceptance remain open.

#### Optional RG integer buffer and image views

RG8/RG16 UINT/SINT now use their exact two/four-byte geometry in shared native
format admission and compiler mapping. Because these helpers serve both buffers
and images, the new formats are validated in both paths rather than silently
expanding buffer capability claims. The native DDI format/view constructor
matrix includes all four additions.

Forty-eight new original-DXIL/generated-source buffer controls cover typed SRV
decoding, component mappings, live dimensions, UAV loads/stores, replay and held
execution against independent WARP. Sixteen new texture-UAV controls use signed/
unsigned saturation inputs, selected views, OOB/default/null channels, live
descriptor copies and complete subresource/upload guards. Two-channel missing
alpha retains the reference-proven format defaults.

Validation: new format selectors **64/64**, updated native DDI fixtures **3/3**,
full FeMe **4434** passed / **15** skipped / **10** unsupported, callbacks
**65/65**, stock-runtime/coexistence **491/491**, with confirmed FeMe ICD identity
and refreshed application-local compiler. Inventory **v27** has **455** unique
existing required OS gates and **18** native fixtures; bridge **6**/artifact
**14** and null complete product FL remain unchanged. No shared runtime, Vulkan
advertisement or CTS result changes. Other optional formats, the remaining
image-dimension/sampling matrix and complete W2 contracts remain open.

#### Native narrow integer texture UAVs and OOB format defaults

Eight currently admitted narrow formats (R8/R16/RGBA8/RGBA16 UINT/SINT) now
have original-DXIL owned/reference normal and held controls. Signed and unsigned
overflow inputs exercise native store saturation, selected mip/array views,
post-record descriptor copies, null replacement and replay. Exact packed
readback checks every subresource, padding, untouched texel and upload byte,
while shader readback checks stored and missing channels.

The reference exposed a coupled load difference: an active OOB R8/R16 UAV
read keeps the format's missing alpha one, but a null UAV returns all-zero.
Shared FP32/i32 addressed loads now opt into format-default OOB channels through
`FEME_IMAGE_OOB_FORMAT_DEFAULTS`, reusing border-format expansion. Masked/null
loads still return zero. Native UAV preparation sets this flag; Vulkan and SRV
descriptors retain their existing all-zero OOB behavior. Artifact ABI 14 rejects
cached helpers that would ignore the opt-in; bridge 6 remains unchanged.

This proves the admitted narrow integer image set, not optional RG formats,
the full image operation/format/dimension matrix or W2 acceptance.

Validation: all texture-UAV OS controls **40/40**, full FeMe **4434** passed /
**15** skipped / **10** unsupported, callbacks **65/65**, stock-runtime/
coexistence **427/427**, with confirmed FeMe ICD identity and refreshed
application-local compiler. Inventory **v26** has **391** unique existing
required OS gates, **18** native fixtures, bridge **6**/artifact **14** and null
complete product FL. No Vulkan advertisement or CTS result changes.

#### Owned volume UAV views and checked W-slice origins

Owned 3D UAV descriptions now admit a selected mip and validate FirstW/WSize
against its depth, including checked all-remaining sentinel normalization.
The independent reference reports depth 4 for mip 1 of an 8-deep texture,
despite FirstW=1/WSize=2. A logical Z=2 write/read lands in physical slice 3;
the earlier proposed WSize compute clamp was therefore disproven.

Bridge 6 and artifact ABI 13 carry `FirstDepthSlice` separately from reported
depth and unshifted mip layouts. Shared FP32/i32 loads/stores and 3D atomics
translate the coordinate with subtraction-based physical-depth bounds.
Queries retain full mip depth, while accesses beyond the physical mip return
zero/do nothing, even when the backing allocation has padding. Existing zero
origins retain Vulkan and SRV behavior; nonzero origins require single-mip
3D UAV bindings. Older bridge callers/artifacts are rejected.

Four original-DXIL owned/reference volume controls check every subresource and
padding, selected writes including the in-resource WSize-boundary probe, live
descriptor updates, dimensions, null replacement, replay, upload preservation
and held recording teardown. Runtime regression coverage checks FP32/i32 and
atomic origin translation, invalid origins/coordinates, masks, full dimensions
and physical guards. Native constructor negatives preserve existing descriptors.
This is finite volume evidence, not complete image-format/operation or W2
acceptance. Out-of-physical-mip reference behavior is deliberately not inferred.

Validation: focused compiler/owned/reference controls **11/11**, full FeMe
**4433** passed / **15** skipped / **10** unsupported, callbacks **65/65**,
stock-runtime/coexistence **395/395**, with confirmed FeMe ICD identity.
Generated inventory **v25** has **359** unique existing required OS gates,
**18** native fixtures, bridge **6**/artifact **13**, and null complete product FL.

#### Shared Direct3D integer image-store conversion

`FEME_IMAGE_SATURATE_INTEGER_STORES` opts storage-image stores into the same
8-/16-bit UINT/SINT saturation used by Direct3D typed buffers. All dimensions
reuse one typed-texel packer; Vulkan descriptors retain their existing
truncation. Focused runtime coverage exercises all twelve narrow integer
formats with the bit clear/set, signed/unsigned overflow, inactive and OOB
stores, and neighboring physical guards. Owned native texture UAV admission,
view preparation and stock-runtime evidence remain subsequent work.

Validation: full `check-feme` **4430** passed / **15** skipped /
**10** unsupported, with confirmed FeMe ICD identity. Bridge 5, artifact 12
and the v23 native subset inventory are unchanged.

#### Owned sampler heaps and copied scalar static sampler state

Sampler heaps now support CPU/shader-visible ownership, the 2048-entry visible
limit, heap-type-checked construction/copies and independent resource/sampler
table resolution. Binding the same two heaps in reversed order preserves table
state; changing a heap invalidates tables. Shared canonical sampler validation
is reused rather than duplicated. Native inactive anisotropy/comparison fields
normalize first, including the zero anisotropy passed by stock D3D12 for a valid
point/linear descriptor.

Scalar static sampler state copies native register/space/visibility and sampler
fields into roots, then ALL-visible state into recordings/submissions. Static
samplers consume no root DWORDs and share the finite 64-binding preparation
limit. Static/table and same-stage collisions, mixed sampler/resource tables,
invalid sampler flags/state and newer integer-border roots are checked.
Native constructor negatives preserve descriptors after failure. The installed
runtime rejected the exploratory static sampler-array PSO before native shader
callbacks; static fixtures now use scalar declarations with divergent control
flow, while dynamic fixtures retain indexed arrays.

Eight new original-DXIL owned/reference controls execute live point/linear
samplers, clamp/custom-border and opaque-black static addressing, selected
mip/array textures, null images, guards, unchanged upload storage, replay and
held recording/CPU-source-heap teardown. Dynamic and scalar-static JIT/AOT
fixtures pass alongside that execution matrix (**9/9** focused). Final full
FeMe passes **4429** / **15** skipped / **10** unsupported, callbacks **65/65**,
stock-runtime/coexistence **387/387**, with confirmed FeMe ICD identity and OS
launches after shared DLL relinking. Native ownership/root negatives are included
in full FeMe.
Inventory **v23**, bridge5/artifact12, contains **351** unique required OS gates
and **15** native fixtures. W2 remains open for texture UAVs, remaining
dimensional/sampling/format/resource coverage, general heaps/roots and ordering.
No Vulkan advertisement or CTS claim changes.

#### Owned finite texture SRVs and submission-local image preparation

Texture SRV creation copies native DDI view metadata rather than borrowed
creation pointers. Preparation resolves live owned resource identity, matching
format/type, selected mip/layer bounds, cube face geometry and locked storage
into bridge5 image/mip PODs. Nonzero plane slices and minimum-LOD clamps are
explicitly unsupported. Buffers and images use separate submission-local arrays
and mip-layout banks; recording stores no prepared descriptors or execution
pointers. Textures remain excluded from shader buffer/GPUVA lookup.

Six native descriptor negatives preserve the prior slot after invalid mip/layer
geometry or unsupported plane/clamp state. Eight original-DXIL owned/reference
gates exercise divergent 2D-array and singleton-array SRVs, selected base mips
and layers, mappings/constant channels, OOB/null zero loads, live-view dimensions,
CPU-source descriptor copies after recording, replay, guarded readback and
unchanged upload storage. Ordered controls hold the kernel queue, verify untouched
output, and release list/allocator/CPU-source heap before completion. Resources,
shader-visible heaps, root signatures and PSOs remain alive through completion.
An exploratory reference-only null dimension query faulted in the installed WARP
JIT; the committed oracle queries dimensions from the live descriptor instead.
Releasing the application's PSO/root while pending was also removed from the
reference test; retained private compiler pipeline coverage remains separate.

Focused native/image and eight OS selectors pass **10/10**, full FeMe **4428**
/ **15** skipped / **10** unsupported, callbacks **65/65**, stock-runtime/
coexistence **379/379**, with confirmed FeMe ICD identity and OS execution after
shared DLL relinking. Full FeMe includes the native DDI constructor regression.
Inventory **v22**, bridge5/artifact12, has **343** unique required OS gates and
**14** existing native fixtures; no feature-level or CTS claim changes.
Other dimensional/format execution coverage, sampler heaps/static samplers,
texture UAVs, resource classes, root contracts and ordering remain W2 work.

#### Immutable recorded binding identities before owned image preparation

Recorded commands now store register namespace/space, table address, root
address and inline constant offset/count separately from prepared descriptors.
Execution rebuilds buffer descriptors from current live owner/heap metadata;
it never repurposes recorded identities. Inline pointers are formed from each
submission's copied constant bank during resolution, replacing clone-time
pointer retargeting. Binding-count guards retain the finite 64-binding limit.

Focused native DXBC/DXIL lifecycle/dispatch controls pass **3/3**, full FeMe
**4427** / **15** skipped / **10** unsupported, callbacks **65/65** and
stock-runtime/coexistence **371/371**. FeMe ICD identity was confirmed before
full/coexistence launches and shared DLL relinking preceded OS execution.
The existing descriptor-update, inline-state, indirect, guarded buffer and held
lifetime matrix is unchanged. Inventory v21/bridge5/artifact12 and advertisements
are unchanged. This is preparation for owned image/sampler output arrays, not
their implementation or W2 completion.

#### Checked borrowed images and samplers through compiler bridge 5

Private bridge **5** admits separate finite image/sampler bindings, rejects older
callers and retains the existing buffer contract. Image PODs borrow storage and
copy mip-layout fields into CPU descriptors; checked dimension/format/namespace,
pointer/count pairs, pitches, mip extents and touched spans reject invalid input
before execution. Sampler state validates Direct3D filter/address/comparison,
LOD, border and anisotropy encodings. All three resource classes reuse one
finite-range matcher without sharing physical heap prefixes.

Original native DXIL controls execute divergent same-register SRV/UAV image
arrays, padded mip/layer layouts, null replacement, repeated dispatch and retained/
concurrent pipelines. Sampler controls distinguish point/linear/min/max filtering,
repeat/border addressing and custom border colors. Native image/sampler heap
inputs are explicitly rejected rather than silently executing an empty heap.
The controls exposed and fixed UAV loads using DXIL's unused mip operand and
SRV addressed loads ignoring mappings. UAV mips normalize to zero; a descriptor
opt-in enables SRV load mappings while preserving Vulkan storage-read behavior
and zero OOB results.

Focused native/raising tests pass **3/3**, load-mapping/storage regressions
**4/4**, full FeMe **4427** / **15** skipped / **10** unsupported, callbacks
**65/65** and stock-runtime/coexistence **371/371**. FeMe ICD identity was
confirmed before the full and coexistence launches; shared DLLs were relinked
before OS testing. Inventory **v21**, bridge5/artifact12, has **335** required
OS gates and **13** native fixtures, without a complete feature-level claim.
These borrowed-view controls do not establish owned DDI texture views/sampler
heaps or static samplers. Those, remaining formats/resources, roots and ordering
remain W2 work; W2 is not complete. No new CTS evidence or advertisement change.

#### Shared DXIL image/sampler normalization and artifact identity

The DXIL normalizer now assigns independent buffer/image/sampler heap prefixes,
preserves SRV/UAV image namespaces, and offsets each native heap only by its own
prefix. Finite ranges retain per-range OOB/overflow sentinels; register overflow,
unbounded ranges, conflicts and class-specific prefix overflow remain rejected.
Artifact ABI **12** admits qualified images while retaining rejection of CBV
image and qualified sampler namespaces. Earlier objects require recompilation;
shader argument layouts and Windows bridge 4 are unchanged.

The runner forwards optional image `register-class` qualification and prints it.
Native DXIL SIMD/scalar JIT and AOT controls distinguish divergent SRV/UAV arrays
at equal registers, unchanged image storage, exact output guards and nearest/
linear sampler arrays. Normalizer tests pass **14/14**, artifact/heap tests
**49/49**, and focused native controls **3/3**.

Full validation exposed a dependent static-sampler regression: normalizing its
handle would incorrectly turn fixed root state into a caller-provided descriptor.
Explicit root-signature mode now rejects live static-sampler consumers until
materialization exists, after preserving precise mode-mismatch diagnostics.
Default mode intentionally ignores embedded root signatures. SIMD/scalar/AOT
rejection controls pass; an unsigned visibility comparison was corrected during
the build.

Final full FeMe passes **4423** / **15** skipped / **10** unsupported, callbacks
**65/65**, stock-runtime/coexistence **371/371**, with confirmed FeMe ICD identity
and OS execution after relinking. Generated **v20**, bridge4/artifact12 has
**335** unique OS gates and **11** existing native fixtures checked relative
to the FeMe test-suite root; no complete FL claim or new CTS result.
Owned Windows image/sampler descriptors and bridge dispatch, static sampler
materialization, other resource formats/classes, roots and ordering remain open.
W2 is not complete.

#### Shared image-binding identity prerequisite

`BoundImageBinding` now carries the same explicit register namespace as buffer
bindings. Shared heap matching honors exact SRV/UAV qualification before legacy
fallback. The buffer validator is reused with a resource-class filter and
image-appropriate namespace limits; ambiguous unqualified inputs, duplicate
qualified inputs, missing declarations and invalid/CBV qualification return
errors. JIT dispatch returns image-binding errors before preparation, while
low-level materialization requires the validated contract. Unambiguous legacy
image inputs and Vulkan bindings retain their behavior.

Two focused cases distinguish same-space/register SRV/UAV image arrays,
partially bound tails, reversed binding order and invalid identities, and
verify that a buffer declaration does not make a legacy image binding
ambiguous. The combined resource-heap suite passes **12/12**; full FeMe
passes **4417** / **15** skipped / **10** unsupported, callbacks **65/65** and
stock-runtime/coexistence **371/371** after shared DLL relinking, with confirmed
FeMe ICD identity. No capability, argument-layout or artifact-version change
is claimed: inventory v19, bridge4/artifact11 remain unchanged.

This is a shared host-binding prerequisite, not owned texture shader execution.
DXIL image normalization, image namespace serialization, Windows image/sampler
descriptors and bridge dispatch remain open, as does W2.

#### Owned linear texture storage and selected-subresource copies

Compiler-backed resource DDIs now admit mapped uncompressed single-plane,
single-sample linear textures. Checked 1D/2D/3D dimensions, mip limits,
array/depth counts, optional required pitches and bounded total sizes feed
the shared aligned layout helper. Immutable per-resource geometry retains
all mip layouts, not caller creation pointers. Non-render-target texture
heaps reuse existing WARP allocations and their 96-byte metadata, with actual
dimension, format, row pitch, total bytes and mip/array counts.
Callback-only builds remain buffer-only.

D3D subresource indices select mip by remainder and array layer by quotient.
3D subresources cover the complete halved depth extent. The owned copy DDI
now handles SELECT_SUBRESOURCE, whose placement offset is an index rather
than bytes, and normalizes it to checked physical geometry/byte placement
before recording. Resource copy bounds use complete logical storage, while
shader buffer and root-GPUVA lookup continue to reject textures. Existing
allocation queries preserve normalized required pitches, and transition
indices are checked against live subresource metadata.

The native allocation-info matrix covers 1D arrays, 2D arrays and 3D mips,
required pitches, short row/slice pitches, excessive mips and unsupported
texture UAV admission. Eight stock-runtime controls cover owned/reference
and held 3D/2D-array copies. Three mips, two depth slices or array layers,
distinct source regions, full/partial overwrite, exact destination padding/
guards and unchanged source storage test physical addressing. Held controls
retain resources through completion while releasing list/allocator.

Initial owned controls exposed the runtime's SELECT_SUBRESOURCE layout,
which was missing from footprint normalization. An additional probe issue
used offsets incompatible with FeMe's reported 512-byte placement alignment;
uploads were corrected to a common aligned contract rather than relaxing
caps. A signed-literal narrowing diagnostic in the revised oracle was fixed
explicitly. Native selectors then pass **4/4**, and the combined new texture
and prior footprint controls pass **12/12**.

Full FeMe passes **4415** / **15** skipped / **10** unsupported, callbacks
**65/65**, stock-runtime/coexistence **371/371**, with confirmed FeMe ICD
identity and OS execution after shared DLL relinking. Inventory **v19**
contains **335** unique required OS gates and **11** native fixtures;
bridge4/artifact11 are unchanged, without a complete feature-level claim.
The inventory no longer incorrectly lists the completed additional typed-UAV
buffer set as unsupported. No system/KMD or Vulkan capability modification
or new CTS result is claimed. Texture shader views/samplers, remaining formats/
planes/MSAA, resource classes/residency, complete roots and ordering remain.

#### Shared aligned texture-storage geometry prerequisite

`FeMeImage` subresource layouts now accept independent nonzero power-of-two
row and slice alignments. Defaults of one preserve packed callers and Vulkan
storage. Padded slice pitches retain mip-major ordering, fixed array layers,
halved 3D depth and aligned mip/array offsets. Frontends remain responsible
for checked size limits before allocation.

Two new tests exercise non-power-of-two array geometry with 256-byte rows
and 512-byte slices, and a shrinking 3D mip chain. Exact row/slice pitches,
all mip offsets, array-layer offsets and total/depth sizes are checked.
All **17/17** shared subresource-layout tests pass. Full FeMe passes
**4415** / **15** skipped / **10** unsupported, callbacks **65/65** and
stock-runtime/coexistence **363/363**, with confirmed FeMe ICD identity and
OS testing after shared DLL relinking. Inventory remains v18/bridge4/
artifact11, buffer-only and without a complete feature-level claim.
This is a shared storage prerequisite, not texture allocation/view completion
or a new Vulkan capability/CTS result.

#### Owned pitched buffer-footprint copies

The typed `pfnCopyTextureRegion` entry now normalizes uncompressed exact-format
physical pitched layouts and virtual layouts whose physical extents match.
The shared `FeMeImage` copy walker supplies region geometry; the SDK-only shim
compiles that same shared source. Signed DDI boxes, dimensions, row/slice
pitches, full logical footprints, placement offsets and touched byte spans
are checked. Empty regions still require valid full-footprint owners.
Compressed formats, unequal formats and padded virtual layouts remain
unsupported.

Recorded commands retain scalar geometry rather than caller layout/box
pointers. Ordered execution validates live owners and independently pitched
source/destination spans, then copies rows and depth slices. Existing byte
copies retain their single-row/slice behavior; predication and unconditional
barrier behavior remain unchanged.

Four stock-runtime controls cover owned/reference and held owned/reference
execution. Different pitches and two depth slices exercise a full region
followed by a partial overwrite. Poisoned recording-time layouts/boxes,
exact full-buffer output, untouched source/padding/guards and pre-gate output
checks verify snapshots and ordering. Held controls release recording lists
and allocators while retaining resources through completion.

The initial build caught the DDI box's signed uppercase LONG fields. An
initial held probe incorrectly released its upload resource before completion;
the owned registry rejected that invalid D3D12 lifetime. Correcting the probe,
and adding a held reference control, yielded **4/4** focused passes without
weakening resource ownership. Native malformed-layout controls reset errors
before each assertion.

Validation: full FeMe **4413** passed / **15** skipped / **10** unsupported,
callbacks **65/65**, stock-runtime/coexistence **363/363**, with confirmed FeMe
ICD identity and OS execution after shared DLL relinking. Inventory **v18**
contains **327** unique required OS gates and **11** native fixtures; bridge
4/artifact 11 remain unchanged. Resource scope remains buffers, without
texture/image-view, complete feature-level, KMD or Vulkan advertisement changes
or a new CTS result. W2 remains open for texture allocation/subresources/views,
other resource classes, complete bindings and remaining synchronization.

#### Shared Direct3D narrow integer store conversion

Reference controls exposed a conversion mismatch: FeMe truncated out-of-range
8-/16-bit typed integer stores, while system WARP saturated them. The public
[D3D11.3 functional specification](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm),
section 3.2.3.13, requires destination-range clamping for SINT/UINT conversion
to fewer or equal bits. The shared runtime now gates saturation on descriptor
flag bit 4, rather than changing the existing flag-clear Vulkan path.

Artifact ABI **11** rejects old runtimes that do not implement this semantic
flag; the descriptor remains 48 bytes. Scalar/two/four-component integer
typed-buffer entry points share one gated packer. Image stores, floats,
32-bit integers, masks, bounds and UAV permissions are unchanged.
A twelve-format unit matrix tests signed/unsigned endpoints and overflow,
flag-clear truncation, exact packed bytes, guards and ignored inactive,
out-of-range and read-only stores. A separately committed test improvement
uses distinct replacement values for ignored stores, so an erroneous write
cannot preserve the expected bytes. Old artifact versions remain rejected.

Validation: focused runtime/version selectors **5/5** and full FeMe
**4413** passed / **15** skipped / **10** unsupported, with confirmed FeMe ICD
identity. Windows typed-UAV admission and its capability inventory are a
separate integration slice. No Vulkan advertisement or CTS result changes.

#### Owned complete additional typed-UAV buffer set

All 21 mapped typed buffer formats now support owned and borrowed UAV views:
the three scalar R32 formats, all fifteen mandatory additional formats, and
the three optional R32G32 formats. Compiler-backed shader caps now enable
`TypedUAVLoadAdditionalFormats`; callback-only builds remain unchanged.
Per-format support remains buffer-only, without texture/render-target or
complete feature-level claims. Windows bridge **4** materializes the shared
integer saturation flag for typed UAVs; artifact ABI is **11**.

Eighty-four controls cover every format through owned DXBC, original DXIL,
independent system WARP and held execution. Full-width scalar/vector shaders
load two aliased UAV views and an independently initialized SRV. Each invocation
owns its output texel, avoiding inter-invocation data races. Exact physical
output sizing and all-channel byte oracles verify repeated converted writes,
packed UINT/SINT/UNORM/FP16 values, untouched guards, live descriptor changes,
null SRV/UAV replacement and pending-resource/code lifetime.

The first run passed **76/84**; eight reference narrow integer controls exposed
the truncation/saturation discrepancy fixed by the shared prerequisite.
The corrected oracle and descriptor flag then pass **84/84** without
weakening conversion, channel, null or guard checks. Native compiler selectors
pass **4/4**, full FeMe **4413** passed / **15** skipped / **10** unsupported,
callbacks **65/65** and stock-runtime/coexistence **355/355**, after shared DLL
relinking. FeMe ICD identity was confirmed in the full/coexistence launch.
Inventory **v16** contains **319** unique required OS gates, **11** existing
native fixtures, bridge 4, artifact 11 and no complete feature-level claim.
No KMD or Vulkan advertisement changes and no new CTS result are claimed.

W2 remains open for other optional typed/image formats, general append/consume
payloads and dynamic counter parity, complete bindings/resources/residency,
barriers, queries, other indirect signatures and removal wakeups.

#### Owned narrow and packed typed SRVs

The subsequent v15 slice adds twelve narrow/packed typed SRV formats:
R8/RGBA8 UINT/SINT/UNORM and R16/RGBA16 UINT/SINT/FLOAT. The bridge and owned
views use exact one/two/four/eight-byte element geometry and existing shared
decoders. Buffer-only support does not imply typed UAV support: both owned
and borrowed UAV validation explicitly require scalar R32 formats, including
rejecting four-byte RGBA8 UAVs. Bridge 4 and artifact 10 remain unchanged.

Ninety-six new controls cover ordinary/mapped views through owned DXBC,
original DXIL, independent system WARP and held execution. Packed upload data
occupies a separate tail after the output seed; byte/word writes preserve
signed values, UNORM recovery and exact FP16 half-unit fractions. Copies,
post-record changes, non-uniform selection, null read/write behavior, guards
and pending ownership remain checked. Live-view `GetDimensions` contributes
the exact 180-element count independently of physical format/shader width.
The query is skipped on the final null-view replay; null loads still execute.

Initial controls passed 90/96; six legacy RGBA8_UNORM compiler crashes came
from a full macro array without its required null sentinel. A vector with an
explicit sentinel fixes that probe bug. Adding non-uniform dimension queries
then exposed the shared canonical matcher/scalarizer gap, fixed separately
in `4de6aa4c385c`. The first unrestricted query experiment also crashed the
reference process on its null-view replay; no vendor root cause or normative
null-query behavior was established. A phase check through the live CBV
keeps dimension comparisons on live views without weakening null-load tests.
An initially incorrect phase condition mixed global/index and X parity;
using the first live constant corrected the test before final validation.

Validation: new controls **96/96**, full **4412** passed / **15** skipped /
**10** unsupported, callbacks **65/65**, stock-runtime **271/271**.
FeMe ICD identity was confirmed before full/coexistence launches. Inventory
**v15** has **235** unique required OS gates and no complete feature-level
claim. No KMD, Vulkan advertisement or CTS-result change is claimed. W2
remains open for complete typed UAVs/other formats, images/resources/bindings
and synchronization.

#### Owned typed SRV component mappings

Bridge ABI **4** adds a checked D3D shader-component encoding for borrowed buffer
bindings; versions 1/2/3 are rejected at compilation and dispatch. The required
always-set bit, reserved bits and all four channel sources are validated. The
compiler explicitly converts D3D's encoding into the shared runtime swizzle.
Non-default mappings require typed SRVs; raw/structured views and borrowed UAVs
remain rejected rather than silently ignoring them.

Owned descriptors retain the mapping through copies; ordered execution refreshes
it from live heap metadata alongside resource/format/counter state. Default
mapping preserves prior behavior. Native controls check malformed encodings,
old bridges and rejection without descriptor writes. Runtime artifact ABI **10**
is unchanged from the preceding shared prerequisite.

Thirty-six controls cover all nine admitted R32 scalar/two/four-component SRV
formats through owned DXBC, original DXIL, independent system WARP and held
execution. The identical shaders are reused: post-record descriptor changes
select memory channels, missing alpha/defaults and constant zero/one. The final
null SRV selects forced one but must still contribute zero to a live output;
the other null UAV preserves prior output. Source/destination copies, replay,
non-uniform selection and pending ownership retain their existing audits.
The first harness build caught a shadowed shader-source variable; renaming the
mapping-source local resolved it before running the new controls.

Validation: native selectors **4/4**, new mapping controls **36/36**,
full **4410** passed / **15** skipped / **10** unsupported, callbacks **65/65**,
stock-runtime **175/175**. FeMe ICD identity was confirmed before full/coexistence
launches. Inventory **v14** records **139** unique required OS gates, bridge **4**
and no complete feature-level claim. The KMD, format advertisements and Vulkan
advertisements are unchanged; no new CTS run is claimed. Full W2 still remains
open for other formats, images/resources/bindings and synchronization.

#### Shared typed-buffer component-mapping prerequisite

`FemeDescriptor::Swizzle` now carries the existing image component-mapping
encoding for typed buffer loads. FP32/integer scalar, two-component and
four-component helpers apply it after decoding/default-component padding and
before narrowing. The existing swizzle helpers are reused rather than adding
another conversion implementation. Zero is identity; stores, raw/structured
accesses and counter operations are unchanged.

Artifact ABI **10** rejects older layouts; the buffer descriptor grows from
40 to 48 bytes on this 64-bit host. Two real-runtime JIT tests cover component
reordering, forced zero/one, integer signedness, absent-channel defaults and
all supported load widths. A nonzero heap index checks the actual descriptor
array stride. Masked, null, out-of-bounds element/descriptor and empty-heap
accesses return zero before mapping, even with a forced-one channel.
The existing artifact rejection test additionally rejects versions 8 and 9.

Validation: **4410** full-suite passes, **15** skipped, **10** unsupported;
**139/139** stock-runtime/coexistence passes; refreshed null/old-version
focused tests **3/3**. FeMe ICD identity was confirmed before full/coexistence
launches. The new tests passed on their first execution. A pre-existing
unhandled-format switch warning in feme-run was not changed.

No new Windows mapping admission or capability is claimed: Windows view and
bridge materialization remain open; inventory stays **v13**, bridge **3**,
with **103** required OS gates. Vulkan advertisements are unchanged; historical
Windows CTS executables remain unavailable, so this is not a new CTS result.

#### Owned bounded structured append/consume

Eight more public controls exercise AppendStructuredBuffer<uint> and
ConsumeStructuredBuffer<uint> through owned DXBC, original DXIL, independent
system WARP and held/pending teardown. This reuses the tested masked counter
helper and bridge ABI **3**, without a runtime/artifact ABI or KMD change.

Each replay appends ninety unique parity-selected invocation IDs into each
bounded output region, or consumes ninety distinct values from each separate
structured source region into non-uniform output arrays. Counter-selected data
accesses, exact final counts, all surrounding guards and unchanged consume
source data are checked. The final replay replaces the second descriptors with
nulls and compares its outputs byte-for-byte with the preceding replay.
Descriptors and seeds are updated after recording. Held submission controls
retain recorded work after list/allocator/pipeline/queue release.

Consume data lives after the two 4096-byte-aligned counters in the same real
allocation, with disjoint checked view ranges. The existing **9/9** heap,
**10** residency and **9 dispatches / 10 copies** provenance audits remain.
The first build rejected an uncaptured constexpr in the seed lambda; capturing
the thread count explicitly fixed it before the first test execution.

Validation: **8/8** new controls; full **4408** passed, **15** skipped,
**10** unsupported; callbacks **65/65**; stock-runtime **139/139**, including
all sixteen counter controls and the existing native compiler selectors.
FeMe CPU Vulkan Device identity was checked before full/coexistence execution.
Inventory **v13** records **103** unique required OS gates, bridge **3** and
no complete feature-level claim. No new CTS result or Vulkan advertisement
is claimed. General append/consume payload coverage, dynamically indexed
counter-expression parity, wider typed formats/UAVs, images and complete
bindings/resources/synchronization still prevent W2 closeout.

#### Owned structured-UAV counter views

Structured UAV descriptors now retain counter resource identity and a
4096-byte-aligned offset. Creation validates both the live data view and
exact four-byte UAV counter range; ordered execution refreshes both through
the existing live-owner resource registry. Descriptor copies preserve counter
metadata and null replacement clears it. This uses the existing WARP allocation
and monitored-fence machinery, without modifying the KMD.

Compiler bridge ABI **3** adds optional counter pointer/extent metadata.
Compilation and dispatch reject versions 1/2; counter pointer/extent pairs
must agree and represent aligned four-byte storage on a non-null structured
UAV. Native controls reject malformed kinds/extents/alignment, missing counter
resources and stale bridge versions without writes. Runtime artifact ABI **9**
and the shared descriptor layout are unchanged.

Eight controls cover increment/decrement through owned original DXBC, original
DXIL, independent system WARP and held/pending teardown. Two counters at offsets
0/4096 are seeded after recording, copied before dispatch, and read back with
all surrounding guards. Divergent fixed-counter selection and non-uniform output
array stores exercise per-active-lane masking. Each replay verifies ninety unique
returned indices per live counter, and exact final counts; the final replay nulls
the second UAV and preserves its previous outputs. Recording objects and the
queue are released while the final cross-queue submission is held.

The initial dynamically indexed counter expression passed owned output/count
checks but selected the first counter for both arrays in the system-WARP control.
No root cause is claimed. The final identical DXBC/DXIL fixture uses explicit
divergent fixed-counter branches, retaining two counters and lane-mask checks.
General dynamically indexed counter-expression parity remains unproven. Initial
owned provenance failures were the unchanged six-heap audit expectation; these
controls now require **9/9** balanced heaps, **10** residency callbacks and
**9 dispatches / 10 copies**, including warmup work.

Final validation: **4408** full-suite passes, **15** skipped, **10** unsupported;
**65/65** callback passes; **131/131** stock-runtime passes, including all eight
counter controls. FeMe ICD identity was confirmed before full/coexistence runs.
Inventory **v12** validates **95** unique OS gates, existing native fixtures,
bridge **3** and no complete feature-level claim. Wider formats, images/samplers,
general append/consume and dynamic-counter parity, complete roots/resources/
residency/barriers/queries and the rest of W2 still remain open.

#### Shared structured-UAV counter prerequisite

Opcode 70 now raises to `llvm.dx.resource.updatecounter`, with writable raw/
structured handle and constant +1/-1 admission. CPU resource lowering emits
an explicitly atomic masked counter call. The existing descriptor counter
pointer and HAS_COUNTER bit are reused without a runtime/artifact ABI change.
The helper requires a structured UAV, aligned non-null counter and zero
reserved offset; inactive or invalid accesses return zero without touching it.
Real sequentially consistent hardware atomics provide unsigned 32-bit wrapping.
Increment returns the old value and decrement the new value, matching
[the public HLSL contract](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/sm5-object-rwstructuredbuffer-decrementcounter).
Atomic classification makes even fully uniform calls execute once per active
lane rather than once per wave.

Two phase fixtures cover raising, bound normalization, lowering, rejected
delta/read-only shapes and four-lane scalarization. Runtime tests check exact
return values, wraparound, masks, missing flags, wrong kinds, null/out-of-range
descriptors, misaligned/null counters and 512 concurrent updates with unique
returned indices. A canonical-call unit checks memory effects and mask matching.
The first lowering FileCheck assumed unchanged functions followed rewritten
ones; it was corrected to match the pass's actual output ordering.

Validation: **4408** full-suite passes, **15** skipped, **10** unsupported,
and refreshed **123/123** stock-runtime passes with confirmed FeMe ICD identity.
No Windows counter-view/bridge materialization or new capability is claimed:
inventory remains **v11**, bridge **2**, and owned counter views remain open.
No CTS executable is present at either configured historical Windows location;
this is compiler/runtime/Vulkan-regression evidence, not a new CTS result.

#### Owned two/four-component R32 buffer SRVs

R32G32 and R32G32B32A32 UINT/SINT/FLOAT SRVs now retain their eight/sixteen-byte
element geometry through checked descriptor creation and the compiler bridge.
Explicit DXGI-to-FeMe mapping reuses the existing typed CPU conversion helpers;
borrowed extents must contain whole elements. Native tests independently check
SRV admission, wider UAV rejection without descriptor mutation, multiplication/
addition overflow without mutation, and rejected wider borrowed UAV bindings.
Foreign-owner tests use a supported scalar format so unsupported-format errors
cannot mask the ownership check.

Twenty-four stock-runtime controls cover six vector input formats through
owned DXBC, original DXIL, independent system WARP and held/pending teardown.
They read the second component with finite non-uniform descriptor selection,
nonzero first elements, post-record descriptor copies and null replacement;
scalar UAV outputs and guards are checked against signed/numerical-float oracles.

The initial wider-UAV attempt passed six reference controls but failed eighteen
owned controls at the public typed-UAV capability check. Microsoft's
[typed UAV load contract](https://learn.microsoft.com/en-us/windows/win32/direct3d12/typed-unordered-access-view-loads)
requires the complete fifteen-format additional set before enabling
`TypedUAVLoadAdditionalFormats`; working R32 vector helpers alone are not enough.
The corrected scope is wider SRVs only, with scalar R32 UAV output. Wider formats
advertise BUFFER only, wider UAV creation/bindings are explicitly rejected,
and the additional-format flag remains false. An illegal scalar-to-vector
constructor in the first fixture attempt was corrected before the final gates.

Final validation: **4403** full-suite passes, **15** skipped, **10** unsupported;
**65/65** callback passes; **123/123** stock-runtime passes, including all
twenty-four wider controls. FeMe ICD identity was confirmed before full/Vulkan
coexistence execution. Inventory **v11** validates **87** unique required OS
gates, bridge ABI **2**, and no complete product feature-level claim.
Wider typed UAVs/the complete additional-format set, counters, images/samplers,
complete roots/resources/barriers/queries and the rest of W2 remain open.

#### Owned execution-time buffer predication

Command lists now retain resource/offset/operation predication state, with
disabled defaults and reset. Direct/indirect dispatch and buffer copies
snapshot that state individually; submission clones preserve it independently
of subsequent setters or list teardown. Ordered execution reads the exact
eight-byte live resource range, then suppresses commands whose value matches
the selected equal/not-equal-zero operation. Barriers remain unconditional.
Offset alignment, live owner/range, operation and recording/queue eligibility
are checked; failures use the existing recording or queue/device-error path.
Predicate values are not frozen when recording.

Eight controls cover direct and dispatch-only indirect execution through owned
SM 5.0, original SM 6.0 DXIL, independent system WARP and held/pending teardown.
Predicate uploads occur after recording and are copied by preceding commands.
Values include zero and bit 40, proving a full 64-bit comparison. Each list
changes both operation and offset, disables predication for another dispatch,
and suppresses a clobbering buffer copy while its transition barriers execute.
The oracle expects cumulative **2/4/5** dispatches over the three replays and
checks every output/guard. A final enabled setter exercises disabled reset on
the next recording. Native tests reject invalid operations, misalignment and
unregistered resources, and admit disabling with either comparison operation.

Final validation: **4403** full-suite passes, **65/65** callback passes and
**99/99** stock-runtime passes. Inventory **v10** validates sixty-three unique
OS gates and the unchanged bridge ABI 2. The first native compile warned about
an omitted aggregate predicate initializer; explicit member initialization
fixed it before the warning-as-error standalone build. Queries, full
transitions/splits/ranges, indirect root changes/draws and general removal
wakeups still remain open; this is not W2 closeout.

#### Owned scalar R32 typed buffer views

R32_UINT/R32_SINT/R32_FLOAT SRV/UAV descriptors retain the DXGI format beside
their exact live resource identity, offset and extent. The existing checked
element arithmetic, copies, owner lookup, UAV-flag validation and null handling
are reused. Dispatch now materializes `ResourceKind::Typed` and explicitly maps
DXGI values to FeMe's independently numbered runtime formats. Existing typed
CPU load/store helpers execute the shader; no raw reinterpretation shortcut or
new conversion implementation was introduced.

Bridge ABI **2** deliberately adds the format field and typed kind. Both
compilation and dispatch reject version 1; raw/structured/CBV inputs must not
carry a typed format, and typed bindings reject stride, partial elements and
unsupported formats. The format callback advertises buffer and typed-UAV
reads/writes for precisely these three formats, without adding texture,
sampling or attachment capabilities.

Twelve public controls cover all three formats through owned SM 5.1, original
SM 6.0 DXIL, independent system WARP and held/pending teardown. Each uses
non-uniform two-element typed SRV/UAV arrays alongside the two CBV arrays.
Signed data starts negative; float data is initialized numerically rather
than with integer bit patterns. The scalar oracle checks every output and
guard, post-record copies, distinct element offsets/values and selective final
null reads/ignored writes. Native tests cover nullable typed creation, exact
format support, unsupported-format non-mutation and old/malformed bridge
rejection. An initial native build exposed a missing DXGI header in the test
driver; adding that explicit include resolved it.

Final validation: **4403** full-suite passes, **65/65** callback passes and
**91/91** stock-runtime passes. Inventory **v9** validates fifty-five unique
OS gates and bridge version 2, with complete feature level still null. Other
typed formats, counters/atomic breadth, image/sampler views, full root/resource
compatibility and remaining synchronization still prevent W2 closeout.

#### Owned finite and non-uniform buffer descriptor arrays

Finite CBV/SRV/UAV table ranges now expand into checked individual register
bindings. Immutable plans preserve count, append/explicit offsets and spaces;
register endpoints, table endpoints, overlaps and the total 64 prepared-buffer
limit are validated. The compiler regroups complete reflected ranges into
contiguous descriptor spans and rejects missing elements. Valid extra roots
remain ignored after input validation. This uses the existing individual
register field and shared heap materializer; bridge ABI **1** is unchanged.
Unbounded ranges and general resource/sampler heap indexing remain open.

Native root tests cover arrays of every buffer namespace, zero/65-entry
rejection, the 64-entry boundary, register overflow and root-descriptor overlap
with a non-base array element. The same register in another namespace remains
valid. Public controls use four two-element ranges: SRVs, UAVs and CBVs at the
same b-registers in distinct spaces. Every lookup carries an explicit
`NonUniformResourceIndex`, with alternating selection within each wave.

Eight stock-runtime modes exercise owned SM 5.1, original SM 6.0 DXIL,
independent system WARP and held cross-queue/pending teardown for raw and
structured arrays. SRV elements start at different allocation offsets; CBV
elements carry different values; all descriptors are copied after recording.
The last iteration nulls one SRV and CBV element while a different UAV element
becomes null. This distinguishes per-element zero reads from ignored writes
and catches selecting the wrong element. Every one of the 180 results and
sixteen guards matches the independent scalar oracle.

Final validation: **4403** full-suite passes, **65/65** callback passes and
**79/79** stock-runtime passes. Inventory **v8** validates forty-three distinct
OS gates and the unchanged headless/bridge boundaries. W2 still needs typed,
counter and image/sampler views, unbounded/general heaps and full root
compatibility, resource classes/residency and complete synchronization.
Neither the runtime nor the existing WARP KMD was replaced or modified.

#### Owned raw/structured buffer views and mixed scalar tables

The owned frontend now creates raw and structured buffer SRV/UAV descriptors
and executes mixed scalar CBV/SRV/UAV tables. Views preserve the resource
handle, first element, element count and structure stride. Creation and
execution both check the live logical resource range; UAV views require that
exact resource's unordered-access flag, even when a larger/UAV-capable alias
shares its GPUVA. Checked multiplication/addition also rejects malformed null
view extents. Null SRVs/UAVs retain their descriptor kind but materialize empty
storage. Typed/image/counter views, custom component mappings and arrays remain
unsupported rather than being approximated.

Bring-up of the original SM 6.0 structured fixture exposed an unraised
`dx.op.bufferLoad.i32`: DXC extracts only component one for `uint2.y`.
Compiler prerequisite `2a6b8cfa3375` raises sparse legacy structured accesses
at checked constant byte offsets into individually bounded scalar loads. It
does not widen to unused components, change existing packed operations or
silently accept sparse raw/dynamic-offset/status operations. Focused raising
tests cover isolated/discontiguous integer/FP32 extracts, overflow and retained
unsupported forms.

Eight public gates compare owned SM 5.1, original DXC DXIL, independent system
WARP and held cross-queue/pending teardown for both raw and structured views.
The raw SRV starts sixteen bytes into its upload allocation; structured inputs
use eight-byte elements and the second component, while output elements are
four bytes. Tables combine appended SRV/UAV offsets with explicit CBV offsets.
Descriptors are created/copied after recording; subsequent table mutations do
not change the recorded bases. The final iteration uses null SRV/CBV views.
Every scalar result and all sixteen output guards match the CPU oracle.

Final validation: **4403** full-suite passes, **65/65** callback passes and
**71/71** stock-runtime passes. Inventory **v7** records thirty-five OS gates,
seven native fixtures, a 2048-byte maximum structured stride and the existing
64 prepared-buffer limit. No WARP implementation was copied or forwarded and
the KMD remains unchanged. W2 and complete feature-level conformance remain open.

#### Owned descriptor heaps and scalar CBV tables

The frontend owns checked CPU/shader-visible CBV/SRV/UAV heap storage, live
handle registries, CBV creation and CPU-source descriptor copies. Descriptor
copies validate all source/destination ranges before changing any destination,
including optional range-size arrays, ownership, alignment and shader-visible
source rejection. Root tables currently admit scalar CBV ranges, with explicit
and append offsets, register-space separation and aggregate binding limits.
Other descriptor families, arrays and unbounded/non-uniform ranges remain open.

Commands snapshot heap identity, table bases and immutable range mappings.
The worker reads current descriptors after kernel readiness, resolves bounded
live GPUVAs and preserves each CBV's view extent. Null CBVs materialize zero
descriptors; uninitialized/mismatched entries and stale/foreign heaps are
errors. Table mutations after recording do not change the recorded bases.

Stock D3D12 submits CPU descriptor heaps as pageable objects during creation.
Initially rejecting object type 24 removed the device after a successful CPU
heap constructor, before shader-visible heap creation reached the driver.
Live per-device registrations now validate that CPU metadata; paging filters
exclude it from KMD allocation lists while retaining all real heaps in mixed
lists. No fabricated allocation, GPU-handle workaround or reference-driver
forwarding was added. The process lesson is recorded in `.instructions.md`.

Native tests cover heap/copy ownership, stale and misaligned handles, atomic
copy rejection, scalar table admission and malformed range flags. Callback
tests additionally verify descriptor-only and mixed KMD residency. Four
stock-runtime gates cover owned SM 5.1/DXIL, independent system WARP and
future kernel waits/pending teardown. They copy descriptors after recording,
use distinct table/range offsets, explicitly evict/make metadata resident,
and verify null CBVs against every scalar output and guard word.

Validation: **4403** full-suite passes, **65/65** callback passes and **63/63**
stock-runtime passes. Inventory **v6** records twenty-seven OS gates, a
million-entry heap capacity and the current 64-binding/scalar-CBV table
boundary. Complete feature level remains null; W2 is still open.

#### Owned W2 buffer and indirect progress (2026-11-27)

W2 is **not closed**. Four tested implementation steps extend the owned
stock-runtime frontend without claiming the remaining resource/binding
contract:

- `f2533541132f`: placed buffers reuse the existing implicit heap buffer via
  `ReuseBufferGPUVA`, without another KMD allocation. Creation validates live
  ownership, 64 KiB alignment, rounded allocation extent, foreign/stale handles
  and duplicate destination handles. Resource ranges/VA include the placement
  offset; destruction of a heap with live placements is rejected. Independent
  placed resources retain the backing allocation and bytes.
- `d1c6e9d32b4b`: whole-buffer alias barriers use the actual `0022` ranged
  DDI, including its alias BEGIN/END flags and all-subresource/all-byte
  sentinels. Ordinary split transitions and finite ranged/atomic-copy barriers
  remain unsupported. Public monitored-fence tests now decrease values to
  zero, including while a future queue wait is held, before releasing that
  wait and observing the correctly ordered final signal.
- `86a0a0aedf76`: submitted dispatches preserve recorded GPUVAs but refresh
  their live alias extents at execution. Creating/removing an overlapping
  resource cannot freeze an obsolete larger extent into a valid surviving
  root binding; native alias lifetime cases cover both growth and shrinkage.
- `a8f70bba88d5`: dispatch-only command signatures validate stride, node,
  argument type and live ownership. Recorded indirect work retains its
  pipeline and root snapshot, but resolves bounded argument/count buffers
  after preceding commands and kernel waits. Counts clamp to the maximum;
  zero counts do no work. Each dispatch reads its padded argument record and
  checks dimensions before invoking the shared CPU executor.

The selected 0072 command table does not carry the obsolete
`D3D12DDI_RESOURCE_ALIASING_BARRIER` union. The initial attempt to use that
public-style shape failed compilation; inspection of the SDK and authorized
runtime conversion established the versioned ranged representation. No
reference implementation or executable fixture was copied.

Root GPUVAs cannot identify a particular overlapping resource. Address lookup
therefore selects the largest matching live logical buffer extent, excluding
the implicit backing allocation; a small alias cannot shadow a larger valid
binding. Resource-handle copy/view ranges remain individually bounded.
Execution refreshes binding bounds from the current live aliases while
preserving the recorded GPUVA. This is allocation-safe GPUVA handling, not a claim
that GPUVA-only roots recover the application's original resource identity.

`os-routed-warp-compiler-owned-placed-buffers` and the independent
`os-routed-warp-compiler-reference-placed-buffers` create a three-page upload
heap, two distinct 4097-byte placements and an overlapping alias. Alias writes
must survive resource creation/destruction and appear through the original
placement; GPUVAs must include offsets. A direct list records explicit/global
alias barriers and two bounded copies into readback, followed by a real fence
completion and every-byte scalar verification. The audit requires three
application KMD heaps with balanced teardown and exactly two owned copies.

Native `warp-heap-placement` additionally checks malformed/rounded bounds,
foreign and stale handles, double creation, per-resource versus GPUVA alias
bounds, and rejected premature heap destruction. Native compiler/DDI tests
check a global ranged-alias barrier and invalid resource handles. These are
owned execution/resource tests, not portable plan-only evidence.

Four additional indirect gates cover owned DXBC, original DXC DXIL, independent
system WARP and a held cross-queue wait/pending teardown. They reuse the
original (5,3,2)-thread groupshared shader and every-word scalar/readback oracle.
An upload written after recording is copied into a default argument buffer
before indirect execution. Tests use a nonzero argument offset, a 16-byte stride,
an optional count at a distinct offset, clamping 99 to two records, a zero
count, no-count execution, a skipped invalid second record and output guards.
The first reference run correctly rejected releasing the command signature
before execution; the corrected application retains it through completion.
Native DDI cases reject duplicate creation, foreign/stale signatures, invalid
stride/root associations, unsupported draw signatures and invalid argument
resources without dereferencing foreign handles.

Generated inventory **v3**, `internal-headless-w2-in-progress`, records placed
buffers, GPUVA alias bounds, whole-buffer alias barriers and dispatch-only
indirect execution, with fifteen registered OS evidence gates and the callback
placement fixture. Version 2 introduced the buffer/alias subset; v3 adds four
indirect gates. The compiler bridge remains ABI version 1 and
`complete_product_feature_level` remains null. The W1 v1 inventory above
describes its closure checkpoint; later inventories explicitly leave W2 open.
Descriptor tables/CBVs/samplers, images/texture aliasing, finite ranged barriers,
queries/predication, indirect root changes/draws and the rest of the W2
acceptance table remain unimplemented in the owned frontend.

Validation: native compiler/DDI 4/4, callback probes 65/65, stock-runtime probes
47/47 after the final alias-bound refresh, then 51/51 after indirect execution
and refreshed profile-v3 packaging. The full assertions-enabled
cached/PCH-disabled suite passed 4400 tests (15 skipped, 10 unsupported) after
the indirect implementation, including its four native selectors. FeMe Vulkan
identity is verified before each Vulkan-inclusive test launch. No driver
installation, system-binary replacement or shared-environment process reset
was used.

The dated prerequisite entries below are historical compiler/plan evidence;
their W0/W1 open-status statements do not describe the current owned frontend.

W2(a) prerequisite progress (2026-11-21): the
[root-binding-plan follow-up](W0WindowsIntegrationProbe.md#w2a-root-signature-parsing-and-immutable-binding-plans-vm-2026-11-21)
adds owned, read-only Root Signature 1.0/1.1 reflection and
`feme-run --inspect-root-signature`, accepting raw serialized layouts and
DXBC/DXIL RTS0 containers without dispatch. Plans preserve parameter kinds,
register classes/spaces/ranges, visibility, constants, root descriptors,
static samplers and serialized 1.1 flags, and resolve APPEND offsets.
They check register/table overlap, overflowing ranges and the 64-DWORD root
budget. LLVM's shared container views now check complete array bounds and
honor absolute range offsets, including noncontiguous/backward ranges and
samplers preceding parameter payloads. Canonical root metadata has an
error-returning plan reader that distinguishes absence from invalid input.
Twelve new unit cases and three source fixtures include real DXC/FXC
shader/root-only containers; the rebuilt full FeMe LIT suite passes
4,025 tests with zero failures. Both capability inventories reproduce
unchanged. This is a compiler/frontend parsing prerequisite, not root-driven
CPU lowering, descriptor preparation, shader/root compatibility validation
or enforcement of static/volatility promises. Explicit root-layout mapping
and multiple-CBV execution remain open under W2(a); W1 and owned
`CreateDevice` remain open.

W2(a) constant-row prerequisite progress (2026-11-21): the
[wide-row follow-up](W0WindowsIntegrationProbe.md#w2a-wide-constant-rows-and-bounded-reads-vm-2026-11-21)
extends the existing single use-inferred binding to homogeneous 16-/32-/64-bit
integer and floating-point rows, sharing the DXIL canonical shape matcher.
Array/row offsets use 64-bit arithmetic, declared spans must fit the
32-bit ABI size, and each scalar is independently bounded against its
array element and supplied bytes. Valid partial-row components survive;
invalid or incomplete components read zero without cross-element borrowing.
Odd strides use conservative alignment. AOT `feme-run --object` now receives
YAML root bytes through the same packing helper as normal/reference execution.
Three new unit cases and four source fixtures cover all six scalar types,
real native-16-bit DXC packing, varying indices, arithmetic overflow,
partial waves, repeated dispatches, and short/empty AOT input. Focused LIT
passes 700 cases; the rebuilt full suite passes 4,032 with zero failures.
This is not root-driven binding, general descriptor-backed CBVs, D3D12
execution or a W2(a) completion claim.

W2(a) explicit-constant selection progress (2026-11-21): the
[explicit-root follow-up](W0WindowsIntegrationProbe.md#w2a-explicit-root-constant-selection-vm-2026-11-21)
adds opt-in `--root-signature-constants` to `feme` and `feme-run`, with
matching stage/JIT API options. It selects the sole visible inline-constant
parameter from the checked 1.0/1.1 plan; missing/malformed layouts,
multiple visible constant parameters, denied stages and local signatures
are errors, not inferred fallbacks. The parameter's DWORD span controls
reflection and clips reads even when additional host bytes are supplied.
Descriptor-backed CBVs and cbuffer arrays are not promoted. Shared frontend
RTS0 preservation fixes the container payload previously lost before CPU
selection, including original FXC DXBC. Nine unit cases and three source
fixtures cover normal/reference/AOT execution, real DXC 1.0/1.1 layouts,
native 16-/64-bit packing, FXC constants, visibility, diagnostics and the
unchanged inferred default. Focused/full LIT pass 839/4,044 cases with
zero failures. This closes a single-parameter root-constant mapping subset,
not W2(a): multiple inline parameters, general CBVs, table preparation,
full shader/root compatibility and owned D3D12 execution remain open.

W2(a) declared-binding preflight progress (2026-11-21): opt-in explicit
constant selection now validates live bound-resource declarations before
normalization and selection metadata attachment. The entry/direct-helper
graph must match the checked root plan's class, space and stage visibility,
with each complete declaration contained in one binding. Native DXC rejects
an array split across adjacent singleton ranges; the regression retains
that SDK rejection and uses `/Vd` to independently test FeMe's rejection.
Dynamic/malformed declarations and indirect calls fail explicitly;
unrelated functions and dead handles do not contribute bindings. Seven unit
cases and a real DXC source fixture cover classes, holes, adjacency,
unbounded endpoints, samplers, helper reachability and exact repeated
normal/reference/AOT buffer-array output. The inferred default is unchanged.
This is binding identity validation, not descriptor preparation, class-aware
heap remapping, full resource-kind/promise compatibility or W2(a) completion.
Focused LIT passes 827 cases; the rebuilt full suite passes 4,052, with
15 skipped, 10 unsupported and zero failures, from 4,077 discovered tests.

W2(a) buffer-namespace progress (2026-11-21): bound raw/typed buffers now
retain distinct DXIL SRV/UAV identities through normalization, reflection
and physical heap preparation. Equal register numbers no longer merge or
conflict across classes; each array gets its own bounded prefix range.
Host `BoundResourceBinding` and `feme-run` YAML support namespace
qualification (`register-class: srv|uav`). Unqualified bindings remain
compatible when unambiguous; ambiguous, invalid, duplicate qualified and
unmatched qualified inputs fail explicitly before JIT execution. Metadata
uses six-field `.v2` ranges while retaining legacy/SPIR-V metadata reading.
Artifact ABI 8 preserves namespaces in AOT reflection and rejects version-7
objects; shader argument layouts are unchanged. Combined-prefix overflow
and unbounded declarations remain fail-closed. Six unit cases and a native
DXC fixture cover class isolation, array output, retained dispatches,
partial waves, reference/AOT execution and negative host inputs. This
advances the overlapping-register acceptance subset, not descriptor/table
materialization, multiple inline parameters, general CBVs or owned D3D12
execution.
Focused LIT passes 841 cases; the rebuilt full suite passes 4,059, with
15 skipped, 10 unsupported and zero failures, from 4,084 discovered tests.

W2(a) root-descriptor-kind progress (2026-11-21): explicit-root preflight
now checks the containing parameter kind as well as class/space/range.
Root SRV/UAV descriptors admit raw/structured buffers, not typed buffers or
textures. Descriptor tables retain the existing resource-kind behavior.
A canonical type matrix covers both Root Signature 1.0/1.1, SRV/UAV,
raw/structured/typed buffers, textures, multisample and feedback textures.
The native DXC fixture retains the SDK's typed-SRV root-descriptor rejection
and compiles that layout with `/Vd` to independently verify FeMe's rejection
in normal/reference/AOT compilation. Valid raw/structured roots and typed
tables execute repeated dispatches with full input/output/guard readbacks;
the inferred default remains unchanged. This does not validate counters,
descriptor promises or contents, materialize D3D12 tables, support general
CBVs/multiple inline parameters or close W2(a)/owned device execution.
Focused LIT passes 844 cases; the rebuilt full suite passes 4,062, with
15 skipped, 10 unsupported and zero failures, from 4,087 discovered tests.

W2(a) unread-root-contract progress (2026-11-21): the shared reflection
reader now retains the selected inline parameter's register/space and full
DWORD span even if the shader has no surviving cbuffer reads. It merges
validated selection metadata with existing resource usage, preserving heap
flags/indices/ranges, and creates root-only reflection for resource-free
functions. Lowering and shader argument layouts remain unchanged. Three
unit cases cover absent/use-based metadata, both compilation backends with
and without heap access, and actual native-object reflection bytes. A real
DXC fixture verifies absent cbuffer loads and repeated normal/reference/AOT
execution, partial waves and untouched guards, including resource-free
shaders and omitted unused root bytes. Focused/full LIT pass 848/4,066 cases
with zero failures; artifact ABI stays 8 and inferred behavior is unchanged.
This is stable single-parameter reflection, not multiple inline parameters,
general CBVs, descriptor materialization or owned D3D12 execution.

W2(a)/W2(b) native-heap-flag progress (2026-11-21): opt-in explicit-root
preflight now requires the matching resource/sampler direct-index root flag
for live original heap handles in the entry/direct-helper graph. It runs
before normalization; traditional bound emulation does not require native
flags. Two unit cases cover both signature versions, independent flags,
canonical resource/sampler types, helpers and dead/unrelated handles.
A real SM 6.6 DXC fixture executes nonuniform two-entry resource-heap
indexing on partial waves, retaining three normal/reference/AOT dispatches
with complete guard readbacks. The measured SDK accepts missing/wrong flags
without `/Vd`; FeMe independently rejects both in explicit-root compilation,
while inferred execution is preserved. Focused LIT passes 851 cases in
6.53 seconds; full LIT passes 4,069 with 15 skipped, 10 unsupported and
zero failures, from 4,094 discovered tests in 124.85 seconds. Timings are
not a controlled performance comparison. This is root-flag admission, not full
dynamic descriptor preparation, new sampler execution or owned D3D12
execution; artifact ABI remains 8 and W2(a)/W2(b) stay open.

W2(a) static-sampler-mode progress (2026-11-21): explicit-root preflight
now checks visible static filters against canonical sampler declarations.
Default mode accepts ordinary/minimum/maximum filters; comparison mode
requires comparison filters. The complete reduction field is checked,
not bit 7 alone. Static lookup is shared with range coverage and retains
register/space/visibility and helper/dead-handle behavior. Two unit cases
cover all 36 valid filters, default/comparison/unsupported modes, both
signature versions, tables, native heaps and stage-disjoint samplers.
Canonical IR verifies exact normal/reference/AOT mismatch diagnostics.
Native SDK DXC accepts the mismatched declarations without `/Vd`; a
separate fixture preserves that measurement and existing unraised bound
sampling rejection. Those DXC shaders do not yet reach canonical sampler
preflight, and no new sampler raising/materialization/execution is claimed.
Focused LIT passes 855 in 10.91 seconds; full LIT passes 4,073, with
15 skipped, 10 unsupported and zero failures, from 4,098 discovered tests
in 73.94 seconds. Timings are not a controlled performance comparison.
Inferred admission, artifact ABI 8 and shader argument layouts are unchanged;
table/native-heap descriptor contents and owned D3D12 execution remain
open, as do W2(a)/W2(b).

W2(a) native legacy-sampler progress (2026-11-22): the private
`!dx.resources` reader now preserves checked default/comparison sampler
modes, and legacy `createHandle` raises class-qualified sampler handles
through the existing cast bridge. Register/space/range and relative
indexing are retained; malformed/unsupported modes remain unraised for
admission to reject. A transform fixture covers modes, rebasing, unbounded
ranges and opaque consumers, including an SRV-mislabeled sampler guard.
The real DXC fixture now verifies static-mode mismatches through
normal/reference/AOT compilation with Root Signature 1.0/1.1, without
`/Vd`. Valid comparison linkage retains unsupported comparison-access
admission; ordinary/inferred sampling now reaches the explicit unsupported
bound-descriptor boundary. This supersedes the earlier native-shader
preflight gap, not descriptor materialization or sampling execution.
Focused LIT passes 858 in 4.70 seconds; full LIT passes 4,074, with
15 skipped, 10 unsupported and zero failures, from 4,099 discovered tests
in 69.15 seconds. One new transform fixture adds one pass. Timings are not
a controlled performance comparison. Artifact ABI 8 and shader argument
layouts are unchanged; W2(a)/W2(b) and owned D3D12 execution remain open.

W2(a) level-zero comparison mapping progress (2026-11-22): LLVM now lowers
scalar FP32 `llvm.dx.resource.samplecmplevelzero` to DXIL opcode 65, and
FeMe raises the supported wire form back to that canonical intrinsic.
Real forward/reverse roundtrips cover 1D, 2D and cube-array coordinates,
comparison references and nonzero offsets. Raising requires a comparison
sampler and field-zero scalar uses; status, aggregate, extra-component,
malformed-type and unsupported-dimension cases remain unraised without
adding a duplicate sample read. The actual SDK DXC comparison fixture now
reaches unsupported bound-descriptor admission after valid root linkage.
Canonical bindless comparison sampling is explicitly rejected in
normal/reference/AOT CPU compilation until CPU lowering exists. Implicit
`SampleCmp`, clamps, half/vector results and descriptor/static-sampler
materialization remain open; this is not sampling execution.

Focused FeMe LIT passes 861 in 14.71 seconds; full FeMe LIT passes 4,077,
with 15 skipped, 10 unsupported and zero failures, from 4,102 discovered
tests in 157.62 seconds. DirectX LIT passes 630, with one expected failure
and one unsupported, from 632 discovered tests in 97.36 seconds. The latter
completed serially after an eight-worker run lost a worker process without
a test-specific failure; the interruption's cause is not established.
Three new FeMe fixtures add three passes. Assertions, disabled PCH and the
two-worker build limit are retained; timings are not a controlled speedup.
Artifact ABI 8 and argument layouts are unchanged. W2(a)/W2(b), owned
D3D12 execution and `CreateDevice` (`E_NOTIMPL`) remain open.

W2(a) bounded comparison CPU execution progress (2026-11-22): heap-backed
scalar FP32 `Texture2D::SampleCmpLevelZero` now lowers through the existing
shared comparison image helper. Admission and lowering share one predicate
for texture/sampler handles, two FP32 coordinates, reference and constant
i32 texel offsets. Explicit LOD zero, zero derivatives/bias and no shader
MinLod clamp preserve the level-zero contract. Consumed dead handles are
removed for AOT, and comparison use sets the existing sampler-heap
reflection/artifact flag without changing ABI 8 or argument layouts.

Canonical and actual SDK DXC fixtures verify point and bilinear comparison,
negative offsets, divergent coordinates/references, nonuniform two-entry
image/sampler heaps, five-thread partial waves, complete output guards and
repeated normal/reference/AOT dispatches. Transform tests check explicit
LOD zero, positive/negative offsets, sampler reflection, repeat-pass
idempotence and unsupported dimension/vector/dynamic-offset preservation.
Default sampler admission still fails explicitly. Native multi-component
raw stores remain unsupported; the DXC fixture uses supported scalar stores.
Full FeMe LIT passes 4,080, with 15 skipped, 10 unsupported and zero failures,
from 4,105 discovered tests in 102.27 seconds. Three new fixtures add three
passes; assertions, disabled PCH and the two-worker build limit are retained.
Timings are not a controlled speedup comparison.

Bound image/sampler normalization, static descriptor materialization,
other comparison dimensions/types, implicit `SampleCmp`, clamps and
dynamic/undefined offsets remain open. This proves bounded runner execution,
not an owned D3D12 device or full sampling conformance. `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b) are not closed. No new adapter-matrix or
external Vulkan CTS result is claimed.

W2(a) array comparison CPU execution progress (2026-11-22): scalar FP32
heap-backed `Texture2DArray::SampleCmpLevelZero` now lowers through the
existing shared array comparison helper. Admission and lowering share
shape-aware coordinate validation: three FP32 coordinates for an array
versus two for plain 2D, with two constant spatial i32 offsets in either
case. The array layer is passed separately and is never treated as an
offset. Explicit LOD zero, sampler reflection, dead-handle cleanup and
argument/artifact ABI 8 behavior are retained.

Four new fixtures cover array lowering/idempotence/reflection, missing-layer
admission errors in normal/reference/AOT, canonical point/bilinear comparison
and real SDK DXC execution. Distinct layer contents, negative offsets,
divergent coordinates, five-thread partial waves, complete output guards
and repeated dispatches make layer/offset mistakes observable. The real
LLVM forward/reverse fixture also now covers 2D-array coordinates and
positive/negative spatial offsets.

Focused LIT passes 9 in 5.16 seconds. Full FeMe LIT passes 4,084, with
15 skipped, 10 unsupported and zero failures, from 4,109 discovered tests
in 74.39 seconds. Four added fixtures add four passes. Assertions, disabled
PCH and the two-worker build limit are retained; timings are not a controlled
performance comparison. 1D/cube comparison CPU execution, implicit comparison,
clamps, half/vector results and dynamic/undefined offsets remain open.
Bound image/sampler normalization, static descriptor materialization and
owned D3D12 execution are not established. `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b) are not closed. No new adapter-matrix or external
Vulkan CTS result is claimed.

W2(a) 1D comparison CPU execution progress (2026-11-22): scalar FP32
heap-backed `Texture1D`/`Texture1DArray::SampleCmpLevelZero` now lowers
through the existing shared 1D comparison helpers. Plain 1D uses scalar
FP32 U and a constant scalar i32 spatial offset; the array uses FP32
(U, layer) coordinates with the same scalar offset. Eligibility remains
shared between admission and lowering. The comparison path no longer
depends on ordinary 2D/cube handle classification, so ordinary DXIL 1D
sampling/loading is deliberately unchanged.

Four new fixtures verify helper operands, signed scalar offsets, sampler
reflection, idempotence, malformed shape preservation, unchanged ordinary
1D `SampleLevel` and dynamic-offset rejection in normal/reference/AOT.
Canonical point/linear comparisons and actual SDK DXC execution cover
divergent coordinates/layers, five-thread partial waves, complete guards
and repeated normal/reference/AOT dispatches. The real LLVM forward/reverse
fixture now also covers 1D-array coordinates and a scalar signed offset.

Focused LIT passes 14 in 8.07 seconds. Full FeMe LIT passes 4,088, with
15 skipped, 10 unsupported and zero failures, from 4,113 discovered tests
in 91.24 seconds. Four added fixtures add four passes. Assertions, disabled
PCH and the two-worker build limit are retained; timings are not a controlled
performance comparison. Artifact ABI 8, argument layouts and Vulkan behavior
are unchanged. Cube comparison CPU execution, implicit comparison, clamps,
half/vector results, dynamic/undefined offsets, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b) are not closed. No new adapter-matrix or
external Vulkan CTS result is claimed.

W2(a) cube comparison CPU execution progress (2026-11-22): scalar FP32
heap-backed `TextureCube`/`TextureCubeArray::SampleCmpLevelZero` now lowers
through the existing shared cube comparison helpers. Three FP32 direction
components select a face, with a fourth FP32 cube-array element coordinate.
Explicit LOD zero, zero direction derivatives, sampler reflection and
dead-handle cleanup are retained. Unused scalar i32 offsets accept
poison/undef or zero; nonzero/dynamic offsets fail admission.

The runner now prepares all six physical faces for a cube. Cube-array
`array-layers` retains physical-layer meaning and must explicitly be a
positive multiple of six (12 means two cubes). Nonzero square face extents
and checked subresource-size multiplication prevent malformed or overflowing
cube heaps. Host vector allocation limits are rejected explicitly as well.
This fixes runner preparation, not D3D descriptor materialization.

Five new fixtures verify helper operands, idempotence/reflection, offset
admission, malformed heap geometry and overflow, canonical execution and
actual SDK DXC execution. Thirteen-thread guarded repeated normal/reference/
AOT dispatches sample every face and both array elements; five reference
thresholds encode six distinct face depths, making wrong face/element
selection observable. The real LLVM forward/reverse fixture now includes
plain cubes alongside its existing cube-array case.

Focused LIT passes 19 in 7.04 seconds. Full FeMe LIT passes 4,093, with
15 skipped, 10 unsupported and zero failures, from 4,118 discovered tests
in 78.58 seconds. The added plain-cube roundtrip and host allocation-limit
case also pass targeted reruns. Five added fixtures add five passes.
Assertions, disabled PCH and
the two-worker build limit are retained; timings are not a controlled
performance comparison. Artifact ABI 8 and argument layouts are unchanged.
Implicit comparison, clamps, half/vector results, broader sampling
conformance, bound/static descriptor materialization and owned D3D12
execution remain open. `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)
are not closed. No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a) implicit comparison compiler mapping progress (2026-11-22): scalar
FP32 `SampleCmp` now has numbered opcode-64 LLVM forward lowering and
checked FeMe reverse raising. Coordinates, signed spatial offsets,
comparison references and the final optional FP32 MinLod clamp survive.
Undefined/poison clamps select the plain canonical intrinsic; real zero,
nonzero and dynamic clamps select `samplecmp.clamp`. Unsupported result
uses, malformed clamps, default samplers and 3D textures remain unraised
without introducing another sample read.

Six new fixtures cover LLVM positive/invalid lowering, real forward/reverse
roundtrips across all six comparison shapes, raw raising guards, native SDK
DXC plain/dynamic-clamp pixel-shader import and normal/reference/AOT CPU
admission. Both implicit forms explicitly require derivative-aware CPU
lowering; implicit LOD is not approximated as zero.

Focused combined LIT passes 35 in 16.89 seconds. Full FeMe LIT passes 4,097,
with 15 skipped, 10 unsupported and zero failures, from 4,122 discovered
tests in 78.90 seconds. Serial DirectX LIT passes 632, with one expected
failure and one unsupported, from 634 discovered tests in 105.11 seconds.
Four FeMe fixtures add four passes; two LLVM fixtures add two passes.
Assertions, disabled PCH, sccache and the two-worker build limit are retained;
timings are not a controlled performance comparison. Artifact ABI 8 and
argument layouts remain unchanged. Implicit comparison CPU execution,
shader clamps, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b) are not closed. No new adapter-matrix or
external Vulkan CTS result is claimed.

W2(a)/W3(b) fragment comparison CPU execution progress (2026-11-22):
heap-backed scalar FP32 `Texture2D::SampleCmp`, including the optional shader
MinLod clamp, now lowers in fragment stages through the existing comparison
runtime. Real coarse U/V quad derivatives select implicit LOD; comparison
references, constant signed offsets, sampler reflection and dead-handle
cleanup are retained. Admission, signature growth and lowering share one
read-only predicate. Compute/unannotated stages, other implicit shapes and
dynamic/undefined offsets still reject explicitly, rather than substituting
LOD zero. Existing six-shape level-zero execution is unchanged.

One new LIT fixture and two unit tests cover exact helper/derivative/clamp
operands, idempotence/reflection, admission and compiled fragment execution.
Distinct mip depths make derivative-selected mip 1, explicit mip 0 and
shader-clamped mip 2 observably different. Helper-only horizontal lanes
contribute to derivatives without writing outputs. Wave sizes 4/8,
one/three quads, partial final waves, guards, result masks and repeated
invocation pass. The existing compute admission fixture retains normal/
reference/AOT rejection. This is canonical compiled fragment evidence,
not native DXC shader execution through an owned D3D12 device.

Selected CPU/comparison LIT passes 821 in 5.48 seconds. Full FeMe LIT passes
4,100, with 15 skipped, 10 unsupported and zero failures, from 4,125
discovered tests in 78.78 seconds. Three added tests add three passes.
Assertions, disabled PCH, sccache and the two-worker build limit are retained;
timings are not a controlled performance comparison. Artifact ABI 8 and
argument layouts remain unchanged. Broader comparison conformance, other
implicit shapes/stages, bound/static descriptor materialization and owned
D3D12 execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed. No new adapter-matrix or external Vulkan
CTS result is claimed.

W2(a)/W3(b) array fragment comparison CPU progress (2026-11-23): heap-backed
scalar FP32 `Texture2DArray::SampleCmp`, including the optional shader
MinLod clamp, now lowers in fragment stages through the shared array
comparison helper. The third FP32 coordinate selects the layer separately;
only U/V are differentiated and signed constant offsets remain spatial.
The existing read-only matcher gates admission, signature growth and
lowering. Sampler reflection, dead-handle cleanup, plain 2D and six-shape
level-zero behavior are retained. Compute/unannotated stages, other
implicit shapes, missing-layer coordinates and dynamic/undefined offsets
still reject explicitly.

One new LIT fixture and two unit tests cover exact array helper operands,
four spatial derivatives, idempotence/reflection, admission and compiled
fragment execution. Complementary layer depths across three mips make
wrong layer or mip selection observable. Divergent layers/references,
per-lane dynamic zero/two MinLod clamps, helper-only horizontal lanes,
wave sizes 4/8, one/three quads, partial final waves, output guards, result
masks and repeated invocation pass. Existing fixtures also verify plain
array lowering and actual SDK DXC plain/dynamic-clamp array pixel-shader
import. This is canonical compiled fragment execution and native import
evidence, not native DXC execution through an owned D3D12 device.

Selected CPU/comparison LIT passes 824 in 16.22 seconds. Full FeMe LIT
passes 4,103, with 15 skipped, 10 unsupported and zero failures, from
4,128 discovered tests in 129.34 seconds. Three added tests add three passes.
Assertions, disabled PCH, sccache and the two-worker build limit are
retained; timings are not a controlled performance comparison. Artifact
ABI 8 and argument layouts are unchanged. Other implicit shapes/stages,
broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed. No new adapter-matrix or external Vulkan
CTS result is claimed.

W2(a)/W3(b) 1D fragment comparison CPU progress (2026-11-23): heap-backed
scalar FP32 `Texture1D`/`Texture1DArray::SampleCmp` now lowers in fragment
stages through existing 1D comparison helpers. Plain U/offset are scalar;
arrays add a separate FP32 layer coordinate. Two coarse U derivatives
select implicit LOD; the layer is never differentiated. Signed constant
offsets, references and optional shader MinLod clamps survive. Shared
admission, signature growth, sampler reflection and dead-handle cleanup
are retained. Compute/unannotated stages, other implicit shapes,
missing-layer coordinates and dynamic/undefined offsets still reject
explicitly. Ordinary DXIL 1D sampling/loading eligibility is unchanged.

Two new LIT fixtures and two unit tests cover exact helper/derivative/
reference/offset/clamp operands, idempotence/reflection, admission, actual
SDK DXC plain/clamped 1D/array pixel-shader import and compiled execution.
A combined plain/array execution test distinguishes derivative-selected
mip 1, explicit mip 0 and clamped mip 2 with both X- and Y-derived
footprints. Complementary array-layer depths, divergent references/layers,
dynamic zero/two clamps, helper-only lanes, wave sizes 4/8, one/three quads,
partial final waves, output guards, result masks and repeated invocation
pass. This is canonical compiled execution and native import evidence,
not native DXC execution through an owned D3D12 device.

Selected CPU/comparison LIT passes 828 in 8.59 seconds. Full FeMe LIT
passes 4,107, with 15 skipped, 10 unsupported and zero failures, from
4,132 discovered tests in 69.41 seconds. Four added tests add four passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not a controlled performance comparison. Artifact ABI 8 and
argument layouts are unchanged. Implicit cube/array and other stages,
broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed. No new adapter-matrix or external Vulkan
CTS result is claimed.

W2(a)/W3(b) cube fragment comparison CPU progress (2026-11-23): heap-backed
scalar FP32 `TextureCube`/`TextureCubeArray::SampleCmp` now lowers in fragment
stages through existing shared cube comparison helpers. Six coarse
derivatives of the raw three-component direction feed the existing
face-projection/implicit-LOD runtime. The fourth cube-array element
coordinate stays separate and is never differentiated. References and
optional shader MinLod clamps survive. Unused scalar offsets accept
poison/undef or zero only; nonzero/dynamic offsets and malformed layers
reject explicitly. The shared matcher now admits all six comparison
shapes, still only in fragment stages. Compute/unannotated stages reject
rather than substituting LOD zero. Signature growth, sampler reflection,
dead-handle cleanup and level-zero behavior remain unchanged.

Two new LIT fixtures and two unit tests cover exact helper/derivative/
reference/layer/clamp operands, idempotence/reflection, admission, actual
SDK DXC plain/clamped cube/array pixel-shader import and compiled execution.
A combined plain/array test distinguishes implicit mip 1, explicit mip 0
and clamped mip 2 on all six faces, for both cube elements and both screen
derivative axes. Distinct face/layer/mip depths, divergent references/layers,
dynamic zero/two clamps, helper-only lanes, wave sizes 4/8, one/three quads,
partial final waves, output guards, result masks and repeated invocation
pass. This is canonical compiled execution and native import evidence,
not native DXC execution through an owned D3D12 device.

Selected CPU/comparison LIT passes 832 in 14.99 seconds. Full FeMe LIT
passes 4,111, with 15 skipped, 10 unsupported and zero failures, from
4,136 discovered tests in 137.56 seconds. Four added tests add four passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not a controlled performance comparison. Artifact ABI 8 and
argument layouts are unchanged. Other stages/shapes, broader sampling
conformance, bound/static descriptor materialization and owned D3D12
execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed. No new adapter-matrix or external Vulkan
CTS result is claimed.

W2(a)/W3(b) biased-sampling compiler progress (2026-11-23): FP32
`SampleBias` now has checked opcode-61 reverse raising against LLVM's
existing forward lowering. Scalar and two-/three-/four-component FP32
texels and default samplers are supported for 1D/array, 2D/array, 3D and
cube/array textures. Coordinates/layers, bias and signed/dynamic spatial
offsets survive. Undefined/poison clamps select the plain intrinsic;
real zero/nonzero/dynamic MinLod clamps remain clamped. Unused offset
slots must be poison/undef or zero; cubes receive an unused scalar poison
offset. Operand types, complete result shape and every result use are
checked before adding a sample. Status/aggregate/out-of-width uses,
comparison samplers, half/integer texels, unsupported shapes and malformed
calls stay unraised without introducing an extra read.

Four new LIT fixtures and one unit test cover seven-shape LLVM forward/
reverse roundtrips with exact coordinate/layer/bias/offset/clamp values,
scalar and two-/three-/four-component results, raw guards, idempotence,
actual SDK DXC plain/zero-clamped/dynamic-clamped pixel-shader import and
normal/reference/AOT CPU rejection. Both biased intrinsics fail explicit
CPU admission in fragment, compute and unannotated stages; dead declarations
remain harmless. This closes an import prerequisite, not biased execution:
derivative-aware CPU lowering, gradient import/execution and broader
sampling conformance remain open. No implicit LOD is replaced with zero.

Expanded CPU/DXIL/comparison LIT passes 895 in 7.43 seconds. Full FeMe LIT
passes 4,116, with 15 skipped, 10 unsupported and zero failures, from
4,141 discovered tests in 65.41 seconds. Five added tests add five passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not controlled speedups. Existing comparison execution,
SPIR-V bias handling, artifact ABI 8 and argument layouts are unchanged.
Bound/static descriptor materialization and owned D3D12 execution remain
open. `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) fragment biased-sampling CPU progress (2026-11-23): heap-backed
FP32 `Texture2D::SampleBias` now lowers in fragment stages through the
existing shared 2D sampler helper. Real coarse U/V derivatives select
implicit LOD; bias, constant signed spatial offsets and optional shader
MinLod clamps survive. Scalar/vector results up to the declared FP32
texel width (at most four) narrow the runtime's four-component result.
Admission, signature growth and lowering share a read-only matcher.
Sampler reflection and post-traversal dead-handle cleanup are retained.
Compute/unannotated stages, other shapes, non-heap handles, comparison
samplers and dynamic/undefined offsets still reject explicitly.

One new LIT fixture and two unit tests cover exact helper/derivative/
bias/offset/clamp operands, scalar/vector result shaping, idempotence,
reflection, admission and compiled fragment execution. A combined compiled
test distinguishes derivative-selected mip 1 from negative-/positive-bias
mips 0/2 and shader-clamped mip 2. Distinct mip/texel/component values make
wrong LOD, offset or channel selection observable. Both screen derivative
axes, divergent -1/0/+1 bias and zero/two clamps, helper-only lanes, wave
sizes 4/8, one/three quads, partial final waves, output guards, result
masks and repeated invocation pass. Existing seven-shape LLVM roundtrips,
native SDK DXC import and normal/reference/AOT compute rejection still pass.
This is canonical compiled execution, not native DXC execution through
an owned D3D12 device.

Expanded CPU/DXIL/comparison LIT passes 898 in 9.42 seconds. Full FeMe LIT
passes 4,119, with 15 skipped, 10 unsupported and zero failures, from
4,144 discovered tests in 65.33 seconds. Three added tests add three passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not controlled speedups. Existing comparison execution,
ordinary DXIL sampling, SPIR-V bias handling, artifact ABI 8 and argument
layouts are unchanged. Other biased shapes/stages, gradient mapping/
execution, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) array biased-sampling CPU progress (2026-11-23): heap-backed
FP32 `Texture2DArray::SampleBias` now lowers in fragment stages through
the shared array sampler helper. The third FP32 coordinate selects the
layer independently; only U/V are differentiated and both signed
constant offsets remain spatial. Bias, optional shader MinLod clamps,
scalar/vector result shaping, sampler reflection and dead-handle cleanup
are retained. Admission, signature growth and lowering share the matcher.
Compute/unannotated stages, other biased shapes, malformed layer coordinates
and dynamic/undefined offsets still reject explicitly.

One new LIT fixture and two unit tests cover exact layer/derivative/bias/
offset/clamp operands, result shaping, idempotence/reflection, admission
and compiled execution. Distinct layer/mip/texel/component values detect
wrong layer, mip, offset or channel selection. Both screen derivative
axes, divergent layers and -1/0/+1 bias, dynamic zero/two clamps,
helper-only lanes, wave sizes 4/8, one/three quads, partial final waves,
output guards, result masks and repeated invocation pass. Expanded
fixtures verify native SDK DXC plain/clamped array import and array-specific
normal/reference/AOT compute rejection. Native import remains distinct
from canonical execution and owned-device execution.

Expanded CPU/DXIL/comparison LIT passes 901 in 16.27 seconds. Full FeMe LIT
passes 4,122, with 15 skipped, 10 unsupported and zero failures, from
4,147 discovered tests in 95.68 seconds. Three added tests add three passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not controlled speedups. Existing plain 2D sampling/comparison,
SPIR-V bias handling, artifact ABI 8 and argument layouts are unchanged.
Other biased shapes/stages, gradient mapping/execution, broader sampling
conformance, bound/static descriptor materialization and owned D3D12
execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) cube biased-sampling CPU progress (2026-11-23): heap-backed
FP32 `TextureCube`/`TextureCubeArray::SampleBias` now lowers in fragment
stages through the existing cube sampler helpers. Six coarse raw-direction
derivatives feed the shared face-projection/implicit-LOD runtime. The
fourth cube-array element coordinate is passed separately and never
differentiated. Bias, optional shader MinLod clamps, scalar/vector result
shaping, sampler reflection and post-traversal dead-handle cleanup are
retained. Admission, signature growth and lowering share the matcher.
Unused scalar offsets accept poison/undef or zero only; nonzero/dynamic
offsets, malformed coordinates and compute/unannotated stages still reject.

One new LIT fixture and two unit tests cover exact six-derivative/element/
bias/clamp operands, result shaping, idempotence/reflection, admission and
compiled execution. Distinct face/element/mip/component values distinguish
all six faces, both cube elements and derivative-selected mip 1 from biased
mips 0/2 and shader-clamped mip 2. Both screen derivative axes, divergent
elements and -1/0/+1 bias, dynamic zero/two clamps, helper-only lanes,
wave sizes 4/8, one/three quads, partial final waves, output guards, result
masks and repeated invocation pass. Expanded fixtures verify native SDK
DXC plain/clamped cube/array import and shape-specific normal/reference/AOT
compute rejection. Native import remains distinct from canonical execution
and owned-device execution.

Expanded CPU/DXIL/comparison LIT passes 904 in 10.30 seconds. Full FeMe LIT
passes 4,125, with 15 skipped, 10 unsupported and zero failures, from
4,150 discovered tests in 73.22 seconds. Three added tests add three passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not controlled speedups. Existing 2D/array biased sampling,
comparison execution, ordinary DXIL sampling, SPIR-V bias handling,
artifact ABI 8 and argument layouts are unchanged. 1D/3D biased execution,
other stages, gradient mapping/execution, broader sampling conformance,
bound/static descriptor materialization and owned D3D12 execution remain
open. `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) 1D biased-sampling CPU progress (2026-11-23): heap-backed
FP32 `Texture1D`/`Texture1DArray::SampleBias` now lowers in fragment stages
through the existing 1D sampler helpers. Plain 1D uses scalar FP32 U and
one constant signed scalar i32 offset; arrays add a separate second layer
coordinate. Only U is differentiated, and offsets remain spatial. Bias,
optional shader MinLod clamps, scalar/vector result shaping, sampler
reflection and post-traversal dead-handle cleanup are retained. The shared
matcher gates admission, signature growth and lowering without broadening
ordinary DXIL 1D sampling/loading. Malformed coordinates, dynamic/poison/
undefined offsets and compute/unannotated stages still reject explicitly.

One new LIT fixture and two unit tests cover exact coordinate/layer/
derivative/bias/offset/clamp operands, result shaping, idempotence/reflection,
admission and compiled execution. Distinct layer/mip/texel/component values,
mip-0/mip-1 footprints, both screen derivative axes, divergent layers and
-1/0/+1 bias, dynamic zero/two clamps, scalar/vector widths one through four,
helper-only lanes, wave sizes 4/8, one/three quads, partial final waves,
output guards, result masks and repeated invocation pass. Expanded fixtures
verify native SDK DXC plain/clamped 1D/array import and shape-specific normal/
reference/AOT compute rejection. Native import remains distinct from
canonical execution and owned-device execution.

Expanded CPU/DXIL/comparison LIT passes 907 in 10.19 seconds. Full FeMe LIT
passes 4,128, with 15 skipped, 10 unsupported and zero failures, from
4,153 discovered tests in 66.09 seconds. Three added tests add three passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not controlled speedups. Existing 2D/cube biased sampling
(including arrays), comparison execution, ordinary DXIL sampling, SPIR-V
bias handling, artifact ABI 8 and argument layouts are unchanged. 3D biased
execution, other stages, gradient mapping/execution, broader sampling
conformance, bound/static descriptor materialization and owned D3D12
execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) 3D biased-sampling CPU progress (2026-11-23): heap-backed
FP32 `Texture3D::SampleBias` now lowers in fragment stages through the
existing 3D sampler helper. FP32 (U, V, W), six coarse spatial derivatives,
bias, three constant signed i32 offsets and optional shader MinLod clamps
are preserved. Scalar/vector results up to the declared texel width (at
most four), sampler reflection and post-traversal dead-handle cleanup are
retained. Admission, signature growth and lowering share the matcher.
Malformed coordinates/offset widths, dynamic/poison/undefined or partially
undefined offsets and compute/unannotated stages still reject explicitly.
Ordinary DXIL 3D sampling/loading is not broadened.

One new LIT fixture and two unit tests cover exact six-derivative/XYZ
offset/bias/clamp operands, result shaping, idempotence/reflection,
admission and compiled execution. Distinct mip/XYZ-texel/component values
isolate U-, V- and W-driven LOD on both screen derivative axes, baseline
mip 1, biased mips 0/2 and shader-clamped mip 2. Positive/negative offsets
on all three axes, divergent -1/0/+1 bias and dynamic zero/two clamps,
scalar/vector widths one through four, helper-only lanes, wave sizes 4/8,
one/three quads, partial final waves, output guards, result masks and repeated
invocation pass. Expanded fixtures verify native SDK DXC plain/clamped
3D import and normal/reference/AOT compute rejection for both forms.
Native import remains distinct from canonical execution and owned-device
execution.

Expanded CPU/DXIL/comparison LIT passes 910 in 21.49 seconds. Full FeMe LIT
passes 4,131, with 15 skipped, 10 unsupported and zero failures, from
4,156 discovered tests in 145.31 seconds. Three added tests add three passes.
Assertions, disabled PCH, sccache and the two-worker build limit remain;
timings are not controlled speedups. This completes bounded fragment FP32
biased execution for all seven raised texture shapes, not broader sampling
conformance. Existing 1D/2D/cube biased sampling (including arrays),
comparison execution, ordinary DXIL sampling, SPIR-V bias handling,
artifact ABI 8 and argument layouts are unchanged. Other stages, gradient
mapping/execution, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) gradient-sampling compiler progress (2026-11-23): FP32 DXIL
`SampleGrad` now raises opcode 63 to `llvm.dx.resource.samplegrad[.clamp]`
against LLVM's existing forward lowering. Scalar/vector FP32 texels up to
four components use default samplers for 1D/array, 2D/array, 3D and cube/
array textures. Coordinates/layers, dP/dX, dP/dY, signed/dynamic spatial
offsets and optional real MinLod clamps survive. Gradient width excludes
array layers: one for 1D/array, two for 2D/array, three for 3D/cube/array.
Undefined/poison clamps select the plain intrinsic; zero and dynamic real
clamps remain clamped. Unused gradient/offset wire slots must be undef/
poison or zero. Bias and gradient raising share complete operand/result/
use validation before adding a sample, so status/aggregate/out-of-width
uses and malformed calls stay unraised without introducing a second read.
Comparison samplers, half/integer texels and unsupported shapes stay unraised.

Four LIT fixtures and one unit test cover seven-shape LLVM forward/reverse
roundtrips, exact coordinate/layer/gradient/offset/clamp values, scalar and
two-/three-/four-component FP32 results, idempotence, four accepted raw
clamp/dynamic cases, eighteen rejected raw cases and native SDK DXC plain/
clamped pixel-shader import for all seven shapes. Both gradient intrinsics
still fail explicit CPU admission in every stage; normal/reference/AOT
compute rejection is tested. This is compiler mapping, not gradient CPU
execution, descriptor materialization or owned-device execution.

Expanded CPU/DXIL/comparison/gradient LIT passes 915 in 14.55 seconds. Full
FeMe LIT passes 4,136, with 15 skipped, 10 unsupported and zero failures,
from 4,161 discovered tests in 70.58 seconds. Five added tests add five
passes. Assertions, disabled PCH, sccache and the two-worker build limit
remain; timings are not controlled speedups. Existing biased/comparison
execution, ordinary DXIL sampling, SPIR-V gradient handling, artifact ABI 8
and argument layouts are unchanged. Gradient CPU execution, broader sampling
conformance, bound/static descriptor materialization and owned D3D12
execution remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) explicit 2D gradient CPU execution progress (2026-11-23):
heap-backed FP32 plain `Texture2D::SampleGrad` now lowers through the existing
shared 2D sampling runtime. Admission and lowering share a predicate for
heap-backed handles, default samplers, shape-matched coordinates/gradients,
constant signed offsets and scalar/vector results up to the declared texel
width (at most four). Plain and shader-MinLod-clamped calls are supported.
Supplied dP/dX and dP/dY drive LOD directly, with zero shader bias and no
synthesized derivatives or LOD-zero approximation. Unlike implicit/bias
sampling, explicit gradients need no fragment-only gate: compute, graphics
and unannotated canonical functions share this bounded admission.

Transform tests check exact derivative ordering, offsets, clamp forwarding,
result shaping, handle cleanup, reflection, idempotence and malformed-input
rejection. Compiled fragment tests independently vary all four gradient
components to select mips 0/1/2 despite lane-uniform coordinates, with
divergent clamps, signed offsets, scalar/vector components, helper lanes,
partial waves, output guards and repeats. Normal/reference compute tests
verify divergent supplied-gradient mip selection and clamps. A five-lane
normal/reference/AOT runner fixture checks signed offsets, result components,
partial waves, guards and repeats on one mip; runner image YAML still
prepares only one mip. Other gradient shapes remain explicitly rejected,
including normal/reference/AOT array compute dispatch.

The assertions-enabled, PCH-disabled, sccache ARM64 build passes with `-j2`.
Focused CPU/DXIL/sampling LIT passes 920 tests in 18.21 seconds. Full FeMe LIT
passes 4,141 tests, with 15 skipped, 10 unsupported and zero failures, from
4,166 discovered tests in 77.26 seconds. Five new tests add five passes.
Timings are not controlled speedups. Existing biased/comparison execution,
ordinary DXIL sampling/loading eligibility, SPIR-V gradient handling,
artifact ABI 8 and argument layouts are unchanged. Other gradient shapes,
broader sampling conformance, bound/static descriptor materialization and
owned D3D12 execution remain open. Native SDK import is not owned-device
execution; `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) explicit 2D-array gradient CPU execution progress (2026-11-23):
heap-backed FP32 `Texture2DArray::SampleGrad` now executes through the existing
shared array sampling runtime. The shared admission/lowering predicate admits
three-component `(U,V,layer)` coordinates and two-component dP/dX and dP/dY:
the layer is never differentiated. Default samplers, scalar/vector results up
to the declared texel width (at most four), constant signed spatial offsets
and optional shader MinLod clamps retain the plain-2D contract. Supplied
gradients select LOD in any stage, without synthesized derivatives, an
LOD-zero approximation or a new runtime entry point.

Transform tests verify exact derivative ordering and separate layer
forwarding, offsets, clamps, result shaping, reflection, handle cleanup and
idempotence. Missing layers and layer-width gradients stay untouched;
admission tests reject dynamic, undefined, poison and partially undefined
offsets in fragment, vertex, compute and unannotated functions. Compiled
fragment tests independently vary all four signed gradient components to
select mips 0/1/2 despite lane-uniform U/V, with divergent layers/clamps,
offsets, components, helpers, partial waves, guards and repeats.
Normal/reference compute tests independently vary layer and mip selection.
A five-lane normal/reference/AOT runner fixture checks divergent layers,
gradients/clamps, scalar/vector results, signed offsets, partial waves,
guards and repeats on one mip; runner image YAML still prepares only one
mip. Unsupported normal/reference/AOT gradient admission now uses 3D.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 925 in 18.93 seconds; full FeMe LIT
passes 4,146 with 15 skipped, 10 unsupported and zero failures among
4,171 discovered tests in 76.97 seconds. Five new tests add five passes.
Timings are not controlled speedups. Existing biased/comparison execution,
ordinary DXIL sampling/loading eligibility, SPIR-V gradient handling,
artifact ABI 8 and argument layouts remain unchanged. 1D/array, 3D and
cube/array gradient CPU execution, broader conformance, bound/static
descriptor materialization and owned D3D12 execution remain open. Native
SDK import remains separate from canonical execution and owned-device
execution; `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) explicit cube gradient CPU execution progress (2026-11-23):
heap-backed FP32 `TextureCube::SampleGrad` and `TextureCubeArray::SampleGrad`
now execute through the existing cube projection/sampling runtime. Shared
admission and lowering require default samplers, shape-matched FP32 coordinates/
gradients and scalar/vector results up to the declared texel width (at most
four). Both gradients have three raw-direction components; cube-array
coordinates add a separate element that is never differentiated. Unused
scalar zero/undef/poison offsets and optional shader MinLod clamps are
supported; nonzero/dynamic cube offsets remain rejected. Six supplied
direction derivatives drive existing cube LOD with zero shader bias,
without synthesized derivatives, a fragment-only gate or an LOD-zero
approximation. Existing tangent-plane projection/LOD behavior is unchanged.

Transform tests verify all six derivative operands in runtime order,
separate array elements, clamps, narrowing, reflection, handle cleanup and
idempotence. Missing elements, layer-width gradients and nonzero offsets
stay untouched; admission tests cover every stage and zero/undef/poison
versus nonzero/dynamic offsets. Compiled fragment tests independently vary
all six signed gradient components on all six faces, selecting mips 0/1/2
despite lane-uniform directions and retaining the existing major-axis
projection behavior. Divergent clamps/elements, scalar/vector components,
helpers, partial waves, guards and repeated prepared invocations are checked.
Normal/reference compute tests select divergent mips on all faces and both
array elements. A 13-lane normal/reference/AOT runner fixture covers plain/
clamped cube/array forms, scalar/vector results, divergent gradients/clamps,
faces/elements, partial waves, guards and repeats on one mip; runner image
YAML still prepares only one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 930; full FeMe LIT passes 4,151 with
15 skipped, 10 unsupported and zero failures among 4,176 discovered tests.
Five new tests add five passes. Existing biased/comparison execution,
ordinary DXIL sampling/loading eligibility, SPIR-V gradient handling,
artifact ABI 8 and argument layouts are unchanged. 1D/array and 3D gradient
CPU execution, broader sampling conformance, bound/static descriptor
materialization and owned D3D12 execution remain open. Native SDK import
remains separate from canonical CPU and owned-device execution;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) explicit 1D gradient CPU execution progress (2026-11-23):
heap-backed FP32 `Texture1D::SampleGrad` and `Texture1DArray::SampleGrad`
now execute through the existing plain/array 1D sampling runtime. Shared
admission/lowering requires scalar U for plain 1D or `(U,layer)` for arrays,
scalar dU/dX and dU/dY, constant signed scalar offsets, default samplers and
scalar/vector results up to the declared texel width (at most four).
Optional shader MinLod clamps survive. Array layers remain coordinate-only.
Supplied gradients select LOD in any stage with zero shader bias, without
synthesized derivatives, a fragment-only gate or an LOD-zero approximation.
Ordinary DXIL 1D sampling/loading eligibility remains unchanged.

Transform tests verify scalar derivative/offset forwarding, separate array
layers, clamps, result shaping, reflection, handle cleanup and idempotence.
Vector gradients/offsets and missing array layers stay untouched; admission
tests reject dynamic/undefined/poison offsets in fragment, vertex, compute
and unannotated functions. Compiled fragment tests independently supply
positive dU/dX or negative dU/dY to select mips 0/1/2 despite lane-uniform U,
with divergent layers/clamps, both signed offsets, scalar/vector components,
helpers, partial waves, guards and repeated prepared invocations.
Normal/reference compute tests select divergent supplied-gradient mips and
independent layers/clamps. A five-lane normal/reference/AOT runner fixture
covers plain/clamped 1D/array forms, signed scalar gradients/offsets,
scalar/vector components, divergent layers/clamps, partial waves, guards
and repeats on one mip; runner image YAML still prepares only one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 935 in 62.70 seconds; full FeMe LIT
passes 4,156 with 15 skipped, 10 unsupported and zero failures among
4,181 discovered tests in 149.03 seconds. Five new tests add five passes.
Timings are not controlled speedups. Existing biased/comparison execution,
ordinary DXIL sampling/loading eligibility, SPIR-V gradient handling,
artifact ABI 8 and argument layouts remain unchanged. 3D is the only raised
SampleGrad shape without CPU execution; broader sampling conformance,
bound/static descriptor materialization and owned D3D12 execution remain
open. Native SDK import remains separate from canonical CPU and owned-device
execution; `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) explicit 3D gradient CPU execution progress (2026-11-23):
heap-backed FP32 `Texture3D::SampleGrad` now executes through the existing
volume sampling runtime. Shared admission/lowering requires three-component
U/V/W coordinates, dP/dX and dP/dY, constant signed XYZ offsets, default
samplers and scalar/vector results up to the declared texel width (at most
four). Optional shader MinLod clamps survive. Six supplied spatial
derivatives select LOD in any stage with zero shader bias, without
synthesized derivatives, a fragment-only gate or an LOD-zero approximation.
All seven raised FP32 SampleGrad shapes now have bounded CPU execution.

Transform tests verify all six derivatives in runtime order, signed XYZ
offsets, clamps, result shaping, reflection, handle cleanup and idempotence.
Malformed coordinate/gradient/offset widths and dynamic offsets stay
untouched; admission tests reject dynamic, undefined, poison and partially
undefined offsets in fragment, vertex, compute and unannotated functions.
Compiled fragment tests independently supply positive dP/dX or negative
dP/dY for each U/V/W component to select mips 0/1/2 despite lane-uniform
coordinates, with clamps, signed XYZ offsets, scalar/vector components,
helpers, partial waves, guards and repeated prepared invocations.
Normal/reference compute tests select divergent mips 0/2 using only
negative dW/dY and independently clamp them. A five-lane normal/reference/
AOT runner fixture covers plain/clamped 3D forms, scalar/vector components,
signed XYZ offsets, divergent gradients/clamps, partial waves, guards and
repeats on one mip; runner image YAML still prepares only one mip.
Negative runner tests now reject dynamic W and partially poison XYZ
offsets instead of rejecting the valid 3D shape.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 940 in 26.11 seconds; full FeMe LIT
passes 4,161 with 15 skipped, 10 unsupported and zero failures among
4,186 discovered tests in 83.68 seconds. Five new tests add five passes;
timings are not controlled speedups. Existing biased/comparison execution,
ordinary DXIL sampling/loading eligibility, SPIR-V gradient handling,
artifact ABI 8 and argument layouts remain unchanged. Broader sampling
conformance, bound/static descriptor materialization and owned D3D12
execution remain open. Native SDK import remains separate from canonical
CPU and owned-device execution; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed. No new adapter-matrix or external Vulkan
CTS result is claimed.

W2(a)/W3(b) explicit 1D LOD CPU execution progress (2026-11-23):
heap-backed FP32 `Texture1D::SampleLevel` and `Texture1DArray::SampleLevel`
now execute through the existing plain/array 1D sampling runtime. Shared
admission/lowering requires default samplers, scalar U or `(U,layer)`
coordinates, FP32 LOD, constant signed scalar offsets and scalar/vector
results up to the declared texel width (at most four). Explicit LOD is
preserved in any stage with zero derivatives/bias and no shader MinLod
clamp. Array layers remain separate; existing sampler-owned LOD behavior
is unchanged. Implicit DXIL 1D sampling/loading is not promoted.

Transform tests verify LOD/offset forwarding, layers, result shaping,
reflection, image-only signature growth, handle cleanup and idempotence.
Missing layers, vector/dynamic/poison offsets, comparison samplers,
non-heap handles and out-of-texel-width results stay untouched. Admission
tests reject dynamic/undefined/poison offsets in fragment, vertex, compute
and unannotated functions. The old 1D comparison fixture now preserves
implicit `Sample` rejection instead of rejecting the supported `SampleLevel`.
Compiled fragment tests select explicit mips 0/1/2 despite lane-uniform U,
with independent layers, signed offsets, all four result widths, helpers,
partial waves, guards and repeated prepared invocations. Normal/reference
compute tests select divergent mips and independent layers, including
sampler minimum/maximum LOD clamps. Actual SDK DXC SM6.6 bindless plain/
array shaders execute through normal/reference/AOT paths with signed
offsets, components, divergent layers/LODs, five lanes, guards and repeats
on one mip; runner image YAML still prepares only one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Expanded focused CPU/DXIL/sampling LIT passes 959 in 18.88 seconds,
including existing ordinary image-sampling regressions. Full FeMe LIT
passes 4,167 with 15 skipped, 10 unsupported and zero failures among
4,192 discovered tests in 89.51 seconds. Six new tests add six passes;
timings are not controlled speedups. Other ordinary sampling/loading
shapes, biased/comparison/gradient execution, SPIR-V behavior, artifact
ABI 8 and argument layouts remain unchanged. Native DXC import plus
canonical CPU execution is not owned D3D12 execution. Broader sampling
conformance and bound/static descriptor materialization remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) implicit 1D sampling CPU execution progress (2026-11-23):
heap-backed FP32 `Texture1D::Sample` and `Texture1DArray::Sample` now
execute through existing plain/array 1D helpers in fragment stages. Shared
admission/lowering requires default samplers, scalar U or `(U,layer)`,
constant signed scalar offsets and scalar/vector results up to the declared
texel width (at most four). Real coarse dU/dX and dU/dY drive derivative-based
LOD with zero shader bias and no shader MinLod clamp, not an LOD-zero
approximation. Array layers remain separate and undifferentiated.

Transform tests verify exact U derivative/offset forwarding, separate
layers, narrowing, reflection, image-only signature growth, handle cleanup
and idempotence. Missing layers, dynamic/poison offsets, out-of-texel-width
results and compute calls stay untouched. Admission tests reject dynamic/
undefined/poison offsets and vertex/compute/unannotated calls. Compiled
fragment tests independently vary positive/negative U derivatives on both
screen axes to select mips 0/1/2, with signed offsets, independent layers,
all four result widths, helpers, partial waves, guards and repeated
prepared invocations. Actual SDK DXC plain/array pixel shaders pass import/
raising; real shader-clamped variants stay unraised. Native import remains
separate from canonical CPU and owned-device execution. Normal/reference/
AOT compute admission rejects even valid constant-offset implicit 1D calls.
The earlier explicit-LOD fixture now preserves compute-stage implicit
rejection rather than rejecting the newly supported fragment shape.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 964 in 41.53 seconds; full FeMe LIT
passes 4,172 with 15 skipped, 10 unsupported and zero failures among
4,197 discovered tests in 157.87 seconds. Five new tests add five passes;
timings are not controlled speedups. DXIL 1D loading, other ordinary shapes,
explicit LOD, biased/comparison/gradient execution, SPIR-V behavior,
artifact ABI 8 and argument layouts remain unchanged. Broader sampling
conformance and bound/static descriptor materialization remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) explicit 3D LOD CPU execution progress (2026-11-23):
heap-backed FP32 `Texture3D::SampleLevel` now executes through the existing
volume sampler. Shared admission/lowering requires default samplers,
three-component U/V/W coordinates, FP32 LOD, constant signed XYZ offsets
and scalar/vector results up to the declared texel width (at most four).
Explicit LOD is preserved in any stage with six zero derivatives, zero
shader bias and no shader MinLod clamp. Existing sampler-owned LOD behavior
remains in the runtime. Implicit DXIL 3D sampling/loading is not promoted.

Transform tests verify LOD/XYZ offset forwarding, six zero derivatives,
result shaping, reflection, image-only signature growth, handle cleanup
and idempotence. Missing W coordinates, short/dynamic/partially poison
offsets, comparison samplers, non-heap handles and out-of-texel-width
results stay untouched. Admission tests reject dynamic, whole undefined/
poison and every individually undefined/poison XYZ component in fragment,
vertex, compute and unannotated functions. The old 3D bias fixture now
retains implicit `Sample` rejection instead of rejecting valid `SampleLevel`.
Compiled fragment tests select mips 0/1/2 despite lane-uniform coordinates,
with signed XYZ offsets, all four result widths, helpers, partial waves,
guards and repeated prepared invocations. Normal/reference compute tests
select divergent mips with sampler minimum/maximum LOD clamps. Actual SDK
DXC SM6.6 bindless 3D shaders execute through normal/reference/AOT paths
with signed XYZ offsets, components, divergent coordinates/LODs, five
lanes, guards and repeats on one mip; runner image YAML still prepares
only one mip.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 970 in 34.64 seconds; full FeMe LIT
passes 4,178 with 15 skipped, 10 unsupported and zero failures among
4,203 discovered tests in 261.65 seconds. Six new tests add six passes;
timings are not controlled speedups. Existing 1D execution, other ordinary
shapes, biased/comparison/gradient execution, SPIR-V behavior, artifact
ABI 8 and argument layouts remain unchanged. Native SDK import plus
canonical CPU execution is not owned D3D12 execution. Broader sampling
conformance and bound/static descriptor materialization remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) implicit 3D sampling CPU execution progress (2026-11-23):
heap-backed FP32 `Texture3D::Sample` now executes in fragment stages
through the existing volume sampler. Shared admission/lowering requires
default samplers, three-component U/V/W coordinates, constant signed XYZ
offsets and scalar/vector results up to the declared texel width (at most
four). All six real coarse spatial derivatives reach the helper with
zero shader bias, derivative-driven LOD and no shader MinLod clamp; this
is not an LOD-zero approximation. Sampler-owned LOD behavior is unchanged.

Transform tests verify exact derivative/offset forwarding, result shaping,
reflection, image-only signature growth, handle cleanup and idempotence.
Missing W, short/dynamic/partially poison offsets, comparison samplers,
non-heap handles and out-of-texel-width results stay untouched. Admission
rejects dynamic, whole undefined/poison and every individually undefined/
poison XYZ component, plus compute, vertex and unannotated calls. Earlier
3D bias/level fixtures retain non-fragment implicit rejection.

Compiled fragment tests independently vary positive/negative U/V/W
derivatives on both screen axes to select mips 0/1/2, with signed XYZ
offsets, all four result widths, helper-only lanes, wave sizes 4/8,
one/three quads, partial final waves, output guards, masks and repeated
prepared invocations. Native SDK DXC pixel shaders pass import/raising;
real shader-clamped variants remain unraised. This import evidence is
distinct from canonical CPU execution; bound/static descriptors are not
materialized. Normal/reference/AOT compute admission rejects even valid
constant-offset implicit 3D calls.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 975 in 67.96 seconds; full FeMe LIT
passes 4,183 with 15 skipped, 10 unsupported and zero failures among
4,208 discovered tests in 297.78 seconds. Five new tests add five passes;
timings are not controlled speedups. Non-fragment implicit 3D sampling,
real shader MinLod clamps and 3D loading remain unsupported. Existing 1D
execution, explicit LOD, other ordinary shapes, biased/comparison/gradient
execution, SPIR-V behavior, artifact ABI 8 and argument layouts remain
unchanged. Broader sampling conformance and owned D3D12 execution remain
open; `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) 3D texel-load CPU execution progress (2026-11-24):
heap-backed FP32 `Texture3D::Load` now executes in any stage through the
existing volume-load helper. Shared admission/lowering requires
three-component i32 XYZ coordinates, an i32 mip, constant signed XYZ
offsets and scalar/vector results up to the declared texel width (at most
four). Plain wrapping integer adds preserve offsets without `nsw`/`nuw`;
the explicit mip is forwarded with sample zero, no sampler and no stage
derivatives. Native DXIL's all-undefined omitted 3D offset is normalized
to zero while raising; partially undefined offsets remain unsupported,
as do whole undefined/poison offsets in already-canonical calls.

The shared volume-load runtime now checks all three per-mip extents,
not base X/Y extents, before fetching. Negative/out-of-range coordinates
and invalid mips read zero, preventing higher-mip coordinates from
aliasing adjacent rows/slices. This correction also applies to existing
SPIR-V users of the helper; SPIR-V lowering is unchanged.

Transforms verify XYZ offset arithmetic, explicit mip, sample/mask,
narrowing, reflection, image-only signature growth, handle cleanup and
idempotence without derivatives. Missing Z, short offsets, non-i32 mips,
integer texels, non-heap handles and out-of-texel-width results stay
unlowered. Admission tests reject dynamic, whole undefined/poison and
every individually undefined/poison XYZ offset component in fragment,
vertex, compute and unannotated functions. Runtime tests check each
mip's lower/upper XYZ bounds, invalid mips and a false mask.

Compiled normal/reference compute tests distinguish mips 0/1/2, XYZ and
components with all four result widths, signed offsets, bounds, invalid
mips, wave sizes 4/8, five lanes, guards and repeated prepared dispatches.
Fragment tests verify divergent mips, every bounds axis, helpers, partial
waves, masks, guards and repeats. Actual SDK DXC SM6.6 bindless shaders
execute through normal/reference/AOT paths with signed offsets, components,
divergent coordinates, invalid mips, five lanes, guards and repeats on one
mip; runner YAML still prepares one mip. Dynamic-offset admission rejects
in all three paths. Native import plus canonical CPU execution is not
owned D3D12 execution or bound/static descriptor materialization.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 982 in 46.12 seconds; full FeMe LIT
passes 4,191 with 15 skipped, 10 unsupported and zero failures among
4,216 discovered tests in 136.87 seconds. Eight new tests add eight passes;
timings are not controlled speedups. Integer 3D loads, non-fragment implicit
3D sampling and real shader MinLod clamps on ordinary `Sample` remain
unsupported. Other loading/sampling, artifact ABI 8 and argument layouts
are unchanged. Broader conformance, bound/static descriptors and owned
D3D12 execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) integer 3D texel-load CPU execution progress (2026-11-24):
heap-backed signed/unsigned i32 `Texture3D::Load` now executes in any stage
through the existing integer volume-load helper. The shared matcher
requires three-component i32 XYZ coordinates, an i32 mip, constant signed
XYZ offsets and scalar/vector results up to the declared texel width
(one through four), with matching result/texel scalar types. Shared
wrapping coordinate adds and result narrowing preserve exact integer bits
without FP32 conversions, samplers or stage derivatives. Native DXIL's
omitted-offset normalization remains unchanged.

The integer runtime now checks all three per-mip extents and invalid mips
before fetching, matching the FP32 load helper. Negative/out-of-range
coordinates and invalid mips read zero, preventing higher-mip X/Y aliasing.
Existing SPIR-V integer users share this runtime bounds correction;
SPIR-V lowering is unchanged.

Transforms verify integer offset arithmetic, explicit mip/mask, narrowing,
reflection, image-only signature growth, handle cleanup and idempotence.
Mixed float/integer results, too-wide results, non-32-bit texels, non-heap
handles and dynamic/undefined/poison offsets stay unsupported. The older
FP32 fixture now retains i64 texel rejection instead of rejecting valid
i32 loads. Admission tests check dynamic, whole undefined/poison and every
individually undefined/poison XYZ offset component in fragment, vertex,
compute and unannotated functions for both FP32 and i32 loads.

Runtime tests verify exact signed/unsigned component bits, lower/upper
per-mip XYZ bounds, invalid mips and a false mask. Compiled normal/reference
compute tests distinguish mips 0/1/2, XYZ and components with all four result
widths, signed offsets, bounds, invalid mips, wave sizes 4/8, five lanes,
guards and repeated prepared dispatches. High-bit/negative values and
adjacent non-FP32-exact integers test exact-bit preservation. Fragment tests
add divergent mips, integer outputs, helpers, partial waves, masks, guards
and repeats. Actual SDK DXC SM6.6 `Texture3D<int4>`/`Texture3D<uint4>` bindless
shaders execute through normal/reference/AOT paths with signed offsets,
exact components, divergent coordinates, invalid mips, five lanes, guards
and repeats on one mip; runner YAML still prepares one mip. Dynamic-offset
admission rejects in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 987 in 34.39 seconds; full FeMe LIT
passes 4,197 with 15 skipped, 10 unsupported and zero failures among
4,222 discovered tests in 105.68 seconds. Six new tests add six passes;
timings are not controlled speedups. Existing FP32 loads, sampling, other
dimensions, artifact ABI 8 and argument layouts are unchanged. Non-32-bit
3D loads, non-fragment implicit 3D sampling and real shader MinLod clamps
on ordinary `Sample` remain unsupported. Native import plus canonical CPU
execution is not owned D3D12 execution. Broader conformance, bound/static
descriptors and owned D3D12 execution remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) FP32 1D/array texel-load CPU execution progress (2026-11-24):
heap-backed `Texture1D::Load` and `Texture1DArray::Load` now execute in any
stage through the existing FP32 1D helpers. Shared admission/lowering
requires scalar i32 X or paired `(X,layer)` coordinates, an i32 mip,
constant signed scalar spatial offsets and scalar/vector FP32 results up
to the declared texel width (one through four). Offsets use wrapping
integer adds on X only; layers remain separate. Loads need no sampler or
derivatives. Native omitted undefined/poison spatial offsets raise to zero;
canonical dynamic/undefined/poison offsets remain rejected.

The shared FP32 1D/array runtime now checks per-mip width and invalid mips
before fetching, rather than allowing higher-mip X to alias another
subresource. Array layers are checked independently and are not mip-scaled;
invalid accesses return zero. Existing SPIR-V FP32 loads share this runtime
bounds correction; SPIR-V lowering is unchanged.

Transform tests cover coordinate/offset forwarding, separate layers,
result narrowing, reflection, image-only signature growth, handle cleanup
and idempotence. Malformed coordinates/offset shapes, integer texels,
too-wide results, non-heap handles and dynamic/undefined/poison offsets
remain unsupported. Admission tests check supported and rejected offsets
in fragment, vertex, compute and unannotated functions. Runtime tests
cover per-mip widths, layers, invalid mips and false masks.

Compiled normal/reference compute tests distinguish mips 0/1/2, layers,
X and components with all four result widths, positive/negative offsets,
bounds, invalid mips, wave sizes 4/8, five lanes, guards and repeated
prepared dispatches. Fragment tests cover divergent mips/layers,
invalid coordinates/layers/mips, helper masks, one/three quads, partial
waves, guards and repeats. Actual SDK DXC SM6.6 bindless plain/array
shaders execute through normal/reference/AOT paths with offsets, omitted
offsets, components, invalid mips, five lanes, guards and repeats on one
mip; runner YAML still prepares one mip. Dynamic-offset admission rejects
in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling LIT passes 994 in 23.51 seconds; full FeMe LIT
passes 4,205 with 15 skipped, 10 unsupported and zero failures among
4,230 discovered tests in 77.10 seconds. Eight new tests add eight passes;
timings are not controlled speedups. Integer 1D/array loads, non-32-bit
3D loads, non-fragment implicit sampling and real shader MinLod clamps on
ordinary `Sample` remain unsupported. Existing 3D loads, sampling,
artifact ABI 8 and argument layouts are unchanged. Native import plus
canonical CPU execution is not owned D3D12 execution. Broader conformance,
bound/static descriptors and owned D3D12 execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) integer 1D/array texel-load CPU execution progress (2026-11-24):
heap-backed signed/unsigned i32 `Texture1D::Load` and
`Texture1DArray::Load` now execute in any stage through the existing
integer 1D helpers. Shared admission/lowering retains scalar i32 X or
paired `(X,layer)` coordinates, an i32 mip and constant signed scalar
spatial offsets. Result and declared texel scalar types must match, with
scalar/vector widths one through four and no result wider than the texel.
Wrapping adds offset only X; layers stay separate. Integer helpers and
shared narrowing preserve exact bits without FP32 conversions, samplers
or derivatives. Native omitted-offset raising is unchanged.

The shared integer runtime now checks per-mip width and invalid mips,
matching the FP32 helpers. Layers remain independently bounded, not
mip-scaled; invalid accesses read zero instead of aliasing another
subresource. Existing SPIR-V integer users share this runtime bounds
correction; their lowering is unchanged.

Transform tests verify integer offset arithmetic, explicit mip/mask,
narrowing, reflection, image-only signature growth, cleanup and
idempotence. Mixed scalar types, non-32-bit texels, too-wide results,
non-heap handles and dynamic/undefined/poison offsets remain rejected.
The existing admission unit now checks both scalar types in fragment,
vertex, compute and unannotated functions. Runtime tests verify exact
signed/unsigned component bits, per-mip X and layer bounds, invalid mips
and false masks.

Compiled normal/reference compute tests distinguish mips 0/1/2, layers,
X and components, all result widths, signed offsets, bounds, invalid
mips, wave sizes 4/8, five lanes, guards and repeated prepared dispatches.
High-bit/negative values and adjacent non-FP32-exact integers test exact
bits. Fragment tests add integer outputs, divergent mips/layers,
invalid accesses, helpers, partial waves, masks, guards and repeats.
Actual SDK DXC SM6.6 plain/array `int4`/`uint4` bindless shaders execute
through normal/reference/AOT paths with signed/omitted offsets, exact
components, invalid mips, five lanes, guards and repeats on one mip;
runner YAML still prepares one mip. Dynamic-offset admission rejects in
all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,308 in 50.32 seconds;
full FeMe LIT passes 4,211 with 15 skipped, 10 unsupported and zero
failures among 4,236 discovered tests in 83.02 seconds. Six new tests add
six passes; timings are not controlled speedups. Existing FP32 loads,
3D loads, sampling, artifact ABI 8 and argument layouts are unchanged.
Non-32-bit 1D/array/3D loads, non-fragment implicit 1D/3D sampling and real shader
MinLod clamps on ordinary `Sample` remain unsupported. Native import plus
canonical CPU execution is not owned D3D12 execution. Broader conformance,
bound/static descriptors and owned D3D12 execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) FP32 2D/array texel-load CPU execution progress (2026-11-24):
the existing heap-backed `Texture2D::Load`/`Texture2DArray::Load` path now
uses shared admission/lowering with constant signed XY offsets and
scalar/vector FP32 results up to the declared texel width (one through
four). Paired `(X,Y)` or three-component `(X,Y,layer)` i32 coordinates
and an i32 mip are required. Wrapping integer adds affect only X/Y;
layers remain separate. Calls use the existing FP32 helpers with sample
zero, without samplers or derivatives, in any stage.

The old zero-offset-only fallback is removed from both lowering and the
image-access scan. Malformed coordinate types, padded three-component
array offsets, integer/non-FP32 texels, too-wide results, non-heap handles
and dynamic/undefined/poison or partially undefined offsets stay rejected.
The legacy array unit fixture now uses two spatial offset components,
not an offset for the layer. Native omitted undefined/poison XY offsets
raise to zero; partial offsets are preserved and remain unsupported by
CPU admission. This normalization applies to native DXIL only.

The shared FP32 2D/array runtime now checks both per-mip spatial extents
and invalid mips before fetching. Layers remain independently bounded,
not mip-scaled; invalid accesses read zero instead of aliasing another
row/subresource at higher mips. Existing SPIR-V FP32 users share this
runtime bounds correction; SPIR-V lowering is unchanged.

Transforms verify offset arithmetic, explicit mip/sample/mask, narrowing,
reflection, image-only signature growth, handle cleanup and idempotence.
Admission tests check valid and dynamic/undefined/poison offsets,
including each XY component, in fragment, vertex, compute and
unannotated functions. Runtime tests cover rectangular per-mip extents,
layers, invalid mips and false masks.

Compiled normal/reference compute tests distinguish rectangular mips
0/1/2, X/Y, layers and components with all four result widths, signed
offsets, bounds, invalid mips, wave sizes 4/8, five lanes, guards and
repeated prepared dispatches. Fragment tests add divergent mips/layers,
each spatial bounds axis, invalid layers/mips, helpers, partial waves,
masks, guards and repeats. Actual SDK DXC SM6.6 plain/array bindless
shaders execute through normal/reference/AOT paths with signed/omitted
XY offsets, components, invalid mips, five lanes, guards and repeats on
one mip; runner YAML still prepares one mip. Dynamic-offset admission
rejects in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,316 in 46.95 seconds;
full FeMe LIT passes 4,219 with 15 skipped, 10 unsupported and zero
failures among 4,244 discovered tests in 85.88 seconds. Eight new tests
add eight passes; timings are not controlled speedups. Integer 2D/array
and multisampled DXIL loads remain outside this milestone. Existing
1D/3D loads, sampling, artifact ABI 8 and argument layouts are unchanged.
Native import plus canonical CPU execution is not owned D3D12 execution.
Broader conformance, bound/static descriptors and owned D3D12 execution
remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) integer 2D/array texel-load CPU execution progress (2026-11-24):
heap-backed signed/unsigned i32 `Texture2D::Load` and
`Texture2DArray::Load` now execute in any stage through the existing
integer helpers. Shared admission/lowering retains paired `(X,Y)` or
three-component `(X,Y,layer)` i32 coordinates, an i32 mip and constant
signed XY offsets. Matching result/texel scalar types, scalar/vector
widths one through four and shared narrowing preserve exact bits without
FP32 conversions. Wrapping adds affect only X/Y; layers stay separate.
Calls pass sample zero without samplers or derivatives. Native
omitted-offset raising is unchanged.

The integer runtime now checks both per-mip spatial extents and invalid
mips, matching the FP32 helpers. Independent layer bounds are not
mip-scaled; invalid accesses return zero instead of aliasing another
row/subresource. Existing SPIR-V integer users share this runtime bounds
correction; SPIR-V lowering is unchanged.

Transforms verify integer offsets, explicit mip/sample/mask, narrowing,
reflection, image-only signature growth, cleanup and idempotence.
Mixed scalar types, non-32-bit texels, too-wide results, non-heap handles
and dynamic/undefined/poison or partial offsets remain rejected. The
existing admission unit now checks FP32/i32 and each undefined/poison XY
component in fragment, vertex, compute and unannotated functions.
Runtime tests verify exact signed/unsigned components, rectangular
per-mip X/Y bounds, layers, invalid mips and false masks.

Compiled normal/reference compute tests distinguish rectangular mips
0/1/2, X/Y, layers and components with all result widths, signed offsets,
bounds, invalid mips, wave sizes 4/8, five lanes, guards and repeats.
High-bit/negative values and adjacent non-FP32-exact integers test exact
bits. Fragment array tests add integer outputs, divergent mips/layers,
each lower/upper XY/layer/mip bound, helpers, partial waves, masks, guards
and repeats. Actual SDK DXC SM6.6 plain/array `int4`/`uint4` bindless
shaders execute through normal/reference/AOT paths with signed/omitted
offsets, exact components, invalid mips, five lanes, guards and repeats
on one mip; runner YAML still prepares one mip. Dynamic-offset admission
rejects in all three paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,322 in 40.45 seconds;
full FeMe LIT passes 4,225 with 15 skipped, 10 unsupported and zero
failures among 4,250 discovered tests in 87.71 seconds. Six new tests add
six passes; timings are not controlled speedups. Existing FP32 loads,
1D/3D loads, sampling, artifact ABI 8 and argument layouts are unchanged.
Non-32-bit texels and multisampled DXIL loads remain outside this
milestone. Native import plus canonical CPU execution is not owned D3D12
execution. Broader conformance, bound/static descriptors and owned D3D12
execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) FP32 multisample texel-load CPU execution progress (2026-11-24):
heap-backed `Texture2DMS::Load` and `Texture2DMSArray::Load` now execute
in any stage. Native opcode 66 raising distinguishes `dx.MSTexture`
from `dx.Texture`: the wire mip slot becomes the explicit i32 sample
index of `llvm.dx.resource.load.ms`, not a mip. Plain `(X,Y)` and array
`(X,Y,layer)` coordinates remain integer; offsets contain only X/Y.
Native omitted undefined/poison spatial offsets normalize to zero;
partial offsets stay partial and fail CPU admission. Status-field or
whole-aggregate result uses remain unraised without emitting a duplicate
load. Integer native loads also raise, but integer MS CPU execution is
still unsupported.

Shared admission/lowering requires heap-backed FP32 texels and matching
scalar/vector results up to the declared width (one through four),
shape-matched i32 coordinates, an i32 sample and constant signed XY
offsets. Wrapping adds affect only X/Y; layers and samples remain separate.
Existing FP32 2D/array helpers receive mip zero and the live sample index,
without samplers or derivatives. MS sampling remains rejected.
The FP32 runtime now rejects samples outside the descriptor's sample count,
including negative indices represented as unsigned values, before they can
alias another texel/row/layer. Existing mip/spatial/layer bounds and masks
remain enforced. SPIR-V FP32 loads share this runtime correction;
SPIR-V lowering is unchanged.

Transforms verify operand forwarding, narrowing, reflection, image-only
signature growth, cleanup and idempotence. Every-stage admission checks
dynamic, whole undefined/poison and individually undefined/poison XY
offsets. Runtime tests distinguish samples/components and rectangular
X/Y/layer bounds with sample counts 1/2/4, invalid samples/mips and masks.
Compiled normal/reference compute tests distinguish all four samples,
X/Y/layers/components and result widths, signed offsets, bounds, waves
4/8, five lanes, guards and repeats. Fragment array tests cover divergent
samples/layers, each lower/upper X/Y/layer/sample bound, helper masks,
one/three quads, partial waves, guards and repeats.
Actual SDK DXC SM6.6 plain/array FP32 shaders pass native import/raising
and AOT compilation; integer shaders raise and explicitly fail CPU
admission. Native MS execution through runner YAML is not claimed:
the runner still rejects MS image preparation. Dynamic-offset admission
rejects through normal/reference/AOT paths.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,330 in 36.64 seconds;
full FeMe LIT passes 4,233 with 15 skipped, 10 unsupported and zero
failures among 4,258 discovered tests in 78.46 seconds. Eight new tests
add eight passes; timings are not controlled speedups. Single-sample
loads, sampling, artifact ABI 8 and argument layouts are unchanged.
Integer MS CPU loads, runner MS preparation, broader conformance,
bound/static descriptors and owned D3D12 execution remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) integer multisample texel-load CPU execution progress (2026-11-24):
heap-backed signed/unsigned i32 `Texture2DMS::Load` and
`Texture2DMSArray::Load` now execute in any stage. Shared admission
retains paired `(X,Y)` or three-component `(X,Y,layer)` i32 coordinates,
an i32 sample and constant signed XY offsets. Matching result/texel
scalar types and scalar/vector widths one through four use the existing
integer helpers and shared narrowing without FP32 conversions. Wrapping
adds affect only X/Y; layers and samples remain separate. Helpers receive
mip zero and the live sample without samplers or derivatives.
Native opcode 66 raising and omitted-offset normalization are unchanged.

Integer runtime sample bounds now match FP32, preventing negative/upper
sample indices from aliasing another texel/row/layer. Existing spatial,
layer, mip and mask checks remain enforced. SPIR-V integer users share
this runtime correction; SPIR-V lowering is unchanged.
Transforms verify integer offsets, mip/sample/mask forwarding, narrowing,
reflection, image-only signature growth, cleanup and idempotence.
Mixed scalar types, non-32-bit texels, too-wide results, non-heap handles
and dynamic/undefined/poison or partial offsets remain rejected.
Every-stage admission checks FP32/i32 loads and each individually
undefined/poison XY offset component. Dynamic integer offsets fail
normal/reference/AOT admission.

Runtime tests preserve exact signed/unsigned components with sample
counts 1/2/4, rectangular spatial/layer bounds, invalid samples/mips and
false masks. Compiled normal/reference compute tests distinguish all
four samples, X/Y/layers/components and result widths, signed offsets,
bounds, waves 4/8, five lanes, guards and repeats. High-bit/negative and
adjacent non-FP32-exact integers verify bit preservation. Fragment array
tests add integer outputs, divergent samples/layers, each lower/upper
X/Y/layer/sample bound, helper masks, one/three quads, partial waves,
guards and repeats. Actual SDK DXC SM6.6 plain/array `int4`/`uint4`
shaders pass native import/raising and AOT compilation. Native MS
execution through runner YAML is not claimed: MS image preparation
remains rejected.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes.
Focused CPU/DXIL/sampling plus runtime LIT passes 1,335 in 44.00 seconds;
full FeMe LIT passes 4,238 with 15 skipped, 10 unsupported and zero
failures among 4,263 discovered tests in 85.76 seconds. Five new tests
add five passes; timings are not controlled speedups. Existing FP32 MS
loads, single-sample loads, sampling, artifact ABI 8 and argument layouts
are unchanged. Non-32-bit texels, MS sampling, runner MS preparation,
broader conformance, bound/static descriptors and owned D3D12 execution
remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.
No new adapter-matrix or external Vulkan CTS result is claimed.

W2(a)/W3(b) runner multisample preparation and native execution progress
(2026-11-24): `feme-run` heap YAML now accepts `dimension: 2d-ms` and
`2d-ms-array` with a positive `sample-count` (default 1). Non-MS
dimensions still require count 1. MS extents must have nonzero X/Y and
no depth component; MS arrays require positive physical `array-layers`.
The shared `ImageEntry` schema applies to both `images` and
`image-bindings`, without adding owned D3D12 descriptor materialization.

The runner extends its existing checked one-mip layout path:
`RowPitch = Width * ElementSize * SampleCount`, `SlicePitch =
RowPitch * Height`, with layers outside the slice and each texel's
samples contiguous. `SampleStride` is the format element size for
multiple samples, otherwise zero. Row/slice/layer overflow and host
allocation limits are diagnosed before allocation. Zero-fill, word-data
copying, single-sample defaults and descriptor lifetimes across repeated
dispatches are unchanged. Counts are CPU descriptor inputs, not a D3D12
MSAA-quality/support advertisement.

Canonical runner tests exercise counts 1/2/8, last-row/layer addressing,
zero-filled unspecified sample data, lower/upper sample bounds, waves
4/8, ten lanes, guards and repeats in normal/reference/object modes.
Validation tests reject count zero, non-MS count greater than 1, empty/
depth MS extents, zero/non-array layer misuse, row/slice/layer overflow
and host allocation limits, including the image-binding schema and
object mode. The old MS-dimension rejection fixture now retains unknown
dimension rejection.

Actual SDK DXC SM6.6 plain/array `float4`/`int4`/`uint4` MS shaders now
execute through normal/reference/AOT-object paths, not merely compile.
The four-sample fixture distinguishes samples 0/1/2/3, rows, layers and
components, with signed/omitted XY offsets, negative/upper samples,
negative/upper layers, waves 4/8, seven lanes, guards and repeats.
Integer outputs preserve high-bit/negative and non-FP32-exact values.
Native import/raising checks remain in the same fixture.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2 feme-run` build
passes, with the existing `X8_D24_UNORM` switch warning. Focused all
`feme-run` plus CPU runtime LIT passes 414, marks 4 unsupported and has
zero failures in 38.03 seconds. Two new fixtures add two passes; the
existing native fixture now also executes. This is targeted validation,
not a new full-suite, adapter-matrix or external Vulkan CTS result.
Mip-chain YAML, non-32-bit DXIL texels, MS sampling, broader conformance,
bound/static D3D12 descriptors and owned D3D12 execution remain open.
Artifact ABI 8 and argument layouts are unchanged;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) runner mip-chain preparation and native load execution progress
(2026-11-24): `images`/`image-bindings` now accept `mip-levels`, default 1,
in the CPU descriptor range [1, 32]. MS dimensions still require one mip.
Chains require nonzero extents; each spatial extent halves per level,
clamped to one. Array/cube physical layers remain fixed, while 3D depth
halves. These are CPU storage inputs, not D3D12 mip-count/format support.

The runner retains checked layout construction, following the shared
image geometry's mip-major order: each mip contains all physical
layers/depth slices, then rows, texels, samples and format components.
Every row/slice/layer multiplication and cumulative mip offset is checked
before allocation; host allocation limits are rejected. Per-image layout
vectors and backing buffers remain owned across prepared/repeated
dispatches. Single-mip defaults, including legacy zero-sized non-MS
images, zero-fill and word-data copying are unchanged. The shared image
layout helper is not used because its arithmetic is currently unchecked.

Canonical normal/reference/AOT-object tests distinguish three rectangular,
non-power-of-two mips for 1D/2D plain/array and 3D images, fixed array
layers, shrinking depth, invalid mip/depth bounds, mip 31 versus 32,
zero-filled trailing data, waves 4/8, five lanes, guards and repeats.
Cube/array gradient tests distinguish mip-major faces, the second cube
and a linear half-mip blend with divergent MinLod clamps. Image-binding
preparation is checked separately without claiming bound-image execution.
Invalid YAML tests reject zero/33 mip counts, MS mip chains, zero chain
extents, subresource/cumulative overflow and host limits in normal,
reference and object paths.

Actual SDK DXC SM6.6 FP32/SINT/UINT 2D/plain-array load fixtures now also
execute two real mips through normal/reference/AOT-object paths with
signed offsets, distinct layers/components, lower/upper mip bounds,
waves 4/8, five lanes, guards and repeats. Integer results preserve
high-bit/negative and non-FP32-exact values. Original one-mip fixture
coverage is retained. Native 1D/3D multi-mip execution is not newly claimed.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2 feme-run` build
passes with the existing `X8_D24_UNORM` switch warning. Focused all
runner plus CPU runtime LIT passes 417, marks 4 unsupported and has zero
failures in 53.06 seconds. Three new fixtures add three passes. This is
targeted validation, not a new full-suite, adapter-matrix or external
Vulkan CTS result. No lowering/runtime or artifact ABI 8/argument-layout
change is made. Non-32-bit DXIL texels, MS sampling, broader conformance,
bound/static D3D12 descriptors and owned D3D12 execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) native 1D/array and 3D multi-mip load execution evidence
(2026-11-24): the existing SDK DXC SM6.6 FP32/SINT/UINT fixtures now also
execute three real mips through normal/reference/AOT-object paths.
This supersedes the preceding milestone's native 1D/3D evidence boundary;
no compiler, runtime, runner schema or artifact ABI change was needed.

The 1D fixture uses widths 5/2/1, retaining two independent array layers
at every mip. Signed scalar offsets select first/last texels and distinct
components. Negative/upper mips, upper X and negative/upper array layers
read zero. The 3D fixture uses rectangular extents 4x2x2, 2x1x1 and 1x1x1,
with signed XYZ offsets selecting first/last texels and components.
Per-mip upper X/Y/Z and negative/upper mips read zero rather than fetching
another row, slice or mip. Signed/unsigned results preserve high-bit/
negative and adjacent non-FP32-exact integers without floating conversion.

All six added DXC variants pass native import/raising with operand checks,
normal execution at waves 4/8, reference execution and ARM64 AOT-object
execution, each repeated twice. Five lanes exercise partial waves; guard
words remain intact. Original single-mip import/normal/reference/AOT
coverage is retained in all four fixtures.

Focused LIT passes all four changed fixtures with zero failures in
4.01 seconds. These are expanded existing tests, not new discovered
tests. No C++/runtime implementation changed, so no new build or broader
suite run was needed; no full-suite, adapter-matrix or external Vulkan
CTS result is claimed. Non-32-bit DXIL texels, MS sampling, broader
conformance, bound/static D3D12 descriptors and owned D3D12 execution
remain open. Artifact ABI 8 and argument layouts are unchanged;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) FP32 2D/array explicit-LOD sampling progress (2026-11-24):
heap-backed `Texture2D::SampleLevel` and `Texture2DArray::SampleLevel`
now use the shared checked FP32 sampling path in any stage, replacing
their old zero-offset-only fallback. Default samplers, paired `(U,V)`
or three-component `(U,V,layer)` FP32 coordinates, FP32 LOD, constant
signed XY offsets and scalar/vector results up to the declared texel
width (one through four) are supported. Layers remain separate from
spatial offsets.

The existing 2D/array helpers receive the live explicit LOD with
`UseExplicitLod=true`, four zero derivatives, zero bias and no shader
MinLod clamp. Sampler-owned LOD limits remain in the shared runtime.
Admission, lowering and signature-growth matching agree: malformed
coordinates, padded offsets, dynamic/undefined/poison or partial
offsets, non-heap handles, comparison samplers, non-FP32 texels and
too-wide results are rejected, including through the old fallback.
Native omitted XY offsets still normalize to zero during DXIL raising.
Implicit 2D and cube sampling eligibility/lowering remain unchanged.

Transforms verify signed offsets, live LOD/explicit flag, zero
derivatives/bias, separate layers, widths one through four, reflection,
cleanup and idempotence. Every-stage admission checks valid offsets
and each undefined/poison XY component. Compiled fragment array tests
vary mips/layers/coordinates with all result widths, signed offsets,
helper-only lanes, one/three quads, waves 4/8, guards, masks and repeats.
Actual SDK DXC SM6.6 2D/plain-array shaders execute through normal/
reference/AOT-object paths with three rectangular mips, signed/omitted
offsets, distinct rows/layers/components, fractional LOD blends at
0.5/1.5, negative/upper LOD, sampler min/max clamps, waves 4/8, five
lanes, guards and repeat 2. Invalid canonical XY offsets explicitly
fail normal/reference/AOT admission.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build of
affected tools and CPU units passes with the existing runner
`X8_D24_UNORM` warning. Focused CPU transforms/CPU units/runner/runtime
LIT passes 1,630 with 4 unsupported and zero failures in 77.38 seconds.
Three new fixtures and two unit tests add five passes. This is targeted
validation, not a new full-suite, adapter-matrix or external Vulkan CTS
result. Runtime/SPIR-V lowering, artifact ABI 8 and argument layouts are
unchanged. Broader sampling conformance, bound/static D3D12 descriptors
and owned D3D12 execution remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) native 1D/array and 3D multi-mip explicit-LOD sampling
progress (2026-11-24): the existing SDK DXC SM6.6 FP32 `SampleLevel`
fixtures now execute three real mips, in addition to their original
single-mip regressions. 1D/plain-array widths 5/2/1 retain two fixed
layers; rectangular 3D extents 4x2x2, 2x1x1 and 1x1x1 shrink depth.
Distinct spatial/component values, constant signed scalar/XYZ offsets
and omitted offsets distinguish each level and array layer.

Five lanes select LOD -1, 0.5, 1, 1.5 and 3: negative/upper image clamps
and exact half-mip blends are checked alongside sampler MinLod=MaxLod=1.
New outputs store FP32 bits with `asuint`, not truncating numeric casts,
so the expected blend values are checked exactly. Both variants pass
native import/raising, normal waves 4/8, reference and ARM64 AOT-object
execution, with output guards and repeat 2. Original one-mip execution
remains and also gains import/raising checks.

Focused LIT passes both expanded fixtures with zero failures in
11.91 seconds. These are expanded existing tests, not new discovered
tests. No compiler/runtime implementation changed, so no new build or
broader/full-suite run was needed. This is native CPU execution evidence,
not owned D3D12 execution, D3D12 mip/format support, an adapter-matrix or
external Vulkan CTS result. Broader sampling conformance, MS sampling,
bound/static D3D12 descriptors and owned-device execution remain open.
Artifact ABI 8 and argument layouts are unchanged; `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) FP32 cube/array explicit-LOD sampling progress (2026-11-24):
heap-backed `TextureCube::SampleLevel` and `TextureCubeArray::SampleLevel`
now use the shared checked sampling path in any stage. Default samplers,
three-component directions or four-component direction/array-element
coordinates, FP32 LOD and scalar/vector results up to the declared FP32
texel width (one through four) are supported. Cubes have no spatial
offset: the canonical unused scalar i32 placeholder may be zero, undef
or poison, matching existing cube bias/gradient conventions.

The cube helpers receive live LOD with `UseExplicitLod=true`, six zero
direction derivatives, zero bias and no shader MinLod clamp. Array
elements remain separate. Admission, lowering and signature-growth
matching agree; all `SampleLevel` calls now avoid the legacy fallback,
which retains only implicit 2D/cube sampling. Malformed coordinates,
padded/nonzero/dynamic offsets, comparison samplers, non-heap handles,
non-FP32 texels and too-wide results reject consistently. Other sampling
and runtime/SPIR-V lowering are unchanged.

Transforms verify LOD/explicit flag, zero derivatives/bias, result widths,
layer forwarding, reflection, cleanup and idempotence, including negative
fallback checks. Every-stage admission checks all supported placeholders
and nonzero/dynamic rejection. Compiled fragment tests distinguish all
six faces, two array elements, three mips, spatial/component values and
widths one through four with helper-only lanes, waves 4/8, one/three
quads, output masks, guards and repeated invocations. Actual SDK DXC
SM6.6 cube/plain-array shaders execute two real mips through normal waves
4/8, reference and ARM64 AOT-object paths, with exact FP32-bit half-mip
blends, negative/upper LOD, sampler MinLod=MaxLod=1, all faces/elements,
thirteen lanes, guards and repeat 2. Invalid padded canonical offsets
explicitly fail normal/reference/AOT admission.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes. Relevant CPU transforms/units, runner and runtime
LIT passes 1,635 with 4 unsupported and zero failures in 76.36 seconds;
three new fixtures and two units add five passes. This completes bounded
shared FP32 explicit-LOD sampling for the seven ordinary raised texture
shapes, not broader sampling conformance or owned-device execution. No
new full-suite, adapter-matrix or external Vulkan CTS result is claimed.
Bound/static D3D12 descriptors, MS sampling and owned-device execution
remain open. Artifact ABI 8 and argument layouts are unchanged;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) native FP32 2D/array and 3D explicit-gradient sampling
progress (2026-11-24): actual SDK DXC SM6.6 heap-backed `SampleGrad`
and shader-clamped `SampleGrad` now execute through normal/reference/
ARM64 AOT-object paths against three real mips. This extends native
execution evidence beyond the existing seven-shape pixel-shader
import/raising fixture and canonical compiled-stage tests.

Rectangular 2D/plain-array extents 4x2, 2x1 and 1x1 retain two fixed
array layers; 3D extents 4x2x2, 2x1x1 and 1x1x1 shrink depth. Live
U/dX and negative V/dY gradients select mips 0/1/2; the 3D variant
also isolates W/dX. Shader MinLod floors 0.5/1.5 produce half-mip blends
checked as exact FP32 bits, not truncating integer casts. Independent
plain-gradient samples use sampler MinLod=MaxLod=1. Signed/omitted XY/
XYZ offsets, distinct texels/components and alternating array layers
are preserved. Import/raising checks verify plain/clamped intrinsics
and offset/clamp forwarding. Both fixtures execute with normal waves
4/8, reference and ARM64 AOT-object paths, five lanes, guards and repeat 2.

Focused gradient LIT passes six tests with zero failures in 19.23 seconds.
Two new native fixtures add two discovered tests; existing import and
canonical execution regressions remain. No compiler/runtime implementation
changed, so no new build or broader/full-suite run was needed. Existing
implicit sampling, artifact ABI 8 and argument layouts are unchanged.
This is native CPU execution evidence, not owned D3D12 execution, an
adapter-matrix or external Vulkan CTS result. Native 1D/cube gradient
execution is not added here. Broader sampling conformance, MS sampling,
bound/static D3D12 descriptors and owned-device execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) native FP32 1D/array and cube/array explicit-gradient sampling
progress (2026-11-24): actual SDK DXC SM6.6 heap-backed plain/shader-clamped
`SampleGrad` now executes three real mips through normal waves 4/8,
reference and ARM64 AOT-object paths. Together with the preceding spatial
fixtures, native gradient execution evidence spans all seven ordinary
raised texture shapes.

1D/plain-array widths 4/2/1 retain two fixed layers. Scalar U/dX and
negative U/dY distinguish mips 0/1/2, with signed/omitted scalar offsets
and distinct RGBA components. Scalar FP32 cube/plain-array texels use
square face extents 4x4, 2x2 and 1x1 with six/twelve physical faces.
Face-local tangent gradients on both screen axes distinguish mips
0/1/2 across all six faces and both array elements. Scaling directions
and gradients together by one/two preserves the projected footprint,
checking raw-major-axis handling rather than an LOD-zero approximation.

Shader MinLod floors 0.5/1.5 check exact FP32-bit half-mip blends;
independent plain-gradient samples check sampler MinLod=MaxLod=1.
Native import/raising checks scalar/shape-matched gradients/results
and clamp/offset forwarding, preserving unused scalar cube offsets.
Five/thirteen lanes, output guards and repeat 2 are covered.

Focused gradient LIT passes twelve tests with zero failures in 21.35
seconds. Two new native fixtures add two tests; retained native spatial,
import, canonical and transform regressions pass. No compiler/runtime
implementation changed, so no rebuild or broader/full-suite run was
needed. Implicit sampling, artifact ABI 8 and argument layouts are
unchanged. This is bounded native CPU execution evidence, not external
Vulkan CTS, adapter-matrix or owned D3D12 execution. Broader conformance,
MS sampling, bound/static D3D12 descriptors and owned-device execution
remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) native FP32/SINT/UINT 2D/array three-mip texel-load progress
(2026-11-24): the existing SDK DXC SM6.6 heap-backed `Load` fixtures now
also execute rectangular non-power-of-two extents 5x3, 2x1 and 1x1,
retaining two fixed array layers. Signed XY offsets select first/last
texels; omitted offsets remain zero. Five lanes distinguish mips
-1/0/1/2/3, separate layers and RGBA components.

Twelve output words per lane check valid plain/array texels, negative/
upper mips and each independent lower/upper X/Y/layer bound. Invalid
accesses read zero instead of aliasing the next row/layer/subresource.
New FP32 data includes negative quarter-valued components, stored with
`asuint` for exact-bit checks rather than numeric casts. SINT/UINT data
checks high-bit/negative and adjacent non-FP32-exact integers without
float conversions. Output uses the existing scalar raw-store path;
no wider raw-store admission is added.

All three variants pass native import/raising, normal waves 4/8,
reference and ARM64 AOT-object execution, with 248-byte guarded output,
five lanes and repeat 2. Original one- and two-mip execution regressions
remain; the two-mip variants also gain import/raising checks.
Focused LIT passes both expanded fixtures with zero failures in 5.74
seconds. No new discovered tests, compiler/runtime implementation,
rebuild or broader/full-suite run is claimed.

Implicit sampling, artifact ABI 8 and argument layouts are unchanged.
This is bounded native CPU execution evidence, not D3D12 mip/format
support, external Vulkan CTS, an adapter-matrix or owned-device result.
Bound/static D3D12 descriptors, broader conformance and owned-device
execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) packed raw/structured DXIL store progress (2026-11-24):
opcode 140 `RawBufferStore` and legacy opcode 69 `BufferStore` now raise
contiguous low-order i32/FP32 write masks 3/7/15 into two/three/four-
component `llvm.dx.resource.store.rawbuffer` calls. Scalar mask-1 behavior
is preserved. Empty, sparse, dynamic and oversized masks, packed
non-32-bit types and mismatched active component types remain unraised,
without emitting partial vector construction or duplicate writes.
Raw unused coordinates normalize to poison; structured element indices
and intra-element byte offsets remain separate.

The existing CPU vector helpers already implement these writes. Raising
retains one packed operation, not scalar stores that could partially
commit an out-of-bounds vector. CPU lowering preserves vector width,
zero-extends raw byte addresses and computes structured stride/index/
sub-offsets without changing the runtime, SPIR-V path or ABI.

Portable raising and CPU tests check component order, both encodings,
malformed-call preservation, cleanup and repeated-pass idempotence.
Actual SDK DXC SM6.6 heap-backed and SM6.0 bound compute shaders execute
`Store2`/`Store3`/`Store4` and structured uint4/float3 field writes through
normal waves 4/8, reference and ARM64 AOT-object paths. Five lanes,
divergent masks, exact high-bit/non-FP32-exact integer and negative/
fractional FP32 values, per-width/per-record guards and two explicitly
checked repeats pass. Three-component stores write exactly 12 bytes;
partially out-of-bounds packed writes and large byte addresses leave all
words unchanged. Native metadata checks distinguish reconstructed
structs from legacy stride placeholders. Legacy AOT uses an explicit
physical heap, not newly enabled object-mode binding materialization.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes; changed-line clang-format is clean. Relevant
DXIL/CPU transforms, CPU units, runner and runtime LIT pass 1,711 with
4 unsupported and zero failures in 70.85 seconds. Three new fixtures add
three tests; retained scalar/legacy regressions pass. This is bounded
native CPU execution, not full-suite, external Vulkan CTS, adapter-matrix
or owned D3D12 evidence. Loads/status handling, image/sampling behavior,
runtime/SPIR-V implementation, artifact ABI 8 and argument layouts are
unchanged. Bound/static D3D12 descriptors, broader conformance and
owned-device execution remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) packed raw/structured DXIL load progress (2026-11-24):
opcode 139 `RawBufferLoad` now raises contiguous masks 1/3/7/15;
legacy opcode 68 `BufferLoad` infers width only from a complete leading
run of consumed result components. Packed widths two/three/four admit
i32/FP32, preserving scalar type support. Modern explicit widths remain
intact even when only component zero is consumed. Sparse/isolated-later
legacy uses, invalid masks, packed non-32-bit/mixed types, insufficient
return fields, status/aggregate uses and unused results remain unraised
without partial mutation or duplicate reads.

Existing result-replacement and CPU vector helpers preserve one packed
load, raw unused-coordinate poison, byte-address zero-extension, structured
strides/sub-offsets and full-width bounds. Portable raising/CPU regressions
check both encodings, all FP32 widths, reordered/duplicate extracts,
modern partial uses, scalar i64 preservation, malformed calls and
repeated-pass cleanup/idempotence.

Actual SDK DXC SM6.6 heap and SM6.0 bound compute shaders execute
`Load2`/`Load3`/`Load4` and structured uint4/float3 fields through normal
waves 4/8, reference and ARM64 AOT-object paths. High-bit/non-FP32-exact
integer and negative/fractional FP32 bits, five lanes, divergent uses,
input/record/output guards and two explicitly checked repeats pass.
A 784-byte output checks every word; last-valid two/three/four-component
reads succeed, while partly out-of-bounds vectors and large unsigned byte
addresses return all zero. A separate tail descriptor keeps differently
sized legacy source loads from coalescing at the same address; general
legacy partial/coalesced-width semantics are not established. Legacy AOT
uses an explicit physical heap, not object-mode binding YAML.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes 25 steps; changed-line clang-format is clean.
Relevant DXIL/CPU transforms, CPU units, runner and runtime LIT pass
1,714 with 4 unsupported and zero failures in 74.71 seconds; three new
fixtures add three tests. This is native CPU evidence, not full-suite,
external CTS, adapter-matrix or owned D3D12 execution. Stores, status
handling, images/sampling, runtime/SPIR-V implementation, artifact ABI 8
and argument layouts are unchanged. Broader conformance, bound/static
D3D12 descriptors and owned-device execution remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W3(b) native packed FP32 structured-buffer breadth (2026-11-24):
the new [`packed-structured-float.test`](../test/Tools/feme-run/HLSL/packed-structured-float.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound float2/float3/float4
field loads and stores through normal waves 4/8, reference and ARM64
AOT-object paths. Native import/raising checks all three FP32 vector
widths for both reads and writes, reconstructed modern field layouts,
legacy stride placeholders, 12/16/20-byte strides and field offset 4.
Legacy loads consume complete leading-component runs; AOT supplies an
explicit physical heap, not object-mode binding YAML.

Four complete input records precede a fifth missing its last component.
The last complete record reads correctly; the partly present vector,
upper index 5 and negative-bit-pattern index 0xffffffff read all zero.
Packed writes to those partial/invalid records leave every input word
unchanged. Valid outputs retain every record guard and trailing guard,
including the 12-byte float3 write. Five lanes, divergent float2/float3
copies and fifteen output records per width are checked twice per mode.
All 732 output bytes and all input words are compared exactly.

Copies perform no FP32 arithmetic: negative zero, positive/negative
subnormals, infinities, positive/negative quiet-NaN payloads, adjacent
nonidentical values near one and negative/fractional values retain their
bits across native packed FP32 loads and stores. This is bounded copy
evidence, not a general floating-point arithmetic/conformance claim.

Focused native/raising/CPU packed-buffer LIT passes eight tests with zero
failures in 3.56 seconds; one new fixture adds one test. No compiler or
runtime implementation changed, so no rebuild or broader/full-suite run
was needed. Raw-load admission, legacy partial/coalesced-width limits,
status handling, image/sampling behavior, runtime/SPIR-V code, artifact
ABI 8 and argument layouts remain unchanged. This is native CPU evidence,
not external CTS, an adapter-matrix or owned D3D12 execution. Bound/static
D3D12 descriptors and broader conformance remain open; `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W2(b) native raw/structured i32 buffer atomics (2026-11-24):
the new [`native-buffer-atomics.test`](../test/Tools/feme-run/HLSL/native-buffer-atomics.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound resource atomics through
normal waves 4/8, reference and ARM64 AOT-object paths. Opcode 78 raising
is checked for add, and, or, xor, signed/unsigned min/max and exchange;
opcode 79 raises successful/failed compare-exchange. Existing
`llvm.dx.resource.getpointer` plus monotonic `atomicrmw`/`cmpxchg` and
CPU atomic helpers are reused. Native handle checks retain reconstructed
modern layouts, legacy placeholders, structured stride 12 and field
sub-offsets 4/8. Legacy AOT uses a physical heap, not object binding YAML.

Five lanes each initialize and own their two state words on every repeat.
Exact high-bit/non-FP32-exact old values, signed/unsigned extrema,
UINT_MAX + 1 wrap to zero, successful/failed comparisons and even-lane
increments are checked independently of lane scheduling. Inactive odd
lanes keep the old-value sentinel and leave UINT_MAX unchanged. Upper/
negative-bit-pattern raw addresses and structured indices return zero
for add/compare-exchange without changing valid state or guards.
All words of two guarded 64-byte state buffers and a guarded 744-byte
old-value output are checked in two repeats per mode.

Focused native, retained Clang resource-atomic, DXIL raising and CPU
atomic LIT passes fourteen tests with zero failures in 2.55 seconds;
one new fixture adds one test. No compiler/runtime implementation changed,
so no rebuild or broader/full-suite run was needed. This proves bounded
native i32 buffer atomic execution, not cross-lane/host-thread contention,
memory-order/barrier conformance, typed/image/int64 atomic breadth,
external CTS, an adapter-matrix or owned D3D12. Descriptor materialization,
legacy partial/coalesced-load limits, status handling, images/sampling,
runtime/SPIR-V code, ABI 8 and argument layouts are unchanged.
Bound/static D3D12 descriptors and broader conformance remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W2(b) native R32_SINT/R32_UINT typed-buffer atomics (2026-11-24):
the new [`native-typed-buffer-atomics.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-atomics.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound typed resource atomics
through normal waves 4/8, reference and ARM64 AOT-object paths. All nine
opcode-78 operations are checked across the signed/unsigned descriptors,
along with opcode-79 compare-exchange success/failure. Native raising
preserves signedness in modern scalar handles and legacy atomic-only
four-component fallback handles; existing typed CPU helpers use R32
descriptor formats and element indices, not raw byte offsets.

Five lanes initialize their own signed/unsigned elements using atomic
exchange on every repeat. Exact old values, high-bit/non-FP32-exact
integers, signed/unsigned extrema, UINT_MAX + 1 wraparound and divergent
increments pass independently of scheduling order. Upper index 7 and
negative-bit-pattern index 0xffffffff return zero for add/compare-exchange
on both formats without modifying valid state. Every word of two guarded
28-byte state buffers and a guarded 464-byte old-value output is checked
twice per mode. Legacy AOT supplies a physical heap, not object binding
YAML.

The initial ordinary-store initialization exposed a separate open gap:
SDK DXC SM6.6 emits mask-15 broadcast scalar typed stores, but the typed
store raiser requires its mask width to match the scalar handle width.
Those calls remain explicitly unraised. Atomic exchange initialization
keeps this fixture scoped to atomics; native scalar typed-store admission
and general typed-load/store breadth are not claimed.

Focused native/Clang resource-atomic, DXIL raising and CPU atomic LIT
passes sixteen tests with zero failures in 2.98 seconds; one fixture adds
one test. No implementation changed, so no rebuild or broader/full-suite
run was needed. This is native R32 i32 atomic evidence, not contention,
memory-order/barrier conformance, other-format/image/int64 atomic breadth,
external CTS, an adapter-matrix or owned D3D12. Descriptor materialization,
legacy width inference, raw/structured behavior, status, images/sampling,
runtime/SPIR-V code, ABI 8 and argument layouts remain unchanged.
Bound/static D3D12 descriptors and broader conformance remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W2(b) full-mask typed-buffer store admission (2026-11-24):
opcode 69 mask-15 i32/FP32 stores through one/two/three-component typed
handles now retain all four payload channels in a canonical vector store.
This closes the SM6.6 scalar-store gap found by the typed-atomic probe.
The declared handle width and signedness stay intact. Narrowing to a
scalar store would be incorrect: existing scalar helpers fill other
channels with 0/0/1, while the bound descriptor can expose RGBA32 and
native DXC broadcasts the scalar into all four channels. Existing vector
helpers preserve the wire payload and let the bound format choose its
physical texel size. Matching-width stores keep their existing behavior.

All active operand types are checked before constructing IR. Empty,
sparse, dynamic and oversized masks, nonmatching partial masks, mixed
active types and non-32-bit full-mask promotion remain unraised without
partial construction or duplicate writes. Portable raising/CPU tests
check scalar and shorter-vector handles, nonbroadcast component order,
four-channel helper selection, element-index zero-extension, rejected
calls, cleanup and idempotence. The real DirectX forward/raise round-trip
also preserves a scalar handle carrying a four-channel FP32 payload.

The new [`native-scalar-typed-stores.test`](../test/Tools/feme-run/HLSL/native-scalar-typed-stores.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound scalar SINT/UINT/FP32
assignments against both R32 and RGBA32 descriptors: six format cases
pass normal waves 4/8, reference and ARM64 AOT-object paths. All four
broadcast channels are checked, not only R32 results. Exact signed/high-
bit and adjacent non-FP32-exact integers, negative zero, subnormal,
quiet-NaN payload and negative fractional/infinity bits, divergent stores,
upper/negative-bit-pattern indices, complete texel guards and two repeats
pass. Legacy AOT uses explicit physical heaps, not object binding YAML.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes 25 steps; changed-line clang-format is clean.
Relevant DXIL/CPU transforms, CPU units, runner and runtime LIT pass
1,720 with 4 unsupported and zero failures in 87.34 seconds; three new
fixtures add three tests. This is bounded native CPU store evidence,
not general partial-mask/other-format/non-32-bit typed closure, a full-
suite, external CTS, adapter-matrix or owned D3D12 result. Loads/status,
atomics, raw/structured behavior, runtime/SPIR-V code, ABI 8 and argument
layouts remain unchanged. Bound/static D3D12 descriptors and broader
conformance remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W2(b) native four-component typed-buffer loads (2026-11-24):
the new [`native-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-loads.test)
executes actual SDK DXC SM6.6 heap and SM6.0 bound `Buffer`/`RWBuffer`
SINT/UINT/FP32 loads through existing opcode-68 raising and vector CPU
helpers. Six R32/RGBA32 formats are exercised as both SRV and UAV views
in normal waves 4/8, reference and ARM64 AOT-object modes. Native raising
checks four-component handle types, signedness and read-only/read-write
classification, with no remaining buffer-load/raw-store calls.

Distinct SRV/UAV inputs at the same logical registers establish namespace
separation. AOT explicitly supplies physical heaps in bound normalization's
space/register/namespace order, interleaving SRVs and UAVs here. RGBA32
inputs have a prefix texel, three complete texels and an incomplete final
texel missing W. All four components of that incomplete CPU view read
zero; upper and negative-bit-pattern indices likewise return all zero.
R32 vector loads instead supply G/B zero and numeric alpha one for valid
elements, distinguishing format defaults from invalid-load results.
Complete texels preserve signed/high-bit and adjacent non-FP32-exact
integers, negative zero, subnormals, infinities and quiet-NaN payloads
without FP32 arithmetic. Five lanes exercise the last complete element,
partial/upper bounds and divergent load/store use. All six input views,
the guarded 584-byte output, inactive-store sentinels and both repeats
are compared exactly: 1,040 bytes per wide case and 680 per narrow case.

Focused native typed loads/stores/atomics, Clang typed-buffer execution,
buffer namespace/kind, DXIL resource raising/round-trip and CPU typed
lowering/normalization LIT pass thirteen tests with zero failures in
4.81 seconds. One fixture adds one test; no implementation changes or
rebuild were needed. No broader/full-suite, external CTS, adapter-matrix,
scalar/shorter-vector or other-format/non-32-bit load closure is claimed.
Partial-texel results establish the shared CPU bounds policy, not owned
D3D12 view construction or conformance. Store admission, status, atomics,
raw/structured behavior, descriptor materialization, runtime/SPIR-V code,
ABI 8 and argument layouts remain unchanged. Bound/static D3D12
descriptors and broader conformance remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W2(b) native scalar/two-component typed-buffer loads (2026-11-24):
the new [`native-narrow-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-narrow-typed-buffer-loads.test)
extends the preceding four-component evidence to actual SDK DXC SM6.6
heap and SM6.0 bound scalar R32 and two-component RG32 SINT/UINT/FP32
SRV/UAV loads. Shader widths match the physical formats. Modern resource
properties and legacy result uses both reconstruct scalar or vector-two
handles with preserved signedness and access class, rather than relying
on a vector-four fallback. Existing scalar/vector-two CPU helpers execute
normal waves 4/8, reference and ARM64 AOT-object paths.

Distinct SRV/UAV inputs at identical logical registers prove namespace
separation. Explicit physical heaps follow space/register/namespace order
for legacy AOT. Five lanes read three complete elements after a prefix
guard, then partial/upper indices. RG32 inputs end with an element missing
Y: both loaded components read zero, not a successful X plus zero Y.
Upper and negative-bit-pattern indices return zero at both widths.
Signed/high-bit and adjacent non-FP32-exact integers, negative zero,
subnormal, positive/negative infinity and quiet-NaN payloads survive
without FP32 arithmetic. Divergent signed UAV copies retain sentinel
values. Every input/output word, prefix/suffix guard and both repeats
pass: 248 bytes per scalar case, 512 bytes per two-component case.

Focused native typed loads/stores/atomics, Clang typed-buffer execution,
buffer namespace/kind, DXIL resource raising/round-trip, CPU typed
lowering/normalization and scalar/vector-two SPIR-V texel-buffer lowering
LIT pass sixteen tests with zero failures in 5.02 seconds. One fixture
adds one test; no implementation changes or rebuild were needed. This
establishes narrow native CPU load/bounds evidence, not three-component,
other-format/non-32-bit typed closure, a broader/full-suite, external CTS,
adapter-matrix or owned D3D12 view construction/conformance result.
Store admission, status, atomics, raw/structured behavior, descriptor
materialization, runtime/SPIR-V code, ABI 8 and argument layouts are
unchanged. Bound/static D3D12 descriptors and broader conformance remain
open; `CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W2(b) three-component typed-load lowering (2026-11-24):
`ResourceLoweringPass` now routes three-component i32/FP32 typed loads
through the existing format-aware vector-four helpers, then selects XYZ.
Previously it emitted calls to nonexistent `v3` typed-load helpers.
Physical descriptor formats still determine texel stride and bounds;
widening the runtime result does not force a 16-byte physical access.
The existing image-result narrowing helper is shared with this buffer
path, preserving image behavior without another helper or runtime ABI.
Raw three-component loads and non-32-bit lowering keep their existing
paths; stores, raising, status and handle widths are unchanged.

The new portable
[`resource-lowering-v3-typed-loads.ll`](../test/Transforms/CPU/resource-lowering-v3-typed-loads.ll)
first reproduced the missing-helper path and now checks FP32, signed/
unsigned i32 handles, vector-four helper selection, ordered XYZ shuffles,
element-index zero-extension (including 0xffffffff), cleanup and
idempotence. Raw vector-three and half-vector-three controls retain their
previous lowering; this adds no non-32-bit runtime support.

The new [`native-float3-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-float3-typed-buffer-loads.test)
executes SDK DXC SM6.6 heap and SM6.0 bound FP32 `Buffer<float3>`/
`RWBuffer<float3>` on RGB32 and RGBA32 descriptors, in normal waves 4/8,
reference and ARM64 AOT modes. Native raising retains three-component
handles and SRV/UAV classes. Distinct data at identical logical registers
proves namespace separation; legacy AOT supplies physical heaps.
RGB32 uses a real 12-byte stride; complete RGBA32 texels discard distinct
W values, while a final texel missing W reads all zero even though XYZ
would fit. An incomplete RGB32 texel missing Z likewise reads all zero.
Upper/negative-bit-pattern indices, valid-end loads, divergence, negative
zero, signed subnormals, infinities, quiet-NaN payloads and adjacent FP32
bits pass without arithmetic. Every input word, texel/output guard,
inactive-store sentinel and both repeats are checked: 264 bytes per RGB
case, 304 per RGBA case, including the guarded 152-byte output.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` affected-tool/
CPU-unit build passes 25 steps. Nine focused tests pass in 7.91 seconds;
the resource-lowering/CPU-unit regression selection, including those
tests and raw/non-32-bit controls, passes 244 with zero failures in 31.12
seconds. Two fixtures add two tests. This is portable i32/FP32 lowering
and native FP32 CPU evidence, not native three-component integer,
RGB32-integer/other-format/non-32-bit closure, a broader/full-suite,
external CTS, adapter-matrix or owned D3D12 view/conformance result.
Descriptor materialization, runtime/SPIR-V code, ABI 8 and argument
layouts are unchanged. Bound/static D3D12 descriptors and broader
conformance remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

W2(a)/W2(b) native three-component integer typed loads (2026-11-24):
the new [`native-int3-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-int3-typed-buffer-loads.test)
executes SDK DXC SM6.6 heap and SM6.0 bound `int3`/`uint3` SRV/UAV
loads on RGBA32_SINT/RGBA32_UINT descriptors in normal waves 4/8,
reference and ARM64 AOT-object modes. Modern properties and legacy result
uses retain three-component handles, signedness and access class. Existing
vector-four integer helpers and XYZ selection now have native execution
evidence, not only the preceding portable i32 lowering tests.

Distinct SRV/UAV data at identical logical registers proves namespace
separation; legacy AOT uses space/register/namespace-ordered physical
heaps. Five lanes cover three complete elements after a prefix texel,
a final texel missing W, upper indices and divergent signed UAV copies.
Complete texels discard distinct W values while preserving XYZ order.
The missing-W texel reads all zero even though XYZ fits. Negative-bit-
pattern index 0xffffffff returns zero from all four views. Signed/high-bit,
signed/unsigned extrema and adjacent non-FP32-exact integers survive
without floating conversion. Every word of four 76-byte input views and
the guarded 296-byte output passes twice per mode: 600 compared bytes,
including prefix/texel/output guards and inactive-store sentinels.

Focused native typed loads/stores/atomics, Clang typed-buffer execution,
buffer namespace/kind, DXIL resource raising/round-trip, CPU typed
lowering/normalization and scalar/vector-two SPIR-V texel-buffer lowering
LIT pass nineteen tests with zero failures in 6.19 seconds. One fixture
adds one test without implementation changes or a rebuild. This closes
the preceding native three-component integer evidence gap on RGBA32,
not RGB32-integer decoding, other-format/non-32-bit typed closure,
a broader/full-suite, external CTS, adapter-matrix or owned D3D12
view/conformance result. Raising/lowering policy, stores, status, atomics,
raw/structured behavior, descriptor materialization, runtime/SPIR-V code,
ABI 8 and argument layouts remain unchanged. Bound/static D3D12
descriptors and broader conformance remain open; `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(b) overflow-safe typed/raw/structured bounds checks (2026-11-30).**

The shared CPU runtime's `femeRTCheckAccess` computed `Offset + AccessSize`
and compared the sum against `SizeInBytes`. A sufficiently large `Offset`
(as can reach the helper from an execution-time element index multiplied
by an element size) can wrap `uint64_t` addition, producing a small sum
that spuriously passes bounds checking even though the real access falls
far outside the descriptor's storage. The comparison is rewritten as
`AccessSize <= Size && Offset <= Size - AccessSize`, which cannot overflow
for any `uint64_t` inputs. Typed loads/stores/atomic-address computation
separately formed `ByteOffset = ElementIndex * ElemSize` before calling the
byte-range check, so that multiplication could itself wrap before the
(now-safe) range comparison ran. A new `femeRTCheckTypedAccess` helper
validates typed accesses in element units against an element count derived
from `SizeInBytes / ElemSize`, so a wrapped byte offset cannot alias a
valid texel; every typed load/store/atomic-address helper now calls it
instead of recomputing the byte-range check directly.

No C ABI field, artifact version, stock KMD contract or public capability
changed; this closes an unconditional-overflow correctness gap present
across every already-claimed typed/raw/structured format, not new format
coverage. `BufferWrappedScalarAccesses`, `TypedBufferWrappedVectorAccesses`,
and `TypedBufferWrappedFloatAndPackedAccesses` add focused runtime
regression coverage: raw/structured/typed loads, stores and atomics driven
with indices and byte offsets chosen to wrap the old 64-bit arithmetic
(e.g. `UINT64_MAX`, `UINT64_MAX / ElemSize + 1`) across all exercised typed
formats (`R32_UINT`, `R32G32B32A32_UINT`, `R32_FLOAT`, `R32G32_FLOAT`,
`R32G32B32A32_FLOAT`, `R32G32_UINT`, `R8_UINT`, `R16_UINT`), confirming the
guard rejects every wrapped access (zero reads, no-op stores, access-guard
callback not invoked) while a genuinely in-range final element still reads,
writes and atomically updates correctly.

Focused `FeMeRuntimeCPUTests` (348/348, including the three new cases)
passes in ~125s. Targeted-line `clang-format --style=file` reports no
changes on either modified file. `git diff --check` is clean. A full
`check-feme`/native/reference sweep was not re-run this session; the change
is scoped to bounds-check arithmetic shared by already-tested helpers and
is covered directly by the new unit tests. No vendor implementation
copying, push, or system-state/driver change occurred.

W2 remains open. This is a correctness fix, not new sub-milestone closure;
the W2(a)-(d) remaining-work lists are unchanged by it. Next: pick up one
of the previously recorded next steps (native MSAA allocation/view
sample-aware contracts, remaining plane/format/sampling/counter/root/
visibility/volatility/public acceptance, or resource/state/query/queue/
removal/residency/shared/reserved/DRED acceptance). The isolated stock
ARM64 maximum-stride WARP JIT reference defect remains a separately
blocked, unrelated issue.

**W2(a)/W2(b) RGB32 integer read decoding (2026-11-24).**

The shared CPU runtime now recognizes `R32G32B32_UINT` and
`R32G32B32_SINT` as 12-byte texels and copies their three integer words
without floating conversion, supplying alpha one. Existing typed scalar/
vector-two/vector-four loads and integer image loads reuse this decoder.
Typed dimensions count only complete texels; null descriptors remain
unbound. The integer RGB component mask also preserves fixed alpha one
for transparent-black border expansion.

The existing
[`native-int3-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-int3-typed-buffer-loads.test)
now executes RGB32 alongside RGBA32 SINT/UINT with SDK DXC SM6.6 heap
and SM6.0 bound SRV/UAV shaders, normal waves 4/8, reference and ARM64
AOT. Three-component handles still use vector-four helpers/XYZ selection.
Exact signed/high/non-FP32-exact bits, real 12-byte RGB stride, discarded
RGBA W, namespace separation, valid-end loads, divergence, every input/
output word, guards and two repeats pass. Missing RGB Z/RGBA W and upper/
negative indices return all zero: 520 RGB or 600 RGBA compared bytes per
case, including a guarded 296-byte output.

Five new runtime cases cover both integer formats: typed narrow/wide
reads, masked/partial/invalid accesses without dereferencing an unreadable
pointer, complete-element/inactive/unbound dimensions, shared integer
image loads, fixed-alpha borders and unsupported typed-store no-ops.
The affected ARM64 build passes 24 steps; the corrected dimensions fixture
passes a two-step unit rebuild. All 76 selected typed/dimensions/border/
integer-image-load units pass in 16.89 seconds. Nineteen focused native
typed-resource, namespace, raising/round-trip and lowering LIT pass in
12.67 seconds, with zero failures. The existing native fixture is extended,
not a new LIT test.

This closes the read-side RGB32 integer gap only. No RGB32 integer stores
or Vulkan advertisements are added. Raising/lowering policy, SPIR-V code,
status, atomics, raw/structured behavior, descriptor materialization,
ABI 8 and argument layouts remain unchanged. No broader/full-suite,
external CTS, adapter-matrix or owned D3D12/conformance result is claimed.
Bound/static descriptors and broader format support remain open;
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native RGB32 four-component load defaults (2026-11-24).**

The existing
[`native-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-loads.test)
now executes SDK DXC SM6.6 heap and SM6.0 bound `int4`/`uint4`/
`float4` SRV/UAV loads on RGB32 SINT/UINT/FP32, alongside its R32/
RGBA32 controls. Eight added execution cases cover normal waves 4/8,
reference and ARM64 AOT, each repeated twice. Modern/legacy raising
retains four-component handles and signedness/access class.

RGB32 uses a real 12-byte stride, not the shader result's 16-byte width.
Valid loads preserve exact RGB bits and supply numeric alpha one
(integer 1, FP32 bits 1065353216). Missing-Z texels and upper/negative
index 0xffffffff return all four components zero, including alpha.
Signed/high/non-FP32-exact integers, negative zero, subnormal, positive/
negative infinity and signed quiet-NaN payloads survive without arithmetic.
Distinct SRV/UAV data at identical logical registers proves namespace
separation; legacy AOT uses space/register/namespace-ordered physical
heaps. Valid-end accesses, divergence, every input/output word, guards,
inactive-store sentinels and both repeats pass: six 56-byte input views
plus the guarded 584-byte output, exactly 920 compared bytes per case.

Nineteen focused native typed-resource, namespace, raising/round-trip and
typed/scalar/vector-two lowering LIT pass with zero failures in 6.36
seconds. One existing fixture gains RGB layouts and execution checks,
not a new LIT test. No implementation changes or rebuild were needed.
This validates native RGB32 four-component defaults/bounds after the
preceding shared integer decoder change, not new stores/advertisements,
general format or non-32-bit closure, a broader/full-suite, external CTS,
adapter-matrix or owned D3D12/conformance result. Raising/lowering policy,
runtime/SPIR-V code, status, atomics, raw/structured behavior, descriptor
materialization, ABI 8 and argument layouts remain unchanged.
Bound/static descriptors remain open; `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native narrow RGB32 typed loads (2026-11-24).**

The existing
[`native-narrow-typed-buffer-loads.test`](../test/Tools/feme-run/HLSL/native-narrow-typed-buffer-loads.test)
now executes SDK DXC SM6.6 heap and SM6.0 bound scalar/vector-two
SINT/UINT/FP32 SRV/UAV loads on wider RGB32 descriptors, alongside
matched R32/RG32 controls. Sixteen added execution cases cover both
widths and encodings in normal waves 4/8, reference and ARM64 AOT,
each repeated twice. Modern properties/legacy result uses still recover
narrow handles, signedness and access class.

Both narrow widths retain RGB32's physical 12-byte stride and require
a complete texel. A final texel containing R/G but missing Z returns
zero even though every requested component fits. Valid loads select R
or RG without copying distinct Z values; upper indices and negative-bit-
pattern index 0xffffffff return zero. Exact signed/high/non-FP32-exact
integers, negative zero, subnormal, infinities and signed quiet-NaN
payloads survive without arithmetic. Namespace separation, valid-end
loads, divergent signed UAV copies, every input/output word, guards,
inactive-store sentinels and both repeats pass. Legacy AOT uses physical
space/register/namespace-ordered heaps.

Shared RGB layouts compare six 56-byte input views and a guarded
296-byte raw output, exactly 632 bytes per case at either width. Scalar
execution also checks its entire 37-word trailing sentinel region remains
42; vector-two execution checks the complete output. Nineteen focused
native typed-resource, namespace, raising/round-trip and typed/scalar/
vector-two lowering LIT pass with zero failures in 8.12 seconds.
One existing fixture gains RGB layouts/checks, not a new LIT test;
no implementation changes or rebuild were needed.

This adds native narrow RGB32 read/bounds evidence, not new stores,
Vulkan advertisements, general/non-32-bit format closure, a broader/
full-suite, external CTS, adapter-matrix or owned D3D12/conformance result.
Raising/lowering policy, runtime/SPIR-V code, status, atomics, raw/
structured behavior, descriptor materialization, ABI 8 and argument layouts
remain unchanged. Bound/static descriptors remain open; `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native typed-buffer dimensions (2026-11-24).**

Portable regressions reproduced two missing links: opcode-72
`GetDimensions` only raised texture handles, and CPU buffer lowering
did not recognize canonical typed-buffer dimension queries. The raiser
now maps a typed-buffer query's field-zero element count to
`llvm.dx.resource.getdimensions.x`, with unused/zero mip operands only.
Other fields, mixed supported/unsupported extracts, aggregate uses,
meaningful mips and raw/structured DXIL queries remain unraised. CPU
buffer lowering accepts the scalar typed query and reuses the existing
`feme.cpu.resource.getdimensions.typed.i32` helper, without an element
index, new runtime entry point or argument ABI.

New portable
[`dxil-raise-typed-getdimensions.ll`](../test/Transforms/DXIL/dxil-raise-typed-getdimensions.ll)
and
[`resource-lowering-typed-getdimensions.ll`](../test/Transforms/CPU/resource-lowering-typed-getdimensions.ll)
check scalar FP32, signed three-component UAV and unsigned four-component
handles, descriptor indices, shared-handle query/load lowering, rejection
controls and idempotence. Unsupported raw/xy CPU queries retain the
original function ABI. Existing texture and SPIR-V dimension controls pass.

The new
[`native-typed-buffer-dimensions.test`](../test/Tools/feme-run/HLSL/native-typed-buffer-dimensions.test)
executes SDK DXC SM6.6 heap and SM6.0 bound SINT/UINT/FP32 SRV/UAV
queries in normal waves 4/8, reference and ARM64 AOT. Sixteen execution
cases each repeat twice. RGB32 views sized 32/40/56/20/8/68 bytes
return 2/3/4/1/0/5 complete 12-byte texels; mixed R32/RG32/RGBA32
controls return 8/5/3/5/1/4 from the same bytes and four-component shader
handles. A too-short bound view returns zero, not a fractional element.
Different counts at overlapping SRV/UAV registers prove namespace
separation; legacy AOT uses space/register/namespace-ordered physical
heaps. Divergent queries preserve sentinels. Every input/output word,
guard and both repeats pass: 224 input bytes plus a guarded 128-byte
output, exactly 352 compared bytes per case.

The affected assertions-enabled, PCH-disabled, sccache ARM64 `-j2`
build passes 31 steps. Twenty-five focused native typed-resource,
namespace, raising/round-trip, CPU/SPIR-V lowering and texture-dimension
LIT pass with zero failures in 7.43 seconds. Five existing typed-dimension
runtime units pass in 1.264 seconds, including complete-element counts,
inactive/unbound resources and unreadable-pointer bounds/metadata checks.
Three fixtures add three tests. Changed-line formatting is applied.

This adds typed-buffer dimension raising/CPU lowering and native metadata
evidence only. Runtime/SPIR-V code, loads/stores/status/atomics policy,
format advertisements, descriptor materialization, ABI 8 and argument
layouts remain unchanged. Raw/structured DXIL dimensions, broader format
support, a full suite, external CTS, adapter-matrix and owned D3D12/
conformance closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native byte-address buffer dimensions (2026-11-24).**

The native reproduction left `ByteAddressBuffer`/`RWByteAddressBuffer`
opcode-72 queries unraised. Field-zero byte-count queries now raise to
`llvm.dx.resource.getdimensions.x` and lower to the existing
`feme.cpu.resource.getdimensions.raw.i32` helper with literal stride one
and prefix zero. This returns bytes, never DWORDs or structured elements.
Only canonical i8 byte-address handles, field-zero extracts and unused/
zero mip operands are admitted; structured handles, buffer xy fields,
mixed extracts, aggregate uses and meaningful mips remain unsupported.
Typed and texture dimension behavior is preserved.

The existing portable dimension fixtures now check raw SRV/UAV raising,
descriptor indices, byte-count helper arguments, structured/xy rejection,
mixed-field/nonzero-mip rejection and idempotence. The new
[`native-raw-buffer-dimensions.test`](../test/Tools/feme-run/HLSL/native-raw-buffer-dimensions.test)
executes SDK DXC SM6.6 heap and SM6.0 bound SRV/UAV queries in normal
waves 4/8, reference and ARM64 AOT. Eight execution cases each repeat
twice. Sizes 20/28/4/88 return those byte counts, not 5/7/1/22 DWORDs.
Different counts at the same logical SRV/UAV register prove namespace
separation; legacy AOT uses space/register/namespace-ordered physical
heaps. The output handle is both queried and stored through. Divergence,
every input/output word, guards, sentinels and repeats pass: 52 input
bytes plus a guarded 88-byte output, exactly 140 bytes per case.

Two new runtime cases verify an odd 17-byte range returns 17 without
dereferencing an unreadable data pointer; inactive/unbound and invalid
descriptor indices return zero. Existing prefix/stride behavior is also
checked, including zero stride and prefix beyond the range. The affected
assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes 32
steps. Twenty-eight focused native raw/typed-resource, namespace,
raising/round-trip, CPU/SPIR-V lowering, texture-dimension and array-length
LIT pass with zero failures in 7.07 seconds. Seven typed/raw dimension
runtime units pass in 1.329 seconds. One native fixture adds one LIT test;
two portable fixtures are extended and two runtime cases added.

This adds byte-count raising/CPU lowering and native metadata evidence
only. Runtime/SPIR-V code, load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
Structured DXIL count/stride dimensions, broader format support, a full
suite, external CTS, adapter-matrix and owned D3D12/conformance closure
remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native structured-buffer dimensions (2026-11-25).**

The native reproduction confirmed structured opcode-72 element-count
queries remained unraised. They now raise to
`llvm.dx.resource.getdimensions.x` and lower through the existing raw
metadata helper using the handle's declared structure size as stride,
prefix zero. Counts exclude incomplete elements rather than returning
bytes or DWORDs. DXC emits the HLSL stride output as a constant, not a
second DXIL dimension field; this constant is preserved. Query/load
lowering uses the same declared structure-stride calculation.

The existing portable dimension fixtures now check structured SRV/UAV
raising, descriptor indices, 12/20-byte helper strides, query/load
coexistence and idempotence. Buffer xy/mixed-field queries remain
unsupported: a structured HLSL stride is not synthesized from DXIL field 1.
Zero-size structures are rejected by CPU dimension lowering; scalable
or greater-than-32-bit sizes are also outside that lowering's scope.
Unused/zero mip operands remain required, and aggregate uses/meaningful
mips retain the existing rejection policy.

The new
[`native-structured-buffer-dimensions.test`](../test/Tools/feme-run/HLSL/native-structured-buffer-dimensions.test)
executes SDK DXC SM6.6 heap and SM6.0 bound `StructuredBuffer`/
`RWStructuredBuffer` queries in normal waves 4/8, reference and ARM64
AOT. Eight execution cases each repeat twice. Ranges 32/64/8 bytes
with declared strides 12/20/12 return counts 2/3/0 and preserve stride
results 12/20/12. Partial final elements are excluded; a bound view too
short for one element still reports its declared stride. Different
counts/strides at the same logical SRV/UAV register prove namespace
separation; legacy AOT uses space/register/namespace-ordered physical
heaps. Divergence, every input/output word, guards, sentinels and repeats
pass: 104 input bytes plus a guarded 128-byte output, exactly 232 bytes.

A new runtime case verifies complete-element counts without dereferencing
an unreadable data pointer, using the declared stride operand rather than
a deliberately different descriptor stride. Partial/too-short ranges,
SRV/UAV flags, inactive and unbound behavior are checked. The affected
assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build passes 32
steps. Twenty-nine focused native buffer-resource, namespace, raising/
round-trip, CPU/SPIR-V lowering, texture-dimension and array-length LIT
pass with zero failures in 14.08 seconds. Eight dimension runtime units
pass in 1.557 seconds. One native fixture adds one LIT test, two portable
fixtures are extended and one runtime case is added.

This adds structured count raising/CPU lowering and native HLSL count/
stride evidence only. Runtime/SPIR-V code, load/store/status/atomic
policy, advertisements, descriptor materialization, ABI 8 and argument
layouts remain unchanged. Broader format support, a full suite, external
CTS, adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native plain-2D texture dimensions (2026-11-25).**

The native reproduction confirmed scalar/pair texture queries raised but
had no CPU lowering; a divergent pair reached SIMDization unchanged and
failed. Heap-backed plain `Texture2D`/`RWTexture2D` FP32/i32 scalar/
vector declarations now lower `getdimensions.x/xy` to the existing CPU
metadata-only width/height helper, without a sampler or derivatives, in
any stage. The scalar form selects width; height-only and paired queries
retain their component selection. Early admission, image-use discovery
and lowering share one predicate, including writable textures and
query/load coexistence. Buffer dimension helpers/policy are unchanged.

The raiser also now refuses nonzero/dynamic texture mips: the scalar/
pair intrinsics carry no mip operand, so accepting these queries used
to silently turn them into mip-zero queries. Unused/zero mip operands
remain accepted. Other result fields, aggregate uses, mip counts and
explicit mip queries remain unraised. Non-heap, array/MS/other shapes
and non-32-bit texture declarations remain outside this CPU increment,
with explicit normal/reference/AOT admission diagnostics. Portable CPU
tests cover scalar/pair lowering, indices, UAV queries, a fragment
query/load dependency, unchanged unsupported functions and idempotence.
Texture raising tests add nonzero/dynamic-mip and mixed-field rejection
plus idempotence; the existing AMDGPU texture-dimension path still passes.

[`native-texture2d-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture2d-dimensions.test)
executes SDK DXC SM6.6 in normal waves 4/8, reference and ARM64 AOT.
Four execution cases each repeat twice. Paired FP32 dimensions report
5x3 from a three-mip image, a UINT UAV width-only query reports 3 and
a SINT SRV height-only query reports 4. A divergent image index makes
lane four unbound, returning zero dimensions and a zero load. Lane one
skips the width store, preserving its sentinel. The full-query handle
also loads an exact FP32 texel. Every word, guard and repeat passes:
128 input bytes plus a guarded 108-byte output, exactly 236 compared
bytes per case. A native dynamic-mip shader rejects in normal/reference/
AOT paths instead of executing a mip-zero substitute.

A new runtime unit verifies metadata-only sampled/storage queries using
an unreadable data pointer, plus inactive/unbound/invalid-index zeros
without dereferencing invalid heaps. The affected assertions-enabled,
PCH-disabled, sccache ARM64 `-j2` build passes 31 steps, followed by a
two-step unit rebuild. Twenty-five focused dimension, texture loading/
sampling, raising, namespace, typed-load and CPU/SPIR-V regressions pass
with zero failures in 21.97 seconds. Nine dimension runtime units pass
in 1.651 seconds. Three new LIT fixtures and one runtime case are added;
one texture-raising fixture is extended.

This adds native mip-zero plain-2D metadata CPU execution only. Runtime/
SPIR-V code, existing load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
Bound/static images, broader shapes/mips/fields, full-suite, external CTS,
adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native 1D/array texture dimensions (2026-11-25).**

The native reproduction confirmed 1D/array scalar/pair queries already
raised but failed CPU admission. Heap-backed FP32/i32 scalar/vector
`Texture1D`/`RWTexture1D` and array counterparts now share the existing
dimension admission/lowering predicate. Plain 1D accepts scalar width
only; array 1D accepts width or width/layer count. Existing 1D/array
explicit-LOD metadata helpers receive literal mip zero, without sampler
or derivatives, in any stage. No new runtime helper or ABI is added.
Array layer count is independent of the spatial width and mip chain.

Portable tests cover plain scalar and array scalar/pair lowering,
indices, writable arrays, fragment query-derived layer/load dependence,
handle cleanup and idempotence. Plain 1D pair queries remain unchanged
by lowering and reject explicitly in normal/reference/AOT admission;
the existing non-heap/non-32-bit/2D-array controls still pass. Raising
is unchanged: native dynamic-mip array queries remain unraised and
reject in all three paths rather than executing at mip zero.

[`native-texture1d-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture1d-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT.
Four cases each repeat twice. Three-mip plain/array SRVs report base
widths 5/7, the array SRV reports two layers, a plain UAV reports width
3 and an array UAV reports width 2/three layers. Lane four selects an
unbound array descriptor, returning zero dimensions and a zero load;
lane one skips the plain UAV store, preserving its sentinel. The queried
array also loads exact high-bit signed integer bits from alternating
layers. Every word, guard and repeat passes: 156 input bytes plus a
guarded 148-byte output, exactly 304 compared bytes per case.

Two runtime units check sampled/storage metadata-only queries using
unreadable data pointers, inactive/unbound/zero-mip/invalid-index zeros
and invalid heaps. Helper LOD tests verify shrinking width with fixed
array layers; they are shared-helper controls, not native explicit-mip
support. The affected assertions-enabled, PCH-disabled, sccache ARM64
`-j2` build passes 30 steps. Thirty-four focused dimension, 1D/2D loading/
sampling, raising, namespace, typed-load and CPU/SPIR-V LIT pass with
zero failures in 22.53 seconds. Eleven dimension runtime units pass in
2.659 seconds. Three new LIT fixtures and two runtime cases are added;
the existing 2D admission fixture's diagnostic expectation is updated.

Raising, runtime/SPIR-V code, existing load/store/status/atomic policy,
advertisements, descriptor materialization, ABI 8 and argument layouts
remain unchanged. Other shapes/mips/fields, bound/static images, full-
suite, external CTS, adapter-matrix and owned D3D12/conformance closure
remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native plain-2D explicit-mip dimensions (2026-11-25).**

The native reproduction confirmed explicit-mip/count queries remained
unraised. The existing `llvm.dx.resource.getdimensions.levels.xy`
intrinsic now has symmetric LLVM DXIL forward lowering and FeMe raising:
the i32 mip survives, width/height map to fields 0/1 and DXIL field 3
(total mip count) maps to vector element 2. Sampled plain 2D queries use
this form for meaningful mips or a consumed count, even when only width,
height or count survives. An unused native mip in a count query becomes
zero. Depth fields and aggregate uses remain wholly unraised.

The shared CPU dimension admission/lowering predicate now admits this
form for heap-backed sampled FP32/i32 plain 2D textures with defined
i32 mips, in any stage. Existing explicit-LOD size and total-level
metadata helpers provide the result without sampler or derivatives.
Writable/other-shape/undefined-mip forms retain early normal/reference/
AOT rejection; 1D/array explicit-mip rejection and buffer dimensions are
unchanged. Portable tests cover forward/reverse mapping, live/zero mips,
width-/height-/count-only projections, fragment count-only lowering,
handle cleanup, idempotence and unchanged unsupported functions.

[`native-texture2d-mip-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture2d-mip-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 7x3/3x1/1x1 and SINT 5x2/2x1/
1x1 extents distinguish three valid dynamic mips while total counts stay
three. Divergent indices make both images unbound in lane four, returning
zero extents/counts/loads. Lane one skips a count store, preserving its
sentinel. Query-derived coordinates load exact negative/high-bit and
non-FP32-exact integer values from three real mips. Every word, guard
and repeat passes: 152 input bytes plus a guarded 128-byte output,
exactly 280 compared bytes. The earlier count-unused explicit-mip variant
now executes rather than rejecting: four additional CPU cases, each
repeated twice, check exactly 236 bytes. Base/mip-zero cases remain.

Two runtime units verify metadata-only mip extents and total counts using
unreadable data pointers, inactive size queries, unbound/zero-mip
descriptors and invalid heaps/indices. The affected assertions-enabled,
PCH-disabled, sccache ARM64 `-j2` build, including `opt`, passes 35 steps.
Thirty-eight focused LLVM forward, FeMe round-trip/raising, dimension,
1D/2D loading/sampling, namespace, typed-load and CPU/SPIR-V LIT pass
with zero failures in 26.63 seconds. Thirteen dimension runtime units
pass in 3.345 seconds. Three new LIT fixtures and two runtime cases are
added; four existing LIT fixtures are extended.

Only valid-mip native results are measured. Shared helper clamping is
unchanged and is not claimed as D3D out-of-range-mip behavior. Runtime/
SPIR-V code, existing load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
Other shapes/fields, bound/static images, full-suite, external CTS,
adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native 1D-array explicit-mip dimensions (2026-11-25).**

The native reproduction confirmed sampled 1D-array explicit-mip/count
queries remained unraised. Raising and the shared CPU dimension
admission/lowering predicate now extend `getdimensions.levels.xy` to
heap-backed sampled FP32/i32 1D arrays with defined i32 mips. Width/
layer count use the existing 1D-array size-at-LOD metadata helper; total
mip count uses the shared level helper. DXIL fields 0/1/3 map to vector
elements 0/1/2, preserving the live mip and fixed layer count, without
samplers or derivatives in any stage. Existing LLVM forward lowering is
reused. Writable arrays, plain 1D explicit queries and unsupported shapes/
fields remain rejected; plain 1D base scalar queries remain supported.

[`native-texture1d-array-mip-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture1d-array-mip-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 widths 7/3/1 with two layers and
three mips and SINT widths 5/2 with three layers and two mips distinguish
layer count from mip count. Query-derived last-X/last-layer loads preserve
exact high-bit/non-FP32-exact integer values from both integer mips.
Divergent indices make both images unbound in lane four, returning zeros.
Lane one skips a count store, preserving its sentinel. Every word, guard
and repeat passes: 172 input bytes plus a guarded 148-byte output,
exactly 320 compared bytes. The earlier count-unused 1D-array variant
now executes rather than rejecting: four additional CPU cases, each
repeated twice, check exactly 304 bytes. Base/mip-zero cases remain.

Portable tests cover 1D-array forward/reverse mapping, live mips,
fragment layer-only queries, helper selection, handle cleanup,
idempotence and unchanged writable-array lowering. Normal/reference/AOT
admission rejects writable-array canonical queries and native plain 1D
explicit queries. The existing array metadata unit additionally checks
mip one yields width three while retaining two layers. The affected
assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build, requesting
`opt` as well as the FeMe tools/runtime tests, passes 15 steps. Forty
focused LLVM/FeMe LIT pass in 28.36 seconds; thirteen dimension runtime
units pass in 2.771 seconds, zero failures. Two LIT fixtures are added;
three existing LIT fixtures and one runtime case are extended.

Only valid-mip native results are measured; shared helper clamping is
unchanged and is not D3D out-of-range-mip evidence. Runtime/SPIR-V code,
existing load/store/status/atomic policy, advertisements, descriptor
materialization, ABI 8 and argument layouts remain unchanged. Other
shapes/fields, bound/static images, full-suite, external CTS, adapter-matrix
and owned D3D12/conformance closure remain open. `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native plain-1D explicit-mip dimensions (2026-11-25).**

The native reproduction confirmed sampled plain-1D explicit queries remained
unraised. A new `llvm.dx.resource.getdimensions.levels.x` intrinsic returns
width/total mip count as two i32 elements. Symmetric LLVM forward lowering
and FeMe raising map DXIL fields 0/3 to vector elements 0/1, preserving
the live mip without inventing a height field. Width-only and count-only
uses are supported; an unused native mip in a count query becomes zero.
Field 1 is not a plain-1D count and leaves the entire native query unraised.
The shared CPU dimension admission/lowering predicate accepts heap-backed
sampled FP32/i32 plain 1D declarations with defined i32 mips, using the
existing 1D size-at-LOD and total-level metadata helpers in any stage
without samplers or derivatives. Writable, undefined-mip, mismatched-shape
and buffer count forms retain early normal/reference/AOT rejection.
Base plain-1D pair queries remain unsupported.

[`native-texture1d-mip-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture1d-mip-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 widths 7/3/1 with three mips and
SINT widths 5/2 with two mips distinguish live widths from fixed counts.
Query-derived last-X loads preserve exact high-bit/non-FP32-exact integer
values from both integer mips. Divergent indices make both images unbound
in lane four; lane one skips a count store. Every word, guard and repeat
passes: 72 input bytes plus a guarded 108-byte output, exactly 180
compared bytes. The earlier count-unused plain-1D explicit variant now
also executes four CPU cases, each repeated twice, checking 304 bytes.
Base/mip-zero and 1D-array/plain-2D explicit cases remain.

The intrinsic-triggered assertions-enabled, PCH-disabled, sccache ARM64
`-j2` rebuild passes, including `opt`, `llvm-as`, FeMe tools and runtime
tests; a second invocation reports no work. Forty-three focused LLVM
forward, FeMe round-trip/raising, dimension, image, namespace, typed-load
and CPU/SPIR-V LIT pass in 24.10 seconds. Thirteen dimension runtime
units pass in 2.361 seconds, zero failures. Three LIT fixtures are added;
four existing LIT fixtures and one runtime case are extended. Portable
tests verify field-3 mapping, width-/count-only projections, unused-mip
normalization, invalid-field rejection, fragment count-only helper wiring,
idempotence and unchanged unsupported functions. The existing plain-1D
metadata unit additionally checks mip one returns width two from five.

Only valid-mip native results are measured; unchanged shared helper
clamping is not D3D out-of-range-mip evidence. Runtime/SPIR-V code,
existing load/store/status/atomic policy, advertisements, descriptor
materialization, ABI 8 and argument layouts remain unchanged. Other
shapes/fields, bound/static images, full-suite, external CTS, adapter-matrix
and owned D3D12/conformance closure remain open. `CreateDevice` remains
`E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native plain-cube dimensions (2026-11-25).**

The native reproduction confirmed cube base queries raised but explicit-
mip/count queries remained unraised. Raising and the shared CPU dimension
admission/lowering predicate now admit heap-backed sampled FP32/i32 plain
cubes. Scalar/pair base queries use the existing 2D size-at-LOD metadata
helper with literal mip zero; `getdimensions.levels.xy` queries use that
helper with the live mip plus the shared total-level helper. DXIL fields
0/1/3 map to width/height/count elements 0/1/2, not a six-face layer count.
Existing LLVM forward lowering is reused. Queries need no sampler or
derivatives in any stage. Writable cubes, cube arrays and undefined-mip
canonical forms retain early normal/reference/AOT rejection.

[`native-texturecube-dimensions.test`](../test/Tools/feme-run/HLSL/native-texturecube-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT.
The query-only variant runs without a sampler heap; a second variant
uses queried width/count to select +X and reverse three real sampling
mips. Each variant has four cases, each repeated twice. Base 4x4 differs
from valid 4x4/2x2/1x1 mip extents, while a SINT cube supplies 2x2/1x1
with two mips versus three. Divergent indices make both images unbound
in lane four; lane one skips a count store. Every word, guard and repeat
passes: 624 image bytes plus a guarded 168-byte output, exactly 792
compared bytes for query-only. Sampling also checks all 80 sampler bytes,
exactly 872 bytes per case. Sampler output is checked on both repetitions.

The affected assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build
passes 34 steps, including `opt` and `llvm-as`; the runtime unit fix adds
a two-step rebuild. Forty-eight focused LLVM forward, FeMe round-trip/
raising, dimension, cube/1D/2D sampling/loading, namespace, typed-load and
CPU/SPIR-V LIT pass in 43.25 seconds. Fourteen dimension runtime units
pass in 3.675 seconds, zero failures. Three LIT fixtures and one runtime
case are added; the existing forward/reverse round-trip fixture is extended.
Portable tests cover width-/height-/count-only projections, live mip/
helper wiring, fragment queries, idempotence and unchanged writable-cube
lowering. The new metadata unit keeps both JIT entry points before
resolution and uses unreadable texel data to distinguish face extents/
total mip count from six physical layers.

Only valid-mip native results are measured; unchanged helper clamping is
not D3D out-of-range-mip evidence. LLVM intrinsic definitions, runtime/
SPIR-V code, existing load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
Other shapes/fields, bound/static images, full-suite, external CTS,
adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native 2D-array dimensions (2026-11-25).**

The native reproduction confirmed full 2D-array queries remained unraised.
New `getdimensions.xyz` and `getdimensions.levels.xyz` intrinsic forms
now have symmetric LLVM forward lowering and FeMe raising. DXIL fields
0/1/2 map to width/height/layers; field 3 is total mip count, a separate
fourth element for explicit queries. Raising supports field-2 layer uses
only for 2D arrays; other depth/layer shapes and aggregate uses remain
outside this slice. An unused native mip in a count query becomes zero.

The shared CPU dimension admission/lowering predicate now accepts
heap-backed FP32/i32 2D-array scalar/pair/triple base SRV/UAV queries and
sampled explicit queries with defined i32 mips. Existing 2D-array size-at-
LOD metadata helpers return fixed layers while shrinking width/height;
the shared level helper appends total mip count. Base queries use mip
zero and narrow scalar/pair results as needed. No sampler or derivatives
are required in any stage. Writable explicit, undefined-mip, mismatched-
shape and buffer triple forms reject early in normal/reference/AOT paths.

[`native-texture2d-array-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture2d-array-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. Base 7x3/layers 2 differs from valid
7x3/3x1/1x1 with three mips. A SINT array supplies 5x2/2x1 with three
layers/two mips; a UINT UAV reports 2x1/layers 4. Query-derived last-X/
Y/layer coordinates load exact high-bit/non-FP32-exact integer values
from both integer mips. Divergent indices make both sampled arrays unbound
in lane four; lane one skips a count store. Every word, guard and repeat
passes: 376 image bytes plus a guarded 308-byte output, exactly 684
compared bytes per case. The bound UAV remains independent of unbound SRVs.

The intrinsic-triggered assertions-enabled, PCH-disabled, sccache ARM64
`-j2` rebuild passes, including `opt`, `llvm-as`, FeMe tools and runtime
tests. Fifty-one focused LLVM forward, FeMe round-trip/raising, dimension,
cube/1D/2D sampling/loading, namespace, typed-load and CPU/SPIR-V LIT pass
in 40.68 seconds. Fifteen dimension runtime units pass in 3.135 seconds,
zero failures. Three LIT fixtures and one runtime case are added; four
existing LIT fixtures are extended or updated for the support change.
Portable tests cover scalar/pair narrowing, sampled/storage queries,
fragment layer-/count-only projections, helper wiring, idempotence,
count normalization and unsupported-function preservation. The metadata
unit uses unreadable texel data to check fixed layers, sampled/storage
queries and inactive/unbound/out-of-range-index zeros.

Only valid native mips are measured; unchanged helper clamping is not
D3D out-of-range-mip evidence. Runtime/SPIR-V code, existing load/store/
status/atomic policy, advertisements, descriptor materialization, ABI 8
and argument layouts remain unchanged. 3D/MS/cube-array dimensions,
bound/static images, full-suite, external CTS, adapter-matrix and owned
D3D12/conformance closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native 3D dimensions (2026-11-25).**

FeMe raising and the shared CPU dimension admission/lowering predicate now
accept heap-backed FP32/i32 3D base scalar/pair/triple SRV/UAV queries and
sampled explicit-mip/count queries with defined i32 mips. Existing
`getdimensions.xyz`/`getdimensions.levels.xyz` forms and LLVM forward
lowering are reused: DXIL fields 0/1/2 mean width/height/depth, while
field 3 is total mip count. Count-only queries normalize an unused native
mip to zero. Aggregate uses remain unraised. CPU lowering uses the existing
3D size-at-LOD metadata helper, narrowing base scalar/pair results, and
the shared total-level helper. Unlike 2D-array layers, depth shrinks with
width/height. Queries need no sampler or derivatives in any stage.
Writable explicit, undefined-mip and wrong result-form queries reject
early in normal/reference/AOT paths; cube-array and buffer triple forms
continue to reject.

[`native-texture3d-dimensions.test`](../test/Tools/feme-run/HLSL/native-texture3d-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 extents 7x3x5/3x1x2/1x1x1 with
three mips and SINT 5x2x3/2x1x1 with two mips distinguish shrinking depth
from fixed layers and total mip count. A UINT UAV reports base 2x1x4.
Query-derived last-X/Y/Z integer loads preserve high-bit/non-FP32-exact
SINT values from both integer mips. Divergent indices make both SRVs
unbound in lane four while the UAV stays bound; lane one skips a count
store. Every word, guard and repeat passes: 608 image bytes plus a guarded
308-byte output, exactly 916 compared bytes per case.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` rebuild passes
in 34 steps, including `opt`, `llvm-as`, FeMe tools and runtime tests.
Sixty focused LLVM forward, FeMe round-trip/raising, dimension, 1D/2D/3D/
cube sampling/loading, namespace, typed-load and CPU/SPIR-V LIT pass in
37.15 seconds. Sixteen dimension runtime units pass in 2.927 seconds,
zero failures. Three LIT fixtures and one runtime case are added; three
existing LIT fixtures are extended or updated for the support change.
Portable checks cover scalar/pair narrowing, fragment depth-/count-only
queries, live mip wiring, round trips, count normalization, idempotence
and unsupported-function preservation. An unreadable-data metadata unit
checks shrinking depth independently of array-layer metadata, storage
base queries and inactive/unbound/zero-mip/bounds zeros.

Only valid native mips are measured; unchanged helper clamping is not
D3D out-of-range-mip evidence. LLVM intrinsic definitions/forward lowering,
runtime/SPIR-V code, load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
MS/cube-array dimensions, bound/static images, full-suite, external CTS,
adapter-matrix and owned D3D12/conformance closure remain open.
`CreateDevice` remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native cube-array dimensions (2026-11-25).**

FeMe raising and the shared CPU dimension admission/lowering predicate now
accept heap-backed sampled FP32/i32 cube-array base scalar/pair/triple
queries and explicit-mip/count queries with defined i32 mips. Existing
`getdimensions.xyz`/`getdimensions.levels.xyz` forms and LLVM forward
lowering are reused. DXIL fields 0/1/2 mean face width/height/cube element
count; field 3 is total mip count. Count-only queries normalize an unused
native mip to zero; aggregate uses remain unraised. CPU lowering uses the
existing cube-array size-at-LOD metadata helper, narrowing base scalar/pair
results, plus the shared level helper. Cube count is fixed `ArrayLayers / 6`,
not physical face count, while face width/height shrink with mip. Queries
need no sampler or derivatives in any stage. Writable cube arrays,
undefined-mip and wrong result-form queries reject early in normal/
reference/AOT paths; buffer triple forms continue to reject.

[`native-texturecube-array-dimensions.test`](../test/Tools/feme-run/HLSL/native-texturecube-array-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
with query-only and sampling variants: four cases each repeated twice
per variant. Eighteen FP32 faces report three cubes, two mips and extents
2x2/1x1; twelve SINT faces report two cubes, one mip and extent 1x1.
The query-only variant has no sampler heap. The sampling variant uses
queried cube count to select the last cube's +X face and queried mip count
to reverse two real mips, returning exact FP32 values. Divergent indices
make both SRVs unbound in lane four; lane one skips a count store. Every
word, guard and repeat passes: 408 image bytes plus a guarded 248-byte
output, exactly 656 compared bytes per query-only case. Sampling also
compares all 80 sampler bytes, totaling 736 bytes per case.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` rebuild passes
in 34 steps, including `opt`, `llvm-as`, FeMe tools and runtime tests.
Sixty-three focused LLVM forward, FeMe round-trip/raising, dimension,
1D/2D/3D/cube sampling/loading, namespace, typed-load and CPU/SPIR-V LIT
pass in 36.30 seconds. Seventeen dimension runtime units pass in 6.502
seconds, zero failures. Three LIT fixtures and one runtime case are added;
two existing LIT fixtures are extended or updated. Portable checks cover
scalar/pair narrowing, fragment cube-/count-only projections, live mip
wiring, round trips, count normalization, idempotence and unsupported
writable-function preservation. An unreadable-data metadata unit checks
fixed cube count versus faces and total mips, shrinking face extents and
inactive/unbound/zero-mip/bounds zeros.

Only valid native mips are measured; unchanged helper clamping is not D3D
out-of-range-mip evidence. LLVM intrinsic definitions/forward lowering,
runtime/SPIR-V code, load/store/status/atomic policy, advertisements,
descriptor materialization, ABI 8 and argument layouts remain unchanged.
MS dimensions, bound/static images, full-suite, external CTS, adapter-
matrix and owned D3D12/conformance closure remain open. `CreateDevice`
remains `E_NOTIMPL`; W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) native 2DMS/array dimensions (2026-11-25).**

The native SDK DXC reproduction confirmed DXIL field 3 is sample count
for both 2DMS shapes; array field 2 is fixed layers. New
`getdimensions.samples.xy`/`getdimensions.samples.xyz` intrinsic forms
return width/height, optional layers and sample count without a mip
operand. Symmetric LLVM forward lowering and FeMe raising preserve those
fields separately from the existing explicit-mip/total-level forms.
Count-unused queries retain x/xy/xyz; nonzero native mips and unsupported
field/aggregate uses remain unraised.

The shared CPU admission/lowering predicate now accepts heap-backed
sampled FP32/i32 2DMS x/xy/samples.xy and 2DMS-array
x/xy/xyz/samples.xyz queries. Existing 2D size, array size-at-LOD (at zero)
and sample-count metadata helpers require no sampler/derivatives in any
stage. Writable/non-heap/non-32-bit and wrong result forms reject early
in normal/reference/AOT paths. Samples-on-non-MS and levels-on-MS are
explicitly rejected rather than conflating sample counts with total mips.

[`native-texturems-dimensions.test`](../test/Tools/feme-run/HLSL/native-texturems-dimensions.test)
executes SDK DXC SM6.6 in waves 4/8, reference and ARM64 AOT,
four cases each repeated twice. FP32 3x2 with four samples and SINT
2x1/layers three with two samples distinguish extents, fixed layers and
sample counts from single-mip metadata. Queried dimensions select the
last X/Y/layer and queried counts select two valid samples, returning
exact FP32 and high-bit/non-FP32-exact SINT values. Divergent indices make
both SRVs unbound in lane four; lane one skips a sample-count store.
Every word, guard and repeat passes: 144 image bytes plus a guarded
188-byte output, exactly 332 compared bytes per case.

The intrinsic-triggered assertions-enabled, PCH-disabled, sccache ARM64
`-j2` rebuild passes, including `opt`, `llvm-as`, FeMe tools and runtime
tests; the final build reports no work. Sixty-eight focused LLVM forward,
FeMe round-trip/raising, dimension, 1D/2D/3D/cube/MS sampling/loading,
namespace, typed-load and CPU/SPIR-V LIT pass in 34.58 seconds. Eighteen
dimension runtime units pass in 3.114 seconds, zero failures. Four LIT
fixtures and one runtime case are added; the LLVM forward fixture is
extended. Portable checks cover scalar/pair narrowing, fragment layer-/
sample-only queries, exact field mappings, round trips, idempotence and
nonzero native mip/invalid field preservation. An unreadable-data metadata
unit varies sample counts 1/2/4/8 independently of extents/layers/mips and
checks inactive/unbound/bounds zeros.

Runtime/SPIR-V code, existing load/store/status/atomic policy,
advertisements, descriptor materialization, ABI 8 and argument layouts
remain unchanged. Bound/static images, non-32-bit/general format and
resolve behavior, full-suite, external CTS, adapter-matrix and owned D3D12/
conformance closure remain open. `CreateDevice` remains `E_NOTIMPL`;
W2(a)/W2(b)/W3(b) are not closed.

**W2(a)/W2(b) floating-point dimension coverage (2026-11-25).**

This is a tested coverage increment, not a new resource capability.
[`native-float-texture-dimensions.test`](../test/Tools/feme-run/HLSL/native-float-texture-dimensions.test)
executes SDK 26100 DXC SM6.6 float-output overloads for plain 2D base/
explicit-mip queries, cube-array mip/cube/level queries, and MS-array
extent/layer/sample queries. Waves 4/8, reference and ARM64 AOT each
repeat twice. All 436 image bytes and the guarded 268-byte output pass,
exactly 704 compared bytes per case, including divergent unbound zeros,
skipped stores and both guards. These SDK overloads emit `sitofp` after
integer queries; raising preserves that native conversion rather than
assuming unsigned conversion from the HLSL dimension domain.

[`dxil-resource-lowering-getdimensions-float.ll`](../test/Transforms/CPU/dxil-resource-lowering-getdimensions-float.ll)
checks scalar signed/unsigned and vector unsigned conversions through
resource lowering and repeated lowering. A metadata-only runtime JIT
case preserves raw width bits and checks distinct `sitofp`/`uitofp`
FP32 bit patterns at seven values, including rounding near 2^24,
`0x7fffffff`, `0x80000000` and `0xffffffff`. An unreadable texel pointer,
unbound data and an out-of-range index confirm no texel access. These
synthetic large widths are conversion tests, not legal native D3D
texture-size or out-of-range-resource evidence.

The assertions-enabled, PCH-disabled, sccache ARM64 `-j2` build and
filtered `check-feme` dependency gate pass: 69 FeMe LIT in 38.07 seconds.
The LLVM dimension forward-lowering fixture passes separately in 0.98
seconds; 19 dimension runtime units pass in 4.974 seconds. No production
compiler/runtime, ABI, argument layout or advertisement changes are
needed. This is not a full-suite or Vulkan/CTS result: the host device
check did not confirm a FeMe ICD, so no Vulkan execution was attempted.
Bound/static images, general format/resolve behavior and owned D3D12
execution remain open; `CreateDevice` stays `E_NOTIMPL` and
W2(a)/W2(b)/W3(b) are not closed.

### W3: Conventional graphics on the existing executor

Depends on W2; reuses `FeMeGraphics` rather than implementing a D3D rasterizer.

| Step | Work and acceptance |
|---|---|
| W3(a) | Normalize PSOs, IA bindings and input semantics, stage linkage, root arguments and RTV/DSV state into `GraphicsPipeline`/`PreparedDraw`. Render an indexed/instanced off-screen triangle. Explicitly test clip/depth range, viewport orientation, winding, provoking vertex and base vertex/instance conventions; do not assume one global Y flip suffices. |
| W3(b) | Validate derivatives/helper side effects, interpolation, discard, early/late depth/stencil, blend/logic operations, MRT, MSAA/resolve, stream output, indirect draws, queries and predication. Add only missing shared behavior, with explicit semantic policies when APIs differ. |
| W3(c) | Map DXIL hull/domain/geometry stages to existing patch/tessellator/geometry storage and wrappers. Test adjacency, patch constants, fractional partitioning, culling, output streams and layered/multi-viewport rendering. Keep residual workgroup/barrier limitations visible. |
| W3(d) | Validated PSO libraries/caches and parallel compilation. Key shaders, root layout, state, host policy and ABI; reject corrupt/stale/untrusted executable cache entries. Run the conventional graphics corpus on FeMe, WARP and equivalent Vulkan scenes with specification-appropriate tolerances. |

### W4: FL 12_2 advanced graphics and resource closure

Depends on W3. Existing Vulkan mesh support is a starting point, not D3D Tier 1.

| Step | Work and acceptance |
|---|---|
| W4(a) | Map amplification/mesh DXIL and payloads onto existing task/mesh machinery. Complete and test all reported Tier 1 limits, output attributes, dispatch/indirect behavior, queries, synchronization and rejection paths. |
| W4(b) | Implement shared mechanics plus D3D mappings for VRS Tier 2, sampler feedback Tier 0.9, conservative raster Tier 3, Tiled Resources Tier 3 and depth bounds. Test rate combiners/coverage, feedback encoding/resolve and sparse/null/packed-mip behavior rather than inferring support from CPU memory. |
| W4(c) | Close binding Tier 3, Root Signature 1.1, required formats/casting, wave/int64 behavior, `WriteBufferImmediate`, copy-queue timestamps and GPU-VA minima. Generate a gap report against the complete selected FL 12_2 table; keep direct heap indexing on the separate SM 6.6 track. |

**W4 slice 1 (DDI migration, 2026-12-17).** The WARP package negotiates DDI
0110 and fills the 0109 core, 0108 list and type-27 0096 extended-features
tables. Unimplemented entries refuse cleanly, and caps report FeMe's real
values. The shader-visible sampler limit rises to the runtime's 0110 minimum
of 4000. ALPHA_FACTOR blending, A4B4G4R4 and root signature 1.2 become
reachable and pass. New rows A8 to A13 track the options the runtime forces
on for 0110 drivers. Evidence:
[W4 DDI migration](WARPRoadmap.md#w4-ddi-migration).

### W5: Shared ray tracing and DXR 1.1

Depends on W4 for product closure; portable BVH work can start after WS1.
Coordinate with existing G7/G8 and R36/R37 entries, not a second ray engine.

| Step | Work and acceptance |
|---|---|
| W5(a) | Shared deterministic BVH build/refit, triangle/procedural intersections, instance transforms/masks/culling and inline query semantics. Test against brute-force scalar traversal and both APIs' mapped geometry/flags; validate hostile ranges before dereference. |
| W5(b) | Shared bounded continuation ABI and ray-stage execution; D3D state objects/collections, shader identifiers/tables, global/local roots and dispatch. Test any-hit/intersection/callable behavior, payload/attribute limits, recursion, failure and termination without unbounded host recursion. |
| W5(c) | Prebuild sizing, update, compaction, copy/serialization, postbuild information and DXR 1.1 closure. Run applicable local ray tests and Vulkan ray suites against the same engine; report FL 12_2 only after every W1-W5 capability requirement, including any required legacy shader support, passes. |

### W6: Presentation and independently negotiated modern profiles

These are separate workstreams, not prerequisites of each other.

| Step | Dependencies, work and acceptance |
|---|---|
| W6(a) | W2: enhanced barriers, translating sync/access/layout ranges, split/discard and alias behavior to the shared dependency mechanisms. Validate with the enhanced-barrier corpus; a queue-wide drain is not the final advertised implementation. |
| W6(b) | W0 and W3: prove the presentation path early, then complete DXGI/shared-resource/shared-fence interoperability. Test rotation/resize, flip/composition, occlusion, frame latency, removal and reported color/HDR/tearing modes on a display-capable host. A CPU upload/copy prototype is not complete flip-model interoperability. |
| W6(c) | W5: selected later shader models/options, SM 6.6 direct resource/sampler indexing, Work Graphs and any selected generic programs. Reuse bounded scheduler/storage primitives, but implement node records/backing memory/forward progress explicitly. Evaluate D3D11-on-12 with legacy shader coverage; native D3D11 and video remain separate scope decisions. |

### W7: Product and conformance evidence

Depends on W0-W5, W6(b), and any W6(a)/W6(c) capabilities selected for release.

Reconcile every query, format, limit, shader model and tier with focused tests,
the applicable Microsoft runtime conformance corpus and the installed adapter's
HLK playlists. Record exact runtime/DDI/driver identities, test selections,
skips, failures, device identity and artifacts alongside Vulkan measurements.
Full runs must include supported cases that reduced-iteration smoke runs omit.
Performance has its own compile-time, draw/dispatch throughput, latency and
memory benchmarks against pinned WARP; no WARP performance parity is implied.
WHCP/WHQL/signing and distribution approval are separate from behavioral
compliance. A compatibility runtime must identify its different qualification
scope rather than claim installed-driver HLK coverage.

## Test and build gates

Use these local suites to seed capability-specific selections, after W0's
adapter/shader/dependency audit. Directory presence is not a passing result.

| Milestone | Local Direct3D evidence to select |
|---|---|
| W0-W1 | `src\d3dtest\func\d3d12\IndependentDevices`, `src\D3D12Conf\DirectCommandListTests`, `HeapTests`, `GPUSynchronizationTests` |
| W2 | `src\D3D12Conf\BindingTests`, `ResourceTests`, `AllocationInfo`, `TypedUAVLoad`, `IndirectDrawTests`, `CountersAndQueries` |
| W3 | `src\D3D12Conf\ROV`, `ProgrammableMSAA`, `RenderPass`, `RTVPFromVSDS`, and conventional graphics tests under `src\d3dtest\func\d3d12` |
| W4 | `src\D3D12Conf\MeshShaders`, `VariableRateShading`, `SamplerFeedback`, `ConsRas`, `DepthBoundsTest`, `ExecuteTileMappings`, `CopyQueueTimestamps` |
| W5 | `src\D3D12Conf\Raytracing`, separating inline-query and ray-pipeline tests and excluding unreported preview features |
| W6 | `src\D3D12Conf\EnhancedBarriers`, `WorkGraphs`, `GenericPrograms`, `Displayable`, plus applicable swap-chain/shared-handle functional tests |
| Oracle only unless audited | `src\warp\tests\ShaderUnitTest12`, `UMDriverWhitebox`, `PixelJIT`, `SIMDJit`, `ThreadPoolWhitebox`; the CMake build gates some white-box targets out of WARP-only builds |

Each behavioral change needs coverage at every affected compiler boundary:

| Phase | Required focused evidence |
|---|---|
| Container import and metadata | DXIL validation/import and preserved signature/root metadata; legal and malformed fixtures. Add DXBC import/translation cases wherever W0 requires them. |
| Raising and canonical graphics IR | System values, interpolation, stage selection and resource identities; positive and rejected shapes through `feme-opt`/FileCheck plus unit tests. |
| Binding/resource lowering | Root/descriptor mapping, image/sampler operations, bounds, overflow and non-uniform indexing, including mixed resource classes. |
| CPU middle end | Linearization, SIMD masks, wave operations, groupshared/barrier live values and helper-lane side effects, checked before and after the affected pass. |
| ABI/code generation and execution | JIT/AOT reflection/layout agreement, prepared-storage lifetime, invocation output against scalar references, then frontend readback/image and cross-API tests. |

Run `check-feme` as the build target, not only `llvm-lit` on already-built
binaries. Keep `feme-test-depends`/`FEME_TEST_DEPENDS` wired to every new test
tool, generated header/shader, optional driver and unit-test binary; verify the
graph on a clean build. Future Windows integration targets must build their
runner and selected backend before executing. Existing `check-hlsl-feme-vk`
exercises the Vulkan frontend, not a FeMe D3D adapter; keep it as complementary
shared-compiler coverage.

Use assertions, object caching, and no PCH in every development build. The
Windows LLVM build currently uses `sccache`, embedded MSVC debug information,
`LLVM_ENABLE_ASSERTIONS=ON` and `CMAKE_DISABLE_PRECOMPILE_HEADERS=ON`.
Preserve safe job limits. Enable supported sanitizers on portable tests and
stress deterministic/parallel schedules and forced failures.

For local Direct3D tests, first build/install the selected targets into their
configuration-specific directory, then run TAEF from there. Disable their
declared PCH targets too, use object caching and an assertion-enabled
configuration, and honor the host's build job limits. Functional
`/p:Warp=true` and conformance `/p:UseWarp=true /inproc` select Microsoft's
reference path, **not FeMe**. Use explicit adapter selection and check the LUID
on the device actually created. Reduced iterations (`/p:RITP`) are useful for
smoke runs but not final qualification. Do not assume WARP ShaderUnitTest12,
UMDriverWhitebox or PixelJIT tests are public-interface or DXIL-only tests.
Honor generated-shader install/dependency rules when building the local corpus.

After each implementation/refactoring change, rebuild the ICD, confirm
`FeMe CPU Vulkan Device`, run a bounded affected CTS selection from the local
`C:\dev\VK-GL-CTS` checkout, and update [VulkanCTSReport.md](VulkanCTSReport.md)
and both Vulkan inventories. Preserve historical full-run results separately;
a smoke pass is not full conformance. For unchanged advertisements, record
"unchanged" with the actual validation scope rather than inventing support.
