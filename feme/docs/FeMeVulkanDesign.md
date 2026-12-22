# FeMe Vulkan Runtime Design

## Status

This is the design for a Vulkan installable client driver (ICD) backed by
FeMe's CPU target. The *first implementation target* was a headless,
compute-only Vulkan device; the *scope* is now full Vulkan 1.4 conformance
covering compute, graphics and ray tracing (see "Conformance Target"
below). It is intended to sit below the standard Vulkan loader in the same
position as Mesa's lavapipe.

The CPU shader compiler and execution machinery described in
[FeMeCPUDesign.md](FeMeCPUDesign.md) already exists. The work designed here
is the runtime layer which translates Vulkan objects and commands into that
machinery, plus the FeMe changes needed to make the CPU target usable by a
driver.

The shared compiler, stage ABI, image/sampler, software-rasterization and
ray-traversal work needed to extend this compute device to graphics and ray
tracing is designed separately in
[FeMeGraphicsDesign.md](FeMeGraphicsDesign.md). This document retains
ownership of Vulkan pipeline, render-pass, command, synchronization,
acceleration-structure and WSI semantics; those are specified in "Graphics,
Presentation, and Window-System Integration" below and scheduled as
milestones V6–V8, with V9 owning the conformance submission itself.
Everything before V6 is a compute-only device.

Those FeMe changes are not incidental, and this design does not treat them as
such. Four of them gate the first executing milestone:

- `feme::SPIRVImporter` cannot yet ingest realistic Vulkan SPIR-V. Its
  structurization limits, not its resource coverage, are the first blocker.
  See "SPIR-V import prerequisites".
- `feme::cpu::JITEngine` compiles once and dispatches many times, and now has
  a per-workgroup entry point and a real worker pool (closed by roadmap R21:
  `feme::cpu::CompiledStage::invokeGroup` and `JITOptions::NumThreads`, see
  "CPU Runtime API Changes").
- ~~`feme::cpu` supports only *uniform* groupshared accesses today, which
  excludes the `gl_LocalInvocationIndex`-indexed shared arrays that dominate
  real Vulkan compute shaders. See "Physical Device and Capabilities".~~
  (closed by roadmap R23: `feme::cpu::FunctionWidener` now widens a
  divergent groupshared index, load, store, and atomic into real
  vector-of-pointers/masked-gather-scatter operations rather than
  diagnosing them; see "Limits and features")
- Root constant lowering covers only one narrow binding shape, so covering
  Vulkan's advertised push-constant range is a multi-pass CPU-target change
  rather than a translation detail. See "Descriptor Model".

The FeMe-side prerequisites above, and this document's milestones, are
scheduled against the rest of FeMe in [Roadmap.md](Roadmap.md) (§1.9 and
§3.3).

## Summary

FeMe should provide a shared library, tentatively `libfeme_vulkan`, which
implements the Vulkan loader-driver interface and exposes one software
`VkPhysicalDevice`. The device has one universal queue family — compute-only
through V5, and `VK_QUEUE_GRAPHICS_BIT`-capable from V6 onward (see "Graphics
queue family" below); a single software device with one worker pool has no
independent graphics engine, so graphics support grows that one family rather
than adding a second. A compute or graphics pipeline imports the application's
SPIR-V with `feme::SPIRVImporter`, translates it to raised LLVM IR, and
compiles it with the FeMe CPU pipeline. A queue submission interprets
recorded command buffers, snapshots the bound pipeline and descriptor state
at each dispatch or draw, translates Vulkan descriptors into
`feme::cpu::FemeDescriptor` values, and invokes the compiled entry point(s).

The central architectural boundary is:

```mermaid
flowchart LR
    App[Vulkan application] --> Loader[Vulkan loader]
    Loader --> ICD[libfeme_vulkan]

    subgraph ICD[FeMe Vulkan ICD]
      API[Generated entrypoint dispatch]
      Objects[Vulkan objects and state]
      Queue[Queue executor]
      Compile[Pipeline compiler and cache]
      Translate[Descriptor and push-constant translation]
      API --> Objects
      Objects --> Queue
      Objects --> Compile
      Queue --> Translate
    end

    Compile --> Import[SPIR-V import and translation]
    Import --> CPU[FeMe CPU pipeline]
    CPU --> Kernel[Compiled CPU kernel]
    Translate --> ABI[FemeDispatchArgs]
    Queue --> Kernel
    ABI --> Kernel
```

The ICD owns Vulkan semantics. FeMe's CPU target continues to own shader
semantics. In particular, the CPU target must not acquire knowledge of
`VkDescriptorSet`, `VkBuffer`, queue submission, or Vulkan synchronization.

## Goals

- Load through the standard Khronos Vulkan loader using a driver manifest.
- Present a useful Vulkan physical device on Linux first — compute-only
  through V5, graphics from V6, ray tracing from V8.
- Accept Vulkan SPIR-V without translating through NIR, Gallium, or Mesa.
- Reuse FeMe's import, optimization, CPU lowering, runtime helper, and JIT/AOT
  infrastructure.
- Make all advertised limits, features, formats, and extensions truthful.
- **Reach full Vulkan 1.4 conformance**, covering compute, graphics and ray
  tracing, under the discipline in "Conformance Target" below.
- Support multiple devices, queues, and pipeline compilations without mutable
  process-global FeMe state.
- Coexist in one process with other installed Vulkan drivers, including other
  LLVM-based software drivers, because the loader loads every discovered ICD.
- Preserve a path to graphics support without designing a software rasterizer
  into the compute milestone.
- Make malformed SPIR-V and hostile Vulkan object sizes fail cleanly rather
  than becoming host memory corruption.

## Conformance Target

The target is **full Vulkan 1.4 conformance**: the mandatory `deqp-vk` list
for `VK_API_VERSION_1_4` running with zero `Fail` against a stock
(unpatched) CTS, on a device that advertises every mandatory feature, limit,
format and queue capability of Vulkan 1.0 through 1.4. That claim is not
compute-only in any of its three parts:

- **Compute.** The original V0–V5 surface, already the most complete part of
  this ICD.
- **Graphics.** A `VK_QUEUE_GRAPHICS_BIT` queue family with the full core
  raster pipeline behind it, including the optional-but-in-scope stages
  (tessellation, geometry, mesh/task) and layered/multiview rendering, plus
  WSI. Nothing in Vulkan 1.4 core lets a device claim the version while
  rejecting graphics: `VkPhysicalDeviceLimits`, the format table and the
  render-pass object model are all mandatory whether or not any queue is
  advertised as graphics-capable, and the mandatory CTS list exercises them.
- **Ray tracing.** `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`,
  `VK_KHR_ray_tracing_pipeline` and their dependency set
  (`VK_KHR_deferred_host_operations`, `VK_KHR_pipeline_library`, buffer
  device address) are *optional* extensions rather than part of the 1.4 core
  floor, so they are not required for a 1.4 submission. They are nonetheless
  in scope here: a software device whose whole purpose is a complete,
  deterministic reference implementation is not complete while the entire
  ray-tracing CTS reports `NotSupported`, and the CTS's own ray-tracing
  groups are the only conformance-grade tests that exist for the traversal
  and continuation machinery [FeMeGraphicsDesign.md](FeMeGraphicsDesign.md)
  designs. Their conformance criterion is the same one core uses: zero
  `Fail` in `dEQP-VK.ray_query` and `dEQP-VK.ray_tracing_pipeline` for
  exactly the extensions advertised.

Three rules keep the claim honest, and none of them is traded away for
schedule:

1. **Advertise only what passes.** No feature bit, extension name, queue
   capability or `apiVersion` is advertised before the CTS coverage behind
   it passes. The one deliberate, recorded violation of this rule — roadmap
   D0's `apiVersion` jump to 1.4 ahead of the 1.3/1.4 floor — is the reason
   [Roadmap.md](Roadmap.md) §1.9.3 exists, and it is not a precedent.
2. **Zero conformance claim until submission.** Until a mandatory CTS list
   passes in full, the driver reports a zero `VkConformanceVersion`, must not
   imply Khronos conformance in its device name, driver name, or
   documentation, and must not be distributed under a name that asserts a
   conformant Vulkan implementation.
3. **Measure, don't assume.** Every capability added for conformance carries
   its own before/after CTS measurement in
   [VulkanCTSReport.md](VulkanCTSReport.md); a group reporting zero failures
   because it is entirely `NotSupported` is a *gap*, not a result, once the
   capability it covers is in scope.

The gap between this target and what exists is inventoried in
[Vulkan14FeatureInventory.md](Vulkan14FeatureInventory.md) (the core
feature/limit/extension floor) and
[VulkanExtensionInventory.md](VulkanExtensionInventory.md) (every
`VK_KHR_*`/`VK_EXT_*` extension, with the in-scope ones distinguished from
the deliberate non-goals), and scheduled in [Roadmap.md](Roadmap.md) §1.9.

## Initial Non-Goals

These are non-goals for the *initial*, compute-only device (V0–V5).
Graphics, mesh shading, ray tracing, and WSI are all in scope — designed in
"Graphics, Presentation, and Window-System Integration" and scheduled as
V6–V8 — and nothing below is permanently excluded except where it says so.

- Graphics, ray tracing, mesh shading, and video queues, in V0–V5. Video
  queues are permanently out of scope; the rest are V6–V8.
- Window-system integration, surfaces, swapchains, and presentation (V8).
- Matching all lavapipe extensions or performance. The conformance target
  above is a *floor plus ray tracing*, not extension parity with another
  driver.
- Reusing Mesa's NIR, Gallium, llvmpipe, or common Vulkan runtime as a
  link-time dependency.
- Device group execution, sparse residency, protected memory, external
  memory, and external synchronization handles. Their *features* report
  false and their capability queries return empty or degenerate results, but
  the core entrypoints that carry them — `vkEnumeratePhysicalDeviceGroups`,
  `vkGetPhysicalDeviceSparseImageFormatProperties2`,
  `vkGetPhysicalDeviceExternalBufferProperties`, and their peers — are still
  implemented. An advertised core version may report a feature as
  unsupported; it may not omit a command. Each is optional for a 1.4
  submission, which is why each stays out of scope; if a mandatory CTS case
  is ever traced to one, that trace promotes it into scope rather than
  excusing the failure.

  **Deviation, found while re-scoping for conformance: the last clause is
  not true today.** ~~None of `vkEnumeratePhysicalDeviceGroups`,
  `vkGetDeviceGroupPeerMemoryFeatures`,~~ (closed for these two, roadmap
  H10c: both are now implemented, landed once roadmap H10b's own real
  `dEQP-VK.wsi.xcb.*` CTS re-run hit exactly the crash this bullet warns
  about -- a null loader dispatch-table entry -- directly, inside CTS's
  own `query_devgroup_present_capabilities`/`query_devgroup_present_modes`
  cases. ~~`vkGetImageSparseMemoryRequirements2` or
  `vkCreateSamplerYcbcrConversion`/`vkDestroySamplerYcbcrConversion`~~
  (closed, roadmap L236(a): `vkGetImageSparseMemoryRequirements(2)` now
  always reports zero sparse requirements -- spec-legal and correct since
  no image this ICD creates can ever carry a sparse-residency creation
  flag, Image.cpp's `isValidImageShape` -- and `vkQueueBindSparse`
  (core 1.0, not 1.1, but the same "null dispatch entry" failure mode)
  honors its ordinary queue submission-order/semaphore/fence contract
  with no real memory-bind logic behind it, for the identical reason;
  `vkCreateSamplerYcbcrConversion`/`vkDestroySamplerYcbcrConversion`
  originally landed as metadata-only objects. The 2026-12-05 follow-up
  adds immutable sampler/view conversion snapshots and real sampled
  conversion for the two mandatory 8-bit 4:2:0 formats.
  Still true for the rest of this list:
  `vkGetPhysicalDeviceExternal{Buffer,Fence,Semaphore}Properties`,
  ~~`vkGetPhysicalDeviceImageFormatProperties2`~~ (implemented by the
  YCbCr follow-up, including combined descriptor counts and host-copy
  performance outputs; external-image handle queries remain unsupported),
  `vkGetPhysicalDeviceSparseImageFormatProperties2` is
  implemented — each is a core 1.1 command, and an unimplemented one is a
  null loader dispatch-table entry, i.e. a crash rather than the truthful
  degenerate answer this bullet promises. [Roadmap.md](Roadmap.md)
  §1.9.10's K1 is the row that closes the remainder, and it is P0 for
  exactly that reason.

  **Second deviation, roadmap H12 (§1.9.7):** sparse residency's and
  protected memory's own *feature bits* (`sparseBinding`/
  `sparseResidency*`/`protectedMemory`) no longer stay permanently false by
  this bullet's own original reasoning -- H12's decision on which large
  optional extension groups stay out of scope for this effort promotes
  both into scope, leaving `video` as the sole permanently-out-of-scope
  group this bullet still governs. See Roadmap.md's H27 (sparse resources)
  and H28 (protected memory) for the breakdown rows that will implement
  each feature for real; device group execution and external memory/
  synchronization remain out of scope, unaffected by H12's decision.
- Images, sampling, and samplers in the first executing milestone. These are
  required for broader Vulkan compute compatibility, but FeMe's current CPU
  resource runtime is buffer-oriented and deliberately does not implement
  sampling.

## Mandatory YCbCr sampling

`samplerYcbcrConversion` now reports true in both its dedicated and Vulkan
1.1 feature structures. Supported formats are
`VK_FORMAT_G8_B8R8_2PLANE_420_UNORM` and
`VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM`, restricted to 2D, one mip,
one array layer and one sample. Their packed allocation stores full-sized
8-bit luma followed by half-width/half-height chroma: interleaved Cb/Cr
for two planes, separate Cb and Cr for three. Plane-local layout queries,
buffer/image transfers, image copies and compatible plane-view descriptors
use those plane offsets, pitches and texel widths.

Conversion objects own complete creation state with no retained `pNext`.
Samplers and views snapshot it, independent of chain ordering or the
conversion object's later lifetime. At descriptor preparation, a converted
view reconstructs one chroma sample per 2x2 luma group and materializes an
owned RGBA32-float image. Conversion applies logical `(Cr,Y,Cb,A)` component
mapping before full/narrow range expansion and RGB/YCbCr identity or
BT.601/709/2020 conversion. RGB results are not artificially clamped.
Prepared decoded storage survives execution; decoding errors propagate
through resource preparation to compute and graphics command execution.

This intentionally reuses the existing decoded-image descriptor bridge
instead of changing the sampling runtime ABI. A converted image consumes
one combined descriptor, matching image-format-query2 and Vulkan 1.4 limits.
Only nearest filtering and cosited, always-explicit reconstruction are
advertised. Midpoint/linear reconstruction, separate reconstruction filters,
disjoint binding, array-image extensions, additional formats, storage and
host-image-transfer capability bits remain unsupported. Complete reachable
CTS coverage validates this bounded implementation; it is not a certification
or extension-parity claim.

## Reference Model and Research Conclusions

There are two distinct interfaces to reproduce from lavapipe's position in the
stack:

1. The Vulkan loader-driver interface: discovery, interface negotiation,
   proc-address lookup, and dispatchable object layout.
2. Vulkan device behavior: object lifetime, memory, descriptors, pipeline
   creation, command recording, queue execution, and synchronization.

The first is comparatively small but exacting. The Khronos loader requires a
JSON driver manifest and discovers entrypoints through
`vk_icdGetInstanceProcAddr`. Modern drivers negotiate a loader-driver interface
version with `vk_icdNegotiateLoaderICDInterfaceVersion`. Driver-created
dispatchable handles (`VkInstance`, `VkPhysicalDevice`, `VkDevice`, `VkQueue`,
and `VkCommandBuffer`) are pointers to regular structures whose first field is
reserved for loader dispatch data and is initialized with the loader magic.
These requirements are separate from the Vulkan specification itself.

Lavapipe demonstrates a useful high-level split: Vulkan objects and recorded
commands live in a Vulkan frontend; pipeline compilation lowers SPIR-V into the
backend's shader representation; queue execution interprets commands and drives
the software backend. FeMe should preserve that split, but replace the
NIR/Gallium/llvmpipe path with FeMe's SPIR-V importer and CPU target.

Mesa's common Vulkan runtime is a valuable implementation reference, especially
for generated entrypoints, object bases, allocation callbacks, command pools,
and synchronization. Directly depending on it is not proposed: it is an
internal Mesa library, would make FeMe's LLVM subproject depend on a second
source tree and build system, and would not remove the FeMe-specific pipeline,
descriptor, and execution work.

Primary references:

- [Vulkan loader-driver interface](https://github.com/KhronosGroup/Vulkan-Loader/blob/main/docs/LoaderDriverInterface.md)
- [Vulkan specification](https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html)
- [Vulkan-Headers and `vk.xml`](https://github.com/KhronosGroup/Vulkan-Headers)
- [Mesa lavapipe source](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/gallium/frontends/lavapipe)
- [Mesa common Vulkan runtime](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/vulkan/runtime)
- [LLVMpipe overview](https://docs.mesa3d.org/drivers/llvmpipe.html)

## Project and Library Boundaries

The proposed source layout is:

```text
feme/
  include/feme/Vulkan/            Public embedding and test interfaces, if any
  lib/Vulkan/                     FeMeVulkanCore: ICD objects, entrypoints,
                                   and queue execution
  tools/feme-vulkan/               The loader-facing feme_vulkan shared object
  tools/feme-vulkan-loader-smoke/ Tiny client used by the lit tests below
  test/Vulkan/                    Lit tests with small Vulkan clients
  unittests/Vulkan/               Object, descriptor, and synchronization tests
  share/vulkan/icd.d/             Configured development manifest template
```

The ICD is an optional FeMe component because a Vulkan SDK may not be present
in every LLVM build. Configuration should accept an installed Vulkan SDK (via
CMake's `find_package(Vulkan)`) and build `libfeme_vulkan` only when explicitly
enabled. The driver should depend on the Vulkan headers, FeMe, LLVM, MLIR, and
platform thread/dynamic-library support, but not on the Vulkan loader library
at runtime. Test clients link to the loader.

The Vulkan SDK would be FeMe's first external dependency of any kind: FeMe is
built in-tree only and currently has no optional external packages. The
configuration surface, the CI coverage for the disabled path, and the version
floor for `vk.xml` are therefore new project-wide obligations, not a reuse of
an existing pattern.

Vulkan entrypoint declarations and lookup tables should be generated from
`vk.xml`. Hand-maintaining hundreds of command names, aliases, core-version
promotions, and extension guards is error-prone even when only a subset is
implemented. The generated table maps supported names to ICD functions and
returns null for unsupported extension commands.

### Process Coexistence and Symbol Visibility

The Vulkan loader loads *every* discovered ICD into the application process, so
on a normal Linux desktop `libfeme_vulkan.so` is loaded alongside Mesa drivers
that link their own copy of LLVM. Two LLVM copies in one address space is a
known failure mode: duplicate `cl::opt` registration aborts at load time,
`ManagedStatic` and target-registry state collide, and RTTI/exception type
identity diverges. This is a hard requirement on the ICD, not a packaging
preference.

The driver must therefore:

- Link LLVM and MLIR statically, never against `libLLVM.so`/`libMLIR.so`, and
  never be opened with `RTLD_GLOBAL`.
- Build with `-fvisibility=hidden -fvisibility-inlines-hidden` and a linker
  symbol-export list (a version script on ELF, `-exported_symbols_list` on
  Darwin, a module-definition file on Windows -- see
  `LLVM_EXPORTED_SYMBOL_FILE`/`add_llvm_symbol_exports()`) that exports only
  the loader-facing `vk_icd*` symbols plus the legacy `vkGetInstanceProcAddr`
  alias. No LLVM, MLIR, or FeMe symbol may be dynamically exported.
- Register no `llvm::cl` option from any code reachable in the ICD, and perform
  LLVM's process-global target initialization exactly once under a
  `std::once_flag` during `vkCreateInstance`. FeMe itself has no process-global
  mutable state; LLVM's target registry does.
- Be verified by a test that runs a client with both the FeMe manifest and a
  system driver manifest visible, and by a link-time check that the exported
  dynamic symbol set matches the export list exactly.

## Loader Integration

The initial Linux manifest is generated with the built shared library's path:

```json
{
  "file_format_version" : "1.0.1", "ICD" : {
    "library_path" : "/path/to/build/lib/libfeme_vulkan.so",
                     "api_version" : "1.1.0",
                                     "is_portability_driver" : false
  }
}
```

The build-tree manifest uses an absolute path into the build directory; a bare
soname only resolves after installation into a loader search path. Two
manifests are configured: a development one for `VK_DRIVER_FILES` and an
installed one for the packaging path.

The exact advertised API version is selected during implementation from the
core command and CTS coverage actually achieved; `1.1.0` above is illustrative,
not a commitment. Vulkan has no pre-1.0 profile in which mandatory core
functionality can simply be omitted, so the early milestones below are
development checkpoints, not complete Vulkan implementations. Development
runs select the build-tree manifest with `VK_DRIVER_FILES`.

The library provides or makes queryable:

- `vk_icdNegotiateLoaderICDInterfaceVersion`
- `vk_icdGetInstanceProcAddr`
- `vk_icdGetPhysicalDeviceProcAddr`
- `vkGetDeviceProcAddr`
- Global commands needed before an instance exists, including instance version
  and extension enumeration

Supporting loader-driver interface version 7 is preferred. Exporting the
traditional ICD symbols as well as making them queryable retains compatibility
with older loaders at little cost.

Every dispatchable object starts with `VK_LOADER_DATA` from `vk_icd.h` and is
initialized with `set_loader_magic_value`. Non-dispatchable handles are typed
pointers internally on 64-bit hosts. A generated handle-cast layer keeps Vulkan
C handles out of the C++ implementation details.

## Object Model

All objects use the application's `VkAllocationCallbacks` when supplied. A
small common header stores object type, owning device or instance, allocator,
and debug name. Destruction validates no state in release builds; Vulkan's
externally synchronized lifetime rules remain the application's obligation.

| Vulkan object | FeMe ICD responsibility |
|---|---|
| `VkInstance` | Enabled instance extensions, allocator, one physical device |
| `VkPhysicalDevice` | Immutable properties, limits, memory types, queue families |
| `VkDevice` | Enabled features/extensions, queues, compiler service, worker pool |
| `VkQueue` | Ordered submission stream and synchronization state |
| `VkDeviceMemory` | Host allocation, size, memory type, map state |
| `VkBuffer` | Size/usage plus a bound memory range |
| `VkShaderModule` | Validated owned SPIR-V bytes or words |
| `VkDescriptorSetLayout` | Immutable binding metadata and compact slot layout |
| `VkPipelineLayout` | Ordered set layouts and push-constant ranges |
| `VkDescriptorPool` | Accounting and storage ownership for descriptor sets |
| `VkDescriptorSet` | Mutable descriptor records in layout-defined slots |
| `VkPipeline` | Immutable compiled compute kernel and binding map |
| `VkPipelineCache` | Serialized FeMe compilation artifacts keyed by pipeline inputs |
| `VkCommandPool` | Allocator and reset domain for command buffers |
| `VkCommandBuffer` | Append-only typed command stream while recording |
| `VkQueryPool` | Result storage and availability state per query |
| Fence/semaphore/event | Host synchronization state with condition-variable backing |
| `VkPrivateDataSlot` | Opaque per-(object handle) `uint64_t` map, self-contained (roadmap E10) |

`VkQueryPool` is listed because `vkCreateQueryPool`, `vkCmdResetQueryPool`,
`vkCmdBeginQuery`/`vkCmdEndQuery`, `vkCmdWriteTimestamp`,
`vkCmdCopyQueryPoolResults`, and `vkGetQueryPoolResults` are core commands. A
compute-only device with zero `timestampValidBits` still has to implement the
object and the commands; timestamp queries may write zero and pipeline
statistics may be reported unsupported, but the pool cannot be absent.

`VkImage`, image views, samplers, and WSI objects are not created until their
features are implemented and advertised. Until then, `vkCreateImage` fails
cleanly rather than returning a half-initialized object.

`VkPrivateDataSlot` (roadmap E10, `VK_EXT_private_data`/core 1.3
`privateData`) lives in its own `PrivateData.{h,cpp}`, entirely
self-contained: it never dereferences the `(VkObjectType, object handle)`
pair it is keyed on, so it has no dependency on any other object's own
lifetime or representation, unlike every other row in the table above.

## Physical Device and Capabilities

The ICD exposes one CPU physical device.

### Device identity

`vendorID`, `deviceID`, and the `VkDriverId` reported through
`VkPhysicalDeviceDriverProperties` are ecosystem-visible identifiers, not free
fields. Applications, engines, and driver allowlists key behavior off them, so
inventing values collides with real vendors. The driver must either use a
Khronos-registered `VkDriverId` and a registered vendor ID, or, until one is
allocated, set `vendorID` to the Khronos-reserved implementation-defined form
described by the specification and report `VK_DRIVER_ID_MAX_ENUM` rather than
impersonating another driver. Roadmap C5 makes these fields queryable through
`VkPhysicalDeviceDriverProperties`/`VkPhysicalDeviceVulkan12Properties` with
non-empty identifying strings and a truthful zero `VkConformanceVersion`, but
obtaining a registered `VkDriverId` remains an explicit prerequisite for
distributing the driver.

The device UUID and pipeline cache UUID must be deterministic for the FeMe ABI
version, LLVM version, target triple, host CPU feature policy, selected wave
size, and driver build. Cache identity must change whenever any of those can
change generated code or serialized data.

### Queue families

The first queue family exposes `VK_QUEUE_COMPUTE_BIT` and
`VK_QUEUE_TRANSFER_BIT`, and -- since V6 -- `VK_QUEUE_GRAPHICS_BIT` as well
(see "Graphics queue family" below for the rule that gates it). Queue count
should be small and truthful; one queue is sufficient for the first
milestone. Timestamp valid bits are zero until query timestamps are
implemented. Graphics does not add a second family.

Roadmap C7 ("Queue family capability combinations") added two more,
narrower families: a `VK_QUEUE_TRANSFER_BIT`-only family and a
`VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT`-only family (both excluding
`VK_QUEUE_GRAPHICS_BIT`). Several mandatory `dEQP-VK` cases require a queue
that excludes graphics (and, for the first of the two, compute as well),
which no single universal family can ever satisfy by construction. Unlike
"Expose a separate graphics queue family" below, neither of these invents
an independent execution engine that does not exist: each only *restricts*
what one logical submission queue promises to accept, and FeMe's single
worker pool can honor that restriction regardless of how many queue
families a caller sees. `feme::vulkan::PhysicalDeviceInfo::NumQueueFamilies`
(currently 3) and `QueueFamilies` are the source of truth; every command
that used to hardcode "queue family index 0 is the only one" now checks
against that count instead.

Roadmap F1 (`VK_KHR_global_priority`/`globalPriorityQuery`) reuses this same
"restrict, don't invent an engine" reasoning for scheduling priority rather
than queue capability: every queue family's `VkQueueFamilyGlobalPriority
Properties` reports the full mandatory priority list (`LOW`, `MEDIUM`,
`HIGH`, `REALTIME`, ascending) as supported, since FeMe's single worker
pool has no real OS-level scheduling priority to raise or lower in the
first place -- there is nothing for a narrower family to restrict here, so
unlike the two families above, no new family was needed. A
`VkDeviceQueueGlobalPriorityCreateInfo` chained at `vkCreateDevice` is a
no-op for the same reason.

### Subgroup size

Core Vulkan 1.1 requires a single `VkPhysicalDeviceSubgroupProperties::subgroupSize`
for the whole device. FeMe's wave size is a compile-time constant chosen per
compilation from `{
  4, 8, 16, 32, 64, 128}`. The driver must therefore pin one
wave size device-wide, derive it from the host SIMD width once at physical
device initialization, report it as `subgroupSize`, and fold it into the device
and pipeline cache UUIDs.

Roadmap E7 adds the permissible per-pipeline exception this section
originally deferred: `VK_EXT_subgroup_size_control`/`subgroupSizeControl` +
`computeFullSubgroups` are now implemented. A `VkPipelineShaderStage
RequiredSubgroupSizeCreateInfo` chained onto a compute pipeline's stage
overrides that pipeline's own compiled wave size to any power-of-two value
in `[minSubgroupSize, maxSubgroupSize]` (`feme::cpu::MinWaveSize`/
`MaxWaveSize`, `4`/`128`) -- `Pipeline.cpp`'s `compileComputePipeline`
forwards it to `feme::cpu::JITOptions::WaveSize`, already validated by
`feme::cpu::resolveWaveSize`'s existing power-of-two/range check, so no new
validation logic was needed. `VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_
FULL_SUBGROUPS_BIT`'s "every subgroup is fully populated" promise is honored
by rejecting pipeline creation outright when the workgroup's local size in
X is not a multiple of the resolved subgroup size, the only way this CPU
target's SIMD-widened dispatch could otherwise guarantee it. Per-pipeline
overrides are compute-only (`requiredSubgroupSizeStages ==
VK_SHADER_STAGE_COMPUTE_BIT`); no other stage's pipeline creation consults
one yet.

`subgroupSupportedStages` is compute-only, and `subgroupSupportedOperations`
starts at `VK_SUBGROUP_FEATURE_BASIC_BIT` and grows only as
`feme::cpu::WaveLoweringPass` coverage is demonstrated by tests. Roadmap C5
closes the object-model contradiction where `VkPhysicalDeviceSubgroupProperties`
reported `BASIC_BIT` but the promoted `VkPhysicalDeviceVulkan11Properties`
chain left `subgroupSupportedOperations` zeroed: both query paths now report
the same truthful baseline.

### Limits and features

Properties and limits are implementation contracts, not aspirational values.
In particular:

- `maxComputeWorkGroupInvocations` is bounded by FeMe's supported wave/group
  lowering and practical stack/groupshared limits.
- `maxComputeWorkGroupSize` and `maxComputeWorkGroupCount` must be checked both
  at pipeline creation and dispatch.
- ~~`maxComputeSharedMemorySize` cannot be advertised at the core-required
  minimum until FeMe's groupshared lowering supports *divergent* accesses.
  Today `feme::cpu` accepts only uniform groupshared indices and diagnoses
  anything else, which excludes the `gl_LocalInvocationIndex`-indexed shared
  arrays that most Vulkan compute shaders use. A shader that uses shared memory
  divergently must fail pipeline creation with a clear diagnostic until that
  lands; the advertised limit stays at whatever the driver can actually honor
  for the advertised core version, which means the divergent path is a
  prerequisite for claiming that version at all.~~ (closed by roadmap R23 --
  a divergent groupshared index, load/store, and atomic all lower correctly
  now, see the "Summary" note above -- so V2 raises
  `maxComputeSharedMemorySize` from the core-required minimum to 32768
  bytes, a value every `feme::cpu` groupshared allocation this milestone's
  host stack/heap can actually satisfy)
- `minMemoryMapAlignment`, `minStorageBufferOffsetAlignment`,
  `minUniformBufferOffsetAlignment`, `minTexelBufferOffsetAlignment`,
  `maxStorageBufferRange`, `maxUniformBufferRange`, and `nonCoherentAtomSize`
  must match the host allocator's real guarantees and the descriptor
  translation's real range checks, not the specification minima copied
  verbatim.
- Descriptor limits reflect the maximum safely representable heap and the
  allocation-overflow checks in the runtime, while still meeting every minimum
  required by the advertised core version.
- The four core descriptor-array dynamic-indexing features are advertised for
  uniform buffers, sampled images, storage buffers and storage images.
  SPIR-V access chains preserve the runtime descriptor index independently
  of buffer-data offsets or image-array layers. CPU resource lowering resolves
  it against the bound class-specific heap range with bounds and overflow
  checks. These core features do not imply non-uniform indexing support.
- `shaderInt8`/`shaderInt16` and the 8/16-bit storage-buffer and
  uniform-and-storage-buffer features are advertised independently of
  narrow push-constant storage. Byte vectors use exact-byte scalar resource
  helpers. Buffer conversion preserves declared offsets and strides,
  including scalar-layout gaps, padded matrix columns and runtime-array
  structs ending in vec3.
  Wider integer shift amounts are truncated to the operand width before
  the existing poison-avoiding clamp.
- `vulkanMemoryModel` and `vulkanMemoryModelDeviceScope` use the CPU's
  coherent address space, existing workgroup scheduling and scoped fences.
  Scalar 32-bit atomic resource loads/stores retain atomicity through the
  sequentially consistent runtime RMW helpers rather than ordinary access
  helpers. Storage-image visibility fences precede reads and availability
  fences follow writes; scope arguments remain separate from sample indexes.
  Nested byte-array members remain data, not synthetic layout padding.
  Availability/visibility chains remain unadvertised.
- `shaderFloatControls2` is advertised consistently in dedicated and Vulkan
  1.4 aggregate queries after complete compute/graphics family verification.
  Default strict arithmetic and per-result fast-math permissions retain
  signed-zero, infinity and NaN behavior. Function-parameter permissions
  survive SPIR-V import and binary round trips; lowering may conservatively
  omit optional optimization permissions. Modf preserves fractional signs
  and returns signed zero for infinite inputs; asinh preserves negative
  infinity. Numeric extrema choose the numeric operand for signaling as
  well as quiet NaNs. Packed half-vector accesses through scalar stage
  slots preserve the declared slot width instead of adding components.
  Float64, denormal and rounding-mode properties remain independently gated.
- `maxPushConstantsSize` meets the core-required minimum. The driver is not
  considered core-complete until SPIR-V push constants and the CPU root
  constant path implement that advertised range; `feme::cpu`'s root constant
  lowering covers only one narrow binding shape today (see "Push constants"
  below).
- Robust buffer access is advertised only when the descriptor helper path
  enforces the Vulkan-required behavior for every supported buffer operation.
  Advertising it false does *not* relax bounds enforcement; see "Error Handling
  and Security".
- `robustImageAccess` is advertised consistently through the dedicated image
  robustness and aggregate Vulkan 1.3 feature queries. The CPU image helpers
  check view-relative mip, coordinate, layer and sample bounds before access,
  producing defined out-of-range read/atomic results and discarding invalid
  writes.
  This matches the already-advertised default pipeline image robustness;
  it does not advertise the stronger robustness2 feature set.
- Features involving images, atomics, subgroup operations, 8/16/64-bit types,
  variable pointers, or physical storage buffer addresses are independently
  gated by importer and CPU-lowering coverage.

**Status (roadmap C6, "Mandatory 1.2 features and limits"):** closed, with
one deliberate exception. `hostQueryReset` (`vkResetQueryPool` already
existed), `uniformBufferStandardLayout`/`separateDepthStencilLayouts`
(neither restriction they relax was ever enforced), and
`shaderSubgroupExtendedTypes`/`subgroupBroadcastDynamicId` (typed CPU
subgroup lowering implements the advertised operation set; subgroup
properties independently gate operation families) are now advertised, each
through both its
dedicated feature struct and the aggregate `VkPhysicalDeviceVulkan12Features`
chain. `maxMemoryAllocationSize` (mirrors the real memory heap size),
`maxPerSetDescriptors`, `maxMultiviewViewCount`/`maxMultiviewInstanceIndex`,
and `maxTimelineSemaphoreValueDifference` (`UINT64_MAX`: a timeline
semaphore's counter is a plain in-memory `uint64_t` compare with no lower
implementation-side cap) are raised to or above their required minimums in
both their dedicated properties structs and the promoted
`VkPhysicalDeviceVulkan11Properties`/`VkPhysicalDeviceVulkan12Properties`
chains, fixing the `vkGetPhysicalDeviceFeatures2`/`Properties2`-versus-
promoted-struct disagreement `dEQP-VK.api.info.vulkan1p2_*_consistency`
checks for each. **`multiview` is now advertised (roadmap H2)**:
`vkCreateFramebuffer` accepts `layers > 1` and `vkCreateRenderPass`/
`vkCreateRenderPass2` accept a nonzero `viewMask`
(`VkRenderPassMultiviewCreateInfo`/`VkRenderPassCreateInfo2`), each set
view bit running the bound pipeline once and writing that bit's own
attachment array layer (`CommandBuffer.cpp`'s `runDraw`) -- see
"Render passes and dynamic rendering"'s own updated status note below.
The `maxMultiviewViewCount`/`maxMultiviewInstanceIndex`
properties still only report their required minimum (6 / 2^27-1): nothing
about this ICD's per-view draw loop imposes a lower cap, but nothing
raises one above that floor either. See `feme/lib/Vulkan/
PhysicalDeviceInfo.h`'s field comments and `EntryPoints.cpp`'s
`fillFeatures2Chain`/`fillProperties2Chain` case comments for the full
per-field reasoning.

The driver reports no device extension merely because Vulkan-Headers declares
it. Each extension has an implementation owner and a focused test before it is
enumerated. The enumerated set lives in one place --
`feme::vulkan::getSupportedDeviceExtensions`, mirrored by
`feme/utils/vk_gen_entrypoints.py`'s `SUPPORTED_EXTENSIONS`, which is what
makes an extension's commands resolvable at all -- and `vkCreateDevice`
refuses to enable anything outside it. V6 adds the first entry,
`VK_KHR_dynamic_rendering`; roadmap C4c adds the second,
`VK_EXT_extended_dynamic_state` (see "Graphics pipeline state"'s dynamic
state row and FeMeGraphicsDesign.md's own status note); roadmap E3 adds the
third, `VK_KHR_synchronization2` -- an exception to the "mirrored by
`SUPPORTED_EXTENSIONS`" rule just above, since its six commands are already
core, non-`KHR`-suffixed `VK_VERSION_1_3` entries `vk_gen_entrypoints.py`'s
`CORE_FEATURES` already resolves (like `VK_KHR_copy_commands2` before it,
roadmap D0); it is listed here purely so `vkCreateDevice` accepts the name
itself, which `dEQP-VK.synchronization2`'s own multi-queue/custom-device
cases enable explicitly regardless of the advertised `apiVersion` (see
"Roadmap E3: measured impact" in VulkanCTSReport.md). Roadmap E5 and E6 add
`VK_KHR_maintenance5`/`VK_KHR_maintenance6` the same way, for the same
"CTS enables it by name regardless of `apiVersion`" reason. Roadmap E8 adds
the sixth, `VK_KHR_shader_integer_dot_product`, again for that same
reason (`dEQP-VK.spirv_assembly.instruction.compute`'s own integer-dot-
product tests enable it by name).

**Status (roadmap D1, "An accurate 1.3/1.4 mandatory-feature/limit/
extension inventory"):** the audit itself is done; closing what it found is
in progress. [Vulkan14FeatureInventory.md](Vulkan14FeatureInventory.md) is
the generated checklist (`feme/utils/vk_gen_feature_inventory.py`, reading
`vk.xml` directly the same way `vk_gen_entrypoints.py` already resolves
`CORE_FEATURES` transitively) for the mandatory 1.3/1.4 floor specifically;
[VulkanExtensionInventory.md](VulkanExtensionInventory.md) is the same idea
at the full `VK_KHR_*`/`VK_EXT_*` extension scope, mandatory or not (roadmap
E27/E28's own session). Of 1.3/1.4's 36 mandatory feature bits,
`dynamicRendering` (roadmap E1: now reported through both its pre-promotion
`VK_KHR_dynamic_rendering` feature struct and the aggregate
`VkPhysicalDeviceVulkan13Features` struct), `synchronization2` (roadmap
E3: `CommandBuffer.cpp`/`Sync.cpp`, likewise reported through both its
pre-promotion `VkPhysicalDeviceSynchronization2Features` struct and the
aggregate struct), and `maintenance4` (roadmap E4:
`vkGetDeviceBufferMemoryRequirements`/`vkGetDeviceImageMemoryRequirements`/
`vkGetDeviceImageSparseMemoryRequirements` in Buffer.cpp/Image.cpp,
likewise reported through both its own dedicated
`VkPhysicalDeviceMaintenance4Features` struct and the aggregate struct),
and `maintenance5` (roadmap E5: a `VkRenderingAttachmentInfo::imageView ==
VK_NULL_HANDLE` color slot is skipped rather than rejected
(RenderPass.h/CommandBuffer.cpp), `VK_FORMAT_A8_UNORM`/
`A1B5G5R5_UNORM_PACK16` (Format.cpp), and `vkCmdBindIndexBuffer2`
(CommandBuffer.cpp), likewise reported through both its own dedicated
`VkPhysicalDeviceMaintenance5FeaturesKHR` struct and the aggregate struct),
and `maintenance6` (roadmap E6: `vkCmdBindDescriptorSets2`/
`vkCmdPushConstants2` (CommandBuffer.cpp), pure argument-shape wrappers
around `vkCmdBindDescriptorSets`/`vkCmdPushConstants`'s own recording,
likewise reported through both its own dedicated
`VkPhysicalDeviceMaintenance6Features` struct and the aggregate struct;
`vkCmdPushDescriptorSet2` remains unimplemented, deferred to roadmap F12's
`pushDescriptor` groundwork), and `subgroupSizeControl` (roadmap E7:
`Pipeline.cpp`'s `compileComputePipeline` honors a chained
`VkPipelineShaderStageRequiredSubgroupSizeCreateInfo` and
`VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT`, likewise
reported through both its own dedicated
`VkPhysicalDeviceSubgroupSizeControlFeatures` struct and the aggregate
struct) are genuinely implemented; and `shaderIntegerDotProduct` (roadmap
E8: `spirv.SDot`/`spirv.UDot`/`spirv.SUDot` and their `*AccSat`
counterparts now have real `spirv`->`llvm` conversion patterns
(SPIRVToLLVMPatterns.cpp), likewise reported through both its own
dedicated `VkPhysicalDeviceShaderIntegerDotProductFeatures` struct and the
aggregate struct; none of the 36 `integerDotProduct*Accelerated` limit
bits follow from this -- this CPU target runs the lowering as an ordinary
multiply-add sequence, not a hardware-accelerated one, so every one stays
a truthful `VK_FALSE`, both in the dedicated
`VkPhysicalDeviceShaderIntegerDotProductProperties` struct and the
aggregate one) is genuinely implemented too; and
`pipelineCreationCacheControl` (roadmap E9:
`vkCreateComputePipelines`/`vkCreateGraphicsPipelines` (Pipeline.cpp/
GraphicsPipeline.cpp) honor `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_
REQUIRED_BIT`, and `vkCreatePipelineCache` (Pipeline.cpp) honors
`VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT` by locking
`PipelineCache`'s internal tables unless that bit was set, likewise
reported through both its own dedicated
`VkPhysicalDevicePipelineCreationCacheControlFeatures` struct and the
aggregate struct) is genuinely implemented as well;
`pushDescriptor`, and the rest are all confirmed unimplemented, not merely
unaudited. Roadmap E2 wires the promoted `...Properties` struct's
`vkGetPhysicalDeviceProperties2` case for both versions, enumerating every
one of the 70 mandatory limit fields as the conservative, honest `0`/
`VK_FALSE`/`nullptr` a still-unimplemented capability requires -- every
field is cross-checked by `dEQP-VK.api.info.vulkan1p3`/`vulkan1p4.
property_extensions_consistency` against its own dedicated,
pre-promotion extension struct (none of which has its own
`Properties2` case yet), so each field's own later row raises it only
once that row also adds the matching dedicated-struct case (see the
inventory doc's own "Findings"). Of 39 extensions `vk.xml` records as
promoted into 1.3 or 1.4, only the seven now listed above are
implemented. See the inventory doc's own "Findings" for the full
breakdown and Roadmap.md's D1/E1/E2/E3/E6/E8/E9 rows.

## Shader and Pipeline Compilation

### Input and specialization

`vkCreateShaderModule` copies the SPIR-V and performs cheap structural checks.
Full validation and translation occur at compute pipeline creation, when the
entrypoint, specialization constants, and pipeline layout are known.

Specialization constants must be applied before FeMe lowers SPIR-V to LLVM IR.
In general the implementation should use SPIR-V/MLIR structured APIs rather
than patching binary words, but two narrowly-scoped exceptions exist because
`mlir::spirv::deserialize` itself has no notion of specialization at all --
every specialization constant it encounters is folded to that constant's own
module-declared *default* value, with no structured way to plug in the real
override afterwards for anything the deserializer resolves at import time
(roadmap L7p):

- `feme::vulkan::patchSpecializationConstants` (`SpecializationPatch.h`/
  `.cpp`) applies the real `VkSpecializationInfo` overrides directly to a
  private copy of the shader module's own `OpSpecConstant` literal words,
  before the module is handed to `SPIRVImporter`/`mlir::spirv::deserialize`
  at all. This is what lets any specialization-constant-dependent value the
  deserializer itself resolves at import time -- most notably an
  `OpTypeArray` length derived from a spec-constant expression (roadmap
  L7k's own `resolveConstantArrayLength`) -- see the real, pipeline-
  specialized value rather than the module's compile-time default. Without
  this, a groupshared array sized by e.g. `gl_WorkGroupSize.x *
  gl_WorkGroupSize.y * gl_WorkGroupSize.z` is allocated using the default
  workgroup size baked into the shader rather than the one the real
  dispatch actually uses, which silently under-allocates whenever a real
  `VkSpecializationInfo` requests a larger group size than the shader's own
  default -- a real stack-buffer-overflow crash roadmap L7p's own session
  root-caused and fixed this way.
- `feme::vulkan::GroupSize.h`'s own scanner (`resolveComputeGroupSize`)
  separately re-derives the resolved thread-group size directly from the
  raw SPIR-V words after specialization, since `mlir::spirv::deserialize`
  cannot preserve a `BuiltIn` decoration applied to an
  `OpSpecConstantComposite` through deserialization at all (see that
  header's own comment) -- no amount of pre-import word patching fixes
  this second, independent limitation, since the composite's `BuiltIn`
  decoration itself is simply dropped by the generic decoration-processing
  path regardless of the constituent scalars' own values.

The selected entrypoint and its execution modes determine the thread-group
size, and both of the specification's mechanisms for a specializable group
size must be handled before the CPU pipeline resolves group dimensions:

- The `LocalSizeId` execution mode, whose operands are specialization constant
  ids.
- The deprecated `BuiltIn WorkgroupSize` decoration applied to a
  specialization-constant composite. This is what glslang emits by default and
  is therefore the common case in practice, not the rare one. When present it
  overrides `LocalSize`.

After specialization, the resolved group size is validated against
`maxComputeWorkGroupSize` and `maxComputeWorkGroupInvocations` at pipeline
creation.

(roadmap H88) A mesh or task entry point's group size is resolved and
stamped onto its compiled entry point the same way, by
`GraphicsPipeline.cpp`'s `compileGraphicsStage` -- not just consulted for
`maxMeshWorkGroupSize`/`maxTaskWorkGroupSize` validation, which is a
separate, additional check that stage's own `validateMeshOrTaskGroupSize`
performs against the module's own un-specialized default (mirroring the
compute path's own `maxComputeWorkGroupSize` check happening independently
of the stamped, specialized value it later compiles with).

### Compilation flow

```mermaid
flowchart TD
    SM[VkShaderModule SPIR-V] --> Validate[Validate module, stage, entrypoint]
    Spec[Specialization constants] --> Specialize[Apply specialization]
    Layout[VkPipelineLayout] --> Bindings[Build set/binding translation map]
    Validate --> Specialize
    Specialize --> Import[SPIRVImporter]
    Import --> Convert[SPIR-V dialect to raised LLVM IR]
    Bindings --> Convert
    Convert --> Check[Check supported operations and resources]
    Check --> Lower[FeMe CPU pipeline]
    Lower --> JIT[ORC compile reusable kernel]
    JIT --> Pipe[Immutable VkPipeline]
```

The pipeline owns a compiler result rather than a `JITEngine` tied to one
dispatch. The result contains:

- A callable CPU entrypoint with lifetime tied to the compiled code object.
- Resolved workgroup size and wave size.
- Groupshared size and alignment.
- `ResourceInfo` plus a Vulkan `(set, binding, array element)` to physical
  FeMe heap-slot map.
- Push-constant byte ranges used by the shader.
- A strong cache key and optional serializable object-code payload.

Compilation may run concurrently for independent pipelines. A `feme::Context`
is not thread-safe, so each concurrent compile needs its own; immutable cache
entries and target configuration may be shared. Context *ownership* outlives
the compile, however: the JIT-compiled code object and the `llvm::LLVMContext`
behind it stay alive as long as the `VkPipeline` does. `CompiledKernel` must
therefore own its context -- either by taking it by value or by holding an ORC
`ThreadSafeContext` -- rather than borrowing a caller's `Context&` that the
caller may destroy after `vkCreateComputePipelines` returns. This is a
correctness constraint on the API proposed below, not an implementation
detail.

Vulkan's pipeline-creation feedback and early-return flags can be added once
the base compilation API exists.

### SPIR-V import prerequisites

The first blocker is not resource coverage; it is that `feme::SPIRVImporter`
cannot yet ingest realistic Vulkan SPIR-V at all. The importer is a thin
wrapper over `mlir::spirv::deserialize`, and that deserializer must rebuild
structured `spirv.mlir.selection`/`spirv.mlir.loop` regions from an unstructured
binary CFG. It cannot do so for every legal module. In particular, an `OpPhi`
in a loop merge block -- which any loop carrying a `break` that produces a
value emits -- is rejected outright, because `spirv.mlir.loop` has no results
to carry the incoming values. A Clang- or glslang-compiled compute shader with
resources has also been observed to fail to round-trip on `OpCopyObject`.

The practical consequence is that only shaders with trivial control flow can be
imported today. Making the importer survive real compiler output is a
prerequisite milestone (V0.5 below), not a detail of the resource work, and it
is the largest single unknown in this design. Two candidate approaches, to be
evaluated in that milestone:

- Fix the structurization gaps in MLIR's SPIR-V deserializer upstream, giving
  `spirv.mlir.loop`/`spirv.mlir.selection` the result values needed to carry
  merge-block phis.
- Bypass structured reconstruction for compute by translating the SPIR-V CFG
  directly to unstructured LLVM IR, and rely on `feme::cpu::PreparePass`'s
  existing structurizer -- which already has to handle raised DXIL's
  unstructured CFGs -- to restore structure. This aligns the SPIR-V path with
  how the CPU target already consumes DXIL.

The second is likely cheaper and lower-risk because FeMe's CPU pipeline already
does not require structured input, but it is a genuine architectural decision
and should be settled with a prototype before V1 work is scheduled.

**Status (V0.5): decided in favor of the second option**, and implemented as
`SPIRVImporter`'s default behavior rather than a fallback path. The prototype
found a second, independent reason beyond the deserialization failure this
section originally documented: even on the shaders where MLIR's structurizer
*does* successfully rebuild a `spirv.mlir.loop`, that op's own conversion to
the `llvm` dialect (`LoopPattern` in
`mlir/lib/Conversion/SPIRVToLLVM/SPIRVToLLVM.cpp`) asserts
("incorrect # of replacement values") on a loop-carried value -- which every
loop with an induction variable has, not only ones with an early `break`.
That crash happens in a later, independent pass, so no deserialize-time retry
can route around it; only skipping structured reconstruction entirely does.
`ImportOptions::SPIRVEnableControlFlowStructurization` therefore now defaults
to `false`: every SPIR-V import deserializes straight to plain block
arguments and branches, which convert to the `llvm` dialect and then LLVM IR
unconditionally, and `feme::cpu::PreparePass`'s existing restructurer (see
FeMeCPUDesign.md) recovers structure for the CPU target the same way it
already does for DXIL's naturally unstructured CFGs. Opting back into
structured deserialization remains possible (see
`ImportOptions::SPIRVFallBackToUnstructuredControlFlow`'s retry-on-failure
behavior) for a caller that wants the structured form for some other reason,
but no in-tree caller does.

Validated against a real `dxc -spirv` corpus rather than only hand-written
fixtures: `feme/test/Tools/feme-run/SPIRV/diamond.hlsl` JIT-dispatches an
`if`/`else` merge end to end, and `.../loop-merge-phi.hlsl` imports and
translates the exact loop-with-value-producing-`break` shape that motivated
this milestone all the way to raised LLVM IR (a full JIT dispatch of that
specific shape is separately blocked on `feme::cpu::LinearizePass`'s loop
linearizer, which only supports a narrow set of restructured loop shapes
today -- a pre-existing, format-independent limitation reproduced with
hand-written LLVM IR carrying the identical CFG, not a SPIR-V import gap).
`feme-spirv-import-fuzzer`'s seed corpus gained a matching unstructured,
multi-block seed (`loop-merge-phi.spv`) so the fuzzer mutates from a shape
representative of real shaders instead of only single-block ones. glslang
was not available in the environment this milestone was validated in, so
the corpus is DXC- and (pre-existing) `llc`/SPIRV-backend-sourced only;
growing it with a glslang-compiled (GLSL-sourced) shader remains open. The
`OpCopyObject` failure mode this section previously documented was not
reproduced with the DXC shaders this pass tried (a resource-taking helper
function and a local struct copy both round-tripped cleanly); it is left
here as un-confirmed-fixed rather than closed outright.

**Update (roadmap E19, closed):** a third importer gap, unrelated to control
flow, surfaced while implementing `VK_KHR_shader_non_semantic_info`: MLIR's
SPIR-V deserializer has no generic tolerance for an unrecognized extended-
instruction-set name at all (`OpExtInst` dispatch fails outright for any set
name outside its autogenerated table), even though the SPIR-V specification
itself defines every `NonSemantic.*` set as having no effect on a module's
semantics and explicitly permits a consumer to ignore it. `SPIRVImporter.cpp`
now strips a `NonSemantic.*` `OpExtInstImport` and every `OpExtInst`
referencing it out of the raw word stream before MLIR ever sees it, honoring
that "ignorable" contract at the one layer that can -- see Roadmap.md's E19
row for the full before/after.

### Builtin and execution-shape mapping

The compute builtins the driver must map onto the CPU entry ABI, and their
sources, are:

| SPIR-V builtin | Source in `FemeDispatchArgs` / CPU entry |
|---|---|
| `WorkgroupId` | `GroupID` |
| `NumWorkgroups` | `GroupCount` |
| `WorkgroupSize` | Compile-time constant from execution mode |
| `LocalInvocationId` | Lane index within the group's wave loop |
| `LocalInvocationIndex` | Linearized local id |
| `GlobalInvocationId` | `GroupID * WorkgroupSize + LocalInvocationId` |
| `SubgroupSize` / `SubgroupLocalInvocationId` | Pinned wave size and lane index |
| `SubgroupId` | Wave loop's own `w` (wave-body `WaveIndex` parameter) |
| `NumSubgroups` | Compile-time `ceil(WorkgroupSize / SubgroupSize)` |

`NumWorkgroups` must report the full dispatch dimensions even when workgroups
are distributed across the worker pool, and must remain correct under
`vkCmdDispatchBase`, where the reported value is the original dispatch size
rather than the base-offset range. Roadmap H6o (closed): `feme::cpu::
SIMDizePass` now substitutes `llvm.spv.num.workgroups` directly for the
wave-body's own `wave_group_count_x/y/z` parameters, exactly the way
`WorkgroupId` already substitutes for `GroupID`'s own wave-body parameters;
`feme::cpu::EntryWrapperPass` loads the actual per-dispatch value from
`Args->GroupCount` and threads it through to the wave-loop call, since
(unlike `NumSubgroups`) it is a genuine runtime dispatch-time value, not
foldable to a compile-time constant.

### Required SPIR-V resource work

Once import works, FeMe still cannot execute a representative Vulkan resource
shader. The existing SPIR-V conversion handles important builtins and some
image handle types, but its documented gaps include:

- `StorageBuffer`/`Uniform` block conversion, represented by LLVM SPIR-V
  `target("spirv.VulkanBuffer", ...)` types.
- Push constants.
- General descriptor-backed resource operations.
- Sampling, image fetch/gather, and broad image operation coverage.
- A binding-to-heap normalization for SPIR-V (done by roadmap R26):
  `feme::cpu::SPIRVResourceLoweringPass` now reads a bound
  `spirv.VulkanBuffer` handle's own range-size and array-index operands
  rather than assuming an implicit range size of 1, assigning each
  (descriptor set, binding) identity a contiguous run of heap slots and
  range-checking a (possibly dynamic) array index into it -- see that
  pass's header comment and "Bound-resource normalization" in
  feme/docs/FeMeCPUDesign.md. `SPV_EXT_descriptor_heap` itself is still
  unraised, and DXIL still defines the only raised bindless-heap
  counterpart (`handlefromheap`); this row answers open question 3 below
  by staying a separate, SPIR-V-specific pass rather than routing through
  one.

Buffer descriptors are the first required extension. Sampling and image
resources remain a later milestone.

### Cooperative matrices

The ICD advertises `VK_KHR_cooperative_matrix`,
`VK_EXT_cooperative_matrix_maintenance1`, `VK_KHR_shader_bfloat16` and
`VK_EXT_shader_float8` (roadmap SM-D4). Their prerequisites (`shaderFloat16`,
`shaderInt8`, `shaderInt16` and 8/16-bit storage-buffer access) were already
true through the core Vulkan 1.1/1.2 feature structs.

Features:

- `cooperativeMatrix` is true and `cooperativeMatrixRobustBufferAccess` is
  false: descriptor-buffer accesses are bounds-checked per element, but
  physical-pointer copies are not. Workgroup copies are bounded only to the
  groupshared array they address.
- `shaderBFloat16Type`, `shaderBFloat16DotProduct`,
  `shaderBFloat16CooperativeMatrix`, `shaderFloat8` and
  `shaderFloat8CooperativeMatrix` are true.
- Maintenance1's `cooperativeMatrixProperties2`, `Reductions`,
  `Conversions`, `PerElementOperations` and `GetCoordinate` are true.
- `cooperativeMatrixSupportedStages` is compute only.

`vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR` reports only
subgroup-scope 16x16x16 combinations, each covered by CTS:

| A/B | C/Result | Saturating |
| --- | --- | --- |
| f16 | f16, f32 | no |
| f32 | f32 | no |
| bf16 | bf16, f32 | no |
| e4m3, e5m2 | f16, f32 | no |
| u8 | u8, u32, s32 | both |
| s8 | s8, s32 | both |
| u16 | u16, u32 | both |
| s16 | s16, s32 | both |
| u32 | u8, u32 | both |
| s32 | s8, s32 | both |

`vkGetPhysicalDeviceCooperativeMatrixProperties2EXT` repeats each KHR
combination for the subgroup scope with M x N shapes 16x16 (first, the
preferred shape), 32x32, 48x16, 16x48 and 48x48, K = 16. FeMe exposes no
flexible-dimension feature, so each is an exact size. Every R x C product is a
multiple of the largest wave width, which the lane distribution in
"Cooperative matrices" in FeMeCPUDesign.md requires. Workgroup scope,
`shaderSplitBarrier` and `VK_NV_cooperative_matrix2` are not implemented, so
CTS reports those cases NotSupported. float8 C/Result combinations are
implemented by the MulAdd helper but deliberately not reported. CTS checks a
float8 `reduce_sum` result against the unrounded float sum with a 3/1024
relative tolerance, which no float8 value can meet.

Lowering lives in
`feme/lib/Conversion/SPIRVToLLVM/CooperativeMatrix.cpp`. Its header comment
is the canonical summary. Upstream MLIR's SPIR-V dialect gained the narrow
float types on cooperative matrices, the Float8 decoration, constant and
specialization-constant-sized matrices, and the maintenance1 ops.

bf16 is carried as `i16` and float8 as `i8`. Conversions decode and encode
explicitly with round-to-nearest-even. Saturating conversions follow the
`SaturatedToLargestFloat8NormalConversionEXT` decoration: they clamp to the
largest finite value. Without it, overflow yields E4M3 NaN (0x7F) or E5M2
infinity. `OpCooperativeMatrixMulAddKHR` multiplies, sums the products of a
float multiply in f32 in K order, then adds C and rounds once to the result
type. Integer multiplies accumulate in 64 bits, honor every signedness
operand, and clamp to the result width under `SaturatingAccumulation`.
Saturating float-to-integer conversions use `llvm.fpto[su]i.sat`.

Pipeline stages compile on a 16 MiB-stack thread (`runOnCompileStack` in
`feme/lib/Vulkan/Pipeline.h`). The deeply nested MLIR and LLVM passes a
large cooperative-matrix shader runs overflowed the 1 MiB default stack
of an application thread. LLVM's own tools link with a 10 MB stack, which
hid the problem in offline testing.


## CPU Runtime API Changes

`feme::cpu::JITEngine` already separates compilation from execution:
`JITEngine::create` compiles once and the returned engine serves many
`dispatch` calls against different `DispatchResources`. What it does not offer
is any unit of work smaller than a whole dispatch. `dispatch` materializes the
physical descriptor heap and then runs every workgroup to completion,
sequentially, on the calling thread; `JITOptions::NumThreads` is accepted and
ignored. That granularity, not the compile/execute split, is what makes it
unsuitable for a Vulkan queue executor.

Add a lower-level API that exposes per-workgroup invocation, tentatively:

```c++
namespace feme::cpu {
  class CompiledKernel {
  public:
    // Takes ownership of the context; the compiled code outlives compilation.
    static llvm::Expected<std::unique_ptr<CompiledKernel>>
    create(Context Ctx, feme::Module M, const CompileOptions &Opts);

    const ArtifactInfo &getArtifactInfo() const;

    llvm::Error invokeGroup(const PreparedDispatch &Prepared,
                            std::array<uint32_t, 3> GroupID,
                            llvm::MutableArrayRef<uint8_t> GroupShared) const;
  };

} // namespace feme::cpu
```

`invokeGroup` owns the *wave* loop within the group. The CPU entry wrapper is
not called once per workgroup: it is called once per wave, with an entry mask
selecting the active lanes of a partial trailing wave, as

```text
for W in 0 .. CeilDiv(GroupSize, WaveSize) - 1:
  feme_cpu_entry_<name>(Args, entry_mask(W))
```

Hiding that loop inside `invokeGroup` keeps the wave/mask ABI out of the ICD.
It also means `invokeGroup` -- not the caller -- is responsible for the
intra-group barrier semantics that sequential wave execution implies: an
`OpControlBarrier` scoped to the workgroup must be correct when the group's
waves execute one after another rather than concurrently. Confirming that
`feme::cpu`'s barrier lowering holds under this schedule is a prerequisite for
any multi-wave workgroup.

`PreparedDispatch` owns the materialized physical heap, the root-constant
bytes, and the immutable `FemeDispatchArgs` fields, so that workers vary only
`GroupID` and groupshared storage and no `std::vector<FemeDescriptor>` is
rebuilt per group. It is submission-local and immutable while workers run.

`JITEngine` can then become a convenience wrapper around `CompiledKernel`,
preserving its existing API for `feme-run` and tests, and gaining a real
implementation of `JITOptions::NumThreads` for free. This change provides the
ICD with:

- Workgroup scheduling controlled by the device worker pool.
- Correct host allocation for groupshared regions above the entry wrapper's
  stack threshold.
- One-time descriptor-heap materialization per Vulkan dispatch rather than per
  group.
- A future route to object-code caching independent of Vulkan.

Two further CPU-target changes are required:

- `ArtifactInfo` must be fully populated with wave size, group size, and
  groupshared size/alignment. The fields already exist in artifact ABI version
  2 and are reserved in its byte layout, so populating them is not an ABI
  break; they are simply always written as zero by the current builder.
- Groupshared lowering must accept divergent indices. Until it does, the ICD
  cannot honor `maxComputeSharedMemorySize` for realistic shaders.

Status (roadmap R21): `feme::cpu::CompiledStage` (`feme/include/feme/Target/
CPU/CompiledStage.h`) and `feme::cpu::PreparedDispatch`/`invokeGroup`
(`feme/include/feme/Target/CPU/ResourceHeap.h`) exist under those names --
this design's own `CompiledKernel` sketch above is superseded by
[FeMeGraphicsDesign.md](FeMeGraphicsDesign.md)'s `CompiledStage`, the shared
final name both this design and FeMeWARPDesign.md's own sketch build
against (see that document's "Compiled stage API": "there is one type").
`JITEngine` is now exactly the convenience wrapper described above: it holds
a `CompiledStage` and, when `JITOptions::NumThreads != 1`, an
`llvm::DefaultThreadPool` created once and owned for the engine's whole
lifetime; `dispatch` schedules every group across it (`NumThreads == 1`
still runs sequentially on the calling thread with no pool at all) rather
than accepting and ignoring the option.

Deviation: `invokeGroup` does **not** own a separate host-side wave loop as
sketched above (`for W in 0 .. CeilDiv(GroupSize, WaveSize) - 1:
feme_cpu_entry_<name>(Args, entry_mask(W))`). That loop already exists, just
not at the layer this sketch assumed: `feme::cpu::EntryWrapperPass`
(`feme/lib/Transforms/CPU/EntryWrapper.cpp`) builds it *inside* the compiled
`feme_cpu_entry_<name>` wrapper itself, computing each wave's entry mask
there, precisely so it can also split a barrier into separate wave loops
before and after the sync point and spill values live across it (roadmap
milestone 9's "Group Execution and Barriers", predating this milestone).
Moving that loop out to `invokeGroup` as sketched would require either
duplicating that barrier-splitting machinery on the host side or changing
the compiled entry point's ABI to take an explicit wave index and mask and
re-deriving barrier correctness against it -- neither of which R21 needed to
solve the actual gap it closes (a dispatch's unit of work smaller than the
whole thing, per §1.6/§1.8.1's "Dispatch is sequential, not thread-pooled").
`invokeGroup` therefore calls the compiled entry point exactly once per
group, and the existing per-wave loop inside it is unchanged. `PreparedDispatch`
and per-group scheduling are otherwise exactly as designed above.
`CompileOptions` in the sketch is `feme::cpu::JITOptions`
(`CompiledStage::create` does not yet take a stage-aware
`StageCompileOptions`; see FeMeGraphicsDesign.md's "Compiled stage API" for
why that split is left to roadmap R27), and `getArtifactInfo()` is not yet
exposed (`getResourceInfo()`/`getWaveSize()`/`getGroupSize()` are, matching
`JITEngine`'s pre-existing accessors; `ArtifactInfo` itself is still
compute-shaped and its wave/group-size fields are still unpopulated, per
this section's own "further CPU-target changes" above -- roadmap R22).

## Memory and Buffers

The initial physical device exposes one memory type and one heap. The type is
`HOST_VISIBLE | HOST_COHERENT | DEVICE_LOCAL`: on a software device the host
allocation genuinely is device memory, and applications that require a
device-local heap to select a device will otherwise reject the driver.
`HOST_CACHED` may be added once the driver is confident about the reporting's
implications for `vkFlushMappedMemoryRanges`. `vkAllocateMemory` allocates host
storage aligned to at least the advertised `minMemoryMapAlignment`;
`vkMapMemory` returns a pointer into it. Coherent memory avoids cache-management
work in the first implementation, so flush and invalidate validate ranges and
otherwise do nothing. `vkMapMemory2`/`vkUnmapMemory2` (roadmap F14,
`VK_KHR_map_memory2`) are thin `pNext`-extensible wrappers around the same
map/unmap logic; `VkMemoryUnmapFlagsKHR`'s `VK_MEMORY_UNMAP_RESERVE_BIT_EXT`
only has meaning together with `VK_EXT_map_memory_placed`'s reservation-based
mapping, which this driver does not implement, so it is validated but
otherwise a no-op here.

Binding a buffer records a `(VkDeviceMemory, offset)` pair after validating
alignment, range, and usage. Internally (roadmap H46), both `Buffer` and
`Image` store this via a shared `ResourceBindings` helper
(`feme/lib/Vulkan/MemoryBinding.h`): a small list of `MemoryRangeBinding`s
(resource offset, `VkDeviceMemory`, memory offset, size), today always
either empty or a single range covering the whole resource -- the general
shape a future sparse (partially-resident) resource will need, with no
externally observable behavior change for the ordinary, non-sparse case
this driver can currently produce. A descriptor referring to a buffer
resolves to:

```text
Data        = memory allocation base + buffer binding offset + descriptor offset
SizeInBytes = effective Vulkan descriptor range
Kind        = Raw or Structured
Flags       = read-only or UAV-equivalent access
```

Vulkan's `VK_WHOLE_SIZE`, texel-buffer formats, dynamic offsets, and robust
out-of-bounds behavior are resolved while preparing a dispatch. Integer
overflow is checked before every offset/range addition.

Device addresses are exposed via `vkGetBufferDeviceAddress`/
`vkGetBufferOpaqueCaptureAddress` (roadmap L236(a)): both return `Buffer::
data()`, the same host pointer a shader-side load/store already dereferences
directly, since the "device" here is just host RAM. `bufferDeviceAddress`
is advertised for ordinary bound buffers after complete reachable CTS
verification. Physical pointer fields use pointer-width integer transport
through the raw resource ABI; physical pointer casts preserve their address
bits, and masked physical atomics do not dereference inactive addresses.
Applications must enable the feature and keep addressed buffers and memory
alive until execution completes. Capture/replay and multi-device addressing
remain unadvertised; the opaque capture entry points are not evidence of
either optional feature.

(Roadmap L416) A future session making sparse resources real (`sparseBinding`
et al. actually `VK_TRUE`) cannot migrate `vkGetBufferDeviceAddress` onto the
same `dataForRange`-style per-access resolution this driver uses for
byte-range-shaped buffer accesses (`vkCmdCopyBuffer` and friends, see
`CommandBuffer.cpp`). A device address is handed to the *application*, not
consumed immediately by this driver -- a shader can carry it across an
arbitrary number of binds/unbinds and dereference it at any later point,
including one where the buffer's residency has since changed. A single flat
host pointer can only ever represent one bound range; it has no way to
represent "this buffer's residency may change out from under this address
later."

**Design**: reserve one *virtual* address range spanning the buffer's entire
declared size up front, with no physical backing (`mmap(PROT_NONE)`, so
unbound sub-ranges fault rather than silently alias whatever memory
previously lived at that host address), and remap physical backing pages
into sub-ranges of it as `vkQueueBindSparse` rebinds ranges, without ever
relocating the reservation's own base address -- the address handed back by
`vkGetBufferDeviceAddress` and dereferenced by a shader stays valid across
any later rebind.

Remapping physical pages at an arbitrary fixed virtual address requires the
*source* memory (the `VkDeviceMemory` being bound) to itself be a distinct,
re-mappable OS object, not a plain heap allocation (`DeviceMemory`'s current
`posix_memalign`/`_aligned_malloc`-backed storage, see Memory.cpp): a
`malloc`'d allocation is not a VMA that can be mapped a second time at a
different address. On Linux this means backing every `VkDeviceMemory`
allocation with `memfd_create()` + `ftruncate()` instead of `posix_memalign`,
`mmap`ing it once for `vkMapMemory`'s own existing host pointer, and `mmap`ing
the *same* fd again (`MAP_SHARED | MAP_FIXED`) at the buffer's reserved
address window's appropriate sub-range when `vkQueueBindSparse` binds it --
two independent mappings of the same shareable pages, rather than one
allocation physically moved. Unbinding restores that sub-range to a
`PROT_NONE` gap the same way the initial reservation left it. A Windows
equivalent exists (`CreateFileMapping`/`MapViewOfFile3`, an analogous
"one shareable object, multiple views" design) but is not implemented
pending access to a Windows build/test environment.

This is a materially different (and far more invasive) address-space-
management design than this driver's current "a buffer's data pointer is
just its one bound allocation's host pointer" model, so it is being rolled
out in phases rather than one large change:

1. **(Done, this session)** Standalone, currently-unused scaffolding:
   `feme/lib/Vulkan/VirtualAddressReservation.{h,cpp}` provides
   `VirtualAddressReservation` (the `mmap`/`mprotect`-based reservation
   described above: `reserve`/`mapRange`/`unmapRange`/`release`) and
   `createShareableMemoryFd` (the `memfd_create` helper), each with its own
   unit tests (`VirtualAddressReservationTest.cpp`) exercising reservation,
   mapping, cross-mapping aliasing, and out-of-bounds/unreserved failure
   paths directly, independent of any `VkDeviceMemory`/`VkBuffer` machinery
   -- mirroring the zero-behavior-change-first approach `MemoryBinding.h`
   (roadmap H46) took for `ResourceBindings`. Nothing in the ICD constructs
   either type yet; this phase changes no observable driver behavior.
2. **(Done, a later session)** Switch `DeviceMemory`'s backing allocation
   for the *application-visible* path (`Memory.cpp`'s `vkAllocateMemory`/
   `vkFreeMemory`) from `posix_memalign`/`_aligned_malloc` to
   `allocateShareableDeviceMemory`/`freeShareableDeviceMemory`
   (`createShareableMemoryFd` + an initial `mmap`), exposing the fd phase 4
   will need for remapping, while preserving every existing
   `vkMapMemory`/`vkUnmapMemory`/flush/invalidate behavior exactly.
   `Swapchain.cpp`'s own, separate, never-application-bound internal
   backing-store allocation deliberately stays on the original
   `allocateDeviceMemory`/`freeDeviceMemory` unchanged -- a swapchain image
   can never be sparse-bound per spec, so it has no need to participate in
   this design. On any platform where `createShareableMemoryFd`/`mmap`
   fails or isn't implemented (e.g. Windows today), the new allocator
   transparently falls back to the original plain-heap allocator with
   `shareableFd() == -1`, so this phase is a zero-behavior-change no-op on
   non-POSIX platforms. Verified via a full `check-feme` pass (0 failures)
   plus a targeted CTS sweep (`dEQP-VK.memory.*`,
   `dEQP-VK.api.object_management.*`, `dEQP-VK.ssbo.*`/`dEQP-VK.ubo.*`,
   `dEQP-VK.robustness.*`): 0 regressions attributable to this change (one
   pre-existing, unrelated flaky SIGSEGV was found and ruled out in
   `dEQP-VK.api.object_management.multithreaded_per_thread_resources.*`,
   see `VulkanCTSReport.md`).
3. **(Done, this session)** Wire `vkGetBufferDeviceAddress` to return a
   `VirtualAddressReservation`'s base pointer, instead of `Buffer::data()`,
   whenever `Buffer` holds one. Gave `Buffer` an optional
   `VirtualAddressReservation` member
   (`reserveVirtualAddressSpace`/`hasVirtualAddressReservation`/
   `virtualAddressBase`), with `bind()`/`bindSparseRange()` mirroring
   whatever memory they bind into it (`mapRange`/`unmapRange`) whenever
   one exists and the bound `DeviceMemory` has a shareable fd. No live
   `VkBuffer` can reach any of this today -- `isValidBufferCreateInfo`
   (`Buffer.cpp`) still unconditionally rejects any nonzero
   `VkBufferCreateInfo::flags`, so `VK_BUFFER_CREATE_SPARSE_BINDING_BIT`
   can never construct a real `Buffer` -- so, like phase 1, this phase
   changes no observable driver behavior; it is exercised only by 3 new
   unit tests (`BufferTest.cpp`) that construct and reserve a `Buffer`
   directly, bypassing creation-time validation (mirroring `H46`'s own
   `bindSparseRange` test precedent). Verified via a full `check-feme`
   pass (0 failures) plus a targeted CTS sweep (`dEQP-VK.memory.*`,
   `dEQP-VK.api.object_management.*`, `dEQP-VK.ssbo.*`/`dEQP-VK.ubo.*`,
   `dEQP-VK.binding_model.buffer_device_address.*`): 0 regressions (see
   `VulkanCTSReport.md`).
4. **(Future session)** Wire `vkQueueBindSparse`'s buffer-bind processing
   (see `H46`'s own `bindRange`) to `mapRange`/`unmapRange` the
   corresponding sub-range of the reservation as each bind/unbind is
   processed -- this remains future work because it is the real-API call
   site that would actually *create* a `Buffer`'s reservation once
   `sparseBinding` support exists; phase 3's `reserveVirtualAddressSpace`
   plumbing exists ahead of that, consistent with how phases 1-2 were
   also built as infrastructure ahead of their own real call sites.

Phases 2-4 remain out of scope for the call-site migration tracked in
`Roadmap.md`'s `H46` row, and are not required before `H46` itself completes
(`H46` only needs `vkGetBufferDeviceAddress`'s call site *classified*, which
this design satisfies: it is the one call site that cannot become
range-aware via `dataForRange` and instead needs this dedicated mechanism).

## Descriptor Model

A descriptor set stores source Vulkan records; it does not store
`FemeDescriptor` directly. This is important because buffers can be rebound,
dynamic offsets are supplied at command recording/execution, and the same set
may be consumed by pipelines with different compact heap layouts.

At pipeline creation, shader reflection plus `VkPipelineLayout` produces a
binding map. At dispatch preparation, the runtime walks only the bindings used
by the pipeline and builds the FeMe heap.

The binding map cannot be a per-descriptor slot table. A binding may be an
array, and a shader may index that array with a value not known at compile
time, so no static `(set, binding, array element)` to slot mapping exists for
the indexed case. The map must instead assign each *binding array* a
contiguous heap range and record `(base slot, count, stride)`, so a dynamic
index becomes `base + index` with a bounds check against `count`. Descriptor
arrays whose length exceeds what the reserved heap can represent must fail
pipeline creation rather than silently truncate.

Vulkan distinguishes *dynamic* indexing (an ordinary, non-constant SSA index
that is uniform within the subgroup/invocation group) from *non-uniform*
indexing (an index the `NonUniform` SPIR-V decoration marks as potentially
diverging per-lane). The former needs nothing beyond the ordinary
`base + index` scheme above, since a uniform-within-the-group index is just a
runtime value read once and applied identically everywhere it is used; it
does not require any per-lane lowering. The latter additionally requires the
access to be lowered per lane. FeMe does not key that lowering off the
decoration itself: `WaveUniformity` classifies every descriptor index by data
flow, and `SIMDize` scalarizes any `feme.cpu.resource.*` (and, for arrayed
input attachments, `feme.stage.subpass.load`) call whose index is divergent,
issuing one call per active lane. The `NonUniform` decoration therefore needs
no importer support of its own -- an index it marks is either provably uniform
(and the decoration is redundant) or already divergent by analysis. Indexes
into arrayed input attachments are folded into the attachment index
(`base + index`) by the SPIR-V importer and lowered per lane by
`FragmentWrapper`, so `shaderInputAttachmentArray{Dynamic,NonUniform}Indexing`
are both advertised. All `*ArrayNonUniformIndexingNative` properties and
`quadDivergentImplicitLod` stay `VK_FALSE`: non-uniform access is emulated, and
implicit-LOD derivatives are not guaranteed for quad-divergent indices.

**Unbounded arrays and `VARIABLE_DESCRIPTOR_COUNT` (roadmap L12c).** An
unbounded resource array (HLSL `RWBuffer<int> Buf[]`, SPIR-V's
`spirv.rtarray`) has no compile-time-known element count in the shader IR
itself: `SPIRVToLLVMPatterns.cpp`'s `getArrayedResourceCount` (L12a) encodes
this with a reserved `RangeSize == 0` sentinel on the `handlefrombinding`
intrinsic call rather than leaving the array unrecognized. That sentinel is
resolved at Vulkan pipeline-compile time, not by the CPU-target lowering
passes: `feme::vulkan::patchUnboundedResourceRanges` (`Pipeline.cpp`) walks
the imported module right after `importShaderModule` and rewrites every
constant-`0` `RangeSize` operand to the matching `(set, binding)`'s declared
`DescriptorSetLayoutBinding::Count` from the pipeline layout, before the
module reaches `SPIRVResourceLoweringPass`. Once patched, the array is an
ordinary bounded array as far as every later pass is concerned -- no changes
to `SPIRVResourceLoweringPass` itself were needed.

A binding's own declared `Count` may itself be smaller than the heap range
`VkDescriptorSetLayoutBinding::descriptorCount` alone would suggest, when the
binding uses `VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT`: the real
element count is deferred to `vkAllocateDescriptorSets` time, supplied via a
chained `VkDescriptorSetVariableDescriptorCountAllocateInfo`. `Descriptor.h`/
`.cpp` model this with a `DescriptorSetLayoutBinding::VariableCount` flag (set
only on a layout's own highest-numbered binding, the only placement the spec
permits) and an `std::optional<uint32_t> VariableDescriptorCount` threaded
through `DescriptorSet`'s constructor and `DescriptorPool::allocate`,
defaulting to the layout's declared maximum when a real allocation does not
override it. No new runtime bounds-check code was needed for the case where a
real allocation is smaller than the compile-time `RangeSize`:
`ResourceHeap.cpp`'s `materializeHeap` already computes
`NumToCopy = min(RangeSize, real descriptor count)` against a pre-zeroed
heap -- a mechanism built for `descriptorBindingPartiallyBound` that
transparently satisfies `VARIABLE_DESCRIPTOR_COUNT`'s own zero-fill semantics
for an out-of-range index, for free.

**Full `descriptorIndexing` (roadmap J2/K5).** The ICD advertises
`VK_EXT_descriptor_indexing`, every `VkPhysicalDeviceDescriptorIndexingFeatures`
bit (including the optional `shaderInputAttachmentArrayNonUniformIndexing` and
`descriptorBindingUniformBufferUpdateAfterBind`), and the aggregate Vulkan 1.2
`descriptorIndexing` bit, which `VK_KHR_acceleration_structure` requires. The
feature and property structs are filled by shared helpers in `EntryPoints.cpp`
so the Vulkan 1.2 aggregate and the EXT struct cannot drift. Because
`inlineUniformBlock` is also supported,
`descriptorBindingInlineUniformBlockUpdateAfterBind` is mandatory and is
advertised too. Update-after-bind, update-unused-while-pending and
partially-bound semantics fall out of the existing model: command buffers
snapshot descriptor contents when they execute (`buildBoundResources`), not when
`vkCmdBindDescriptorSets` is recorded, so updating a set between bind and
submit is visible to the submit, and unwritten elements materialize as zeroed
descriptors. The `maxUpdateAfterBind*` limits equal (or exceed) their core
counterparts; the core per-stage and per-set sampler, storage-buffer and
sampled-image limits were raised (256 per stage, 1536 per set, 1024
`maxPerStageResources`) because the heap has no hardware-imposed size.
`vkGetDescriptorSetLayoutSupport` reports `maxVariableDescriptorCount` as the
per-set limit for the variable binding's type (the update-after-bind limit for
an update-after-bind layout) less what the other bindings consume, or
`maxInlineUniformBlockSize` bytes for an inline uniform block -- never the
binding's own declared count, which the spec says must not affect the answer.

Partially-bound sets can legally hold elements whose referent buffer, image or
view was destroyed after the write, as long as the shader does not use them.
Descriptor snapshots therefore check each referent against a
`LiveObjectRegistry` (`LiveObjectTracked<T>` base for `Buffer`, `Image`,
`ImageView`, `BufferView` and `Sampler`) and treat destroyed referents as unwritten instead
of dereferencing freed memory.

| Vulkan descriptor type | Initial FeMe representation | Status |
|---|---|---|
| Storage buffer | Raw/structured `FemeDescriptor`, writable | Done (V2) |
| Uniform buffer | Read-only raw `FemeDescriptor` | Done (V3) |
| Dynamic storage/uniform buffer | Same, with bound dynamic offset | Done (V2 storage, V3 uniform) |
| Storage texel buffer | Typed `FemeDescriptor`, writable as allowed | Done (V4, `R32G32B32A32_{
  SFLOAT, UINT, SINT}`/`R8G8B8A8_{
  UNORM, SNORM, UINT, SINT}` only) |
| Uniform texel buffer | Typed read-only `FemeDescriptor` | Done (V4, same format scope) |
| Sampled/storage image | Future image descriptor ABI | Deferred |
| Sampler/combined image sampler | Future sampler descriptor ABI | Deferred |
| Inline uniform block | Byte-blob descriptor storage, `Kind::Raw` `FemeDescriptor` from the blob | Done (E14 + L180, dispatch consumption) |
| Acceleration structure | None | Out of scope |

**Immutable samplers (roadmap L153).** `VkDescriptorSetLayoutBinding::
pImmutableSamplers` bakes a `SAMPLER`/`COMBINED_IMAGE_SAMPLER` binding's
sampler half into the layout itself: per spec, an application never supplies
it again via `vkUpdateDescriptorSets` (a `COMBINED_IMAGE_SAMPLER` write to
such a binding still applies its image half, but the write's own
`VkDescriptorImageInfo::sampler` field is ignored, not applied). `Descriptor.
{h,cpp}` models this by capturing each array element's sampler handle onto
`DescriptorSetLayoutBinding::ImmutableSamplers` at `vkCreateDescriptorSetLayout`
time, seeding `DescriptorSet`'s own per-element `DescriptorImageBinding::Samp`
from it at construction time (the only way an immutable-sampler binding's
sampler half is ever populated), and having `DescriptorSet::write` preserve
that seeded value rather than overwrite it from an incoming write's own
(spec-ignored) sampler field.

Descriptor updates obey Vulkan's host synchronization rules. Queue submission
must preserve the visibility and lifetime semantics of update-after-bind and
descriptor update templates before advertising those features. The first
version should omit those features and snapshot all used descriptors into a
prepared dispatch before worker execution.

**Push descriptors (roadmap F12).** `VK_KHR_push_descriptor`'s
`vkCmdPushDescriptorSet`/`vkCmdPushDescriptorSetWithTemplate` write
descriptors directly into a command buffer's own recorded state, with no
`VkDescriptorSetLayout`-allocated `VkDescriptorSet` object at all: the target
set's layout comes from the bound `VkPipelineLayout` instead. This ICD
implements the mechanism as an ordinary `DescriptorSet` the *command buffer*
owns (`CommandBuffer::PushDescriptorSetStorage`) rather than a pool, applying
writes through the same `applyDescriptorWrites`/`applyDescriptorUpdateTemplate`
helpers `vkUpdateDescriptorSets`/`vkUpdateDescriptorSetWithTemplate` use, then
recording an ordinary `bindDescriptorSets`-shaped bind of it -- reusing the
existing binding-to-heap-slot translation with no new dispatch-preparation
path. Because commands only take effect later, when the recorded stream is
replayed at execution, and pushes accumulate onto a slot's own previous
contents ("can be updated incrementally" until the slot is disturbed by an
incompatible layout), each push must snapshot a fresh copy rather than mutate
one shared object in place -- otherwise a `BindDescriptorSets` recorded before
a later push in the same stream would observe that later push's writes too
once execution reached it. `VK_KHR_maintenance6`'s `vkCmdPushDescriptorSet2`/
`vkCmdPushDescriptorSetWithTemplate2` are thin `pNext`-extensible wrappers
around the same mechanism.

Push constants are copied into command-buffer state by `vkCmdPushConstants`
(done, V3). Each dispatch snapshots the bytes visible through its pipeline
layout and passes them as `RootConstants`. Vulkan push-constant members carry
absolute offsets within the push-constant block, while FeMe's root constant
parameter is a flat byte blob, so the translation records the base offset of
the pipeline layout's ranges and rejects a shader whose accessed range is not
fully covered by a range declared in the layout with the compute stage bit
set.

This depended on FeMe root constant lowering broader than what existed: R25
closed the DXIL half (any single register binding, an array, and a dynamic
row index are all accepted, and `ResourceInfo::RootConstantSize` reports the
binding's full advertised size). The SPIR-V half needed its own, separate
work R25 did not cover, since Vulkan push constants are a SPIR-V-only
concept with no DXIL register binding at all: `feme::cpu::
SPIRVPushConstantLoweringPass` (plus `feme::cpu::SPIRVResourceLoweringPass`'s
own combined-case handling) now lowers a load through the push-constant
global -- directly, or through a constant-index `getelementptr` into it --
into a bounds-checked `RootConstants` read.

Roadmap H6q: a real task-stage shader's own push-constant block can have a
nonzero *first*-member offset -- glslang/`spirv-opt` sometimes drop one or
more members from the *front* of an interface block (fields this
particular entry point never reads) while every surviving member keeps its
original byte offset relative to the whole block's own start. `feme::spirv::
layOutStructIfOffsetsMatch` (`SPIRVToLLVMPatterns.cpp`) previously always
started its own layout cursor at 0, which can never match a nonzero first
declared offset, so the whole `spirv.GlobalVariable` failed to legalize;
fixed by inserting a synthetic leading byte-array padding member sized to
the gap (mirroring the file's own existing trailing-gap padding, just at
the front instead) and a matching `OffsetStructLeadingPadAccessChainPattern`
that adds one to the first index of any `spirv.AccessChain` into a struct
laid out this way, so every downstream consumer (including
`SPIRVPushConstantLoweringPass` above, unmodified) still sees the correct
absolute byte offset.

Roadmap H101n: the same leading-pad shape also arises one level deeper --
GLSL's "array of block instances" syntax (`layout(...) out Block { T
member; } block[N];`) addresses one instance's own member through an
*outer* array dimension ahead of the leading-pad struct itself, which
`OffsetStructLeadingPadAccessChainPattern` originally did not recognize at
all (only a struct sitting directly behind the base pointer, a
push-constant block's own shape): every such store's constant-folded GEP
silently addressed the *pad* itself (LLVM field 0) rather than the real
member (field 1), since the generic `AccessChainPattern` it fell back to
has no notion of the pad's own shift. Extended to also recognize an outer
`spirv::ArrayType` of such a struct, shifting the array access chain's
*second* index (its member selector) instead of its first (the array
index, left unchanged). Beyond the access-chain fix itself,
`CanonicalizeStage.cpp`'s own `resolveStageIOAccess` needed a matching
`remapByteOffsetPastLeadingPad` to translate a real, still-padded byte
offset (`k * RealStride + Gap` for instance `k`) into its pad-stripped
equivalent (`k * PackedStride`) before resolving it against
`getEffectiveStageIOValueType`'s own pad-free type -- without it, a real
offset divided directly by the packed per-row size resolved every
instance past the first to a wildly out-of-range `Row`, corrupting host
memory beyond `StageStorage.cpp`'s own allocated bounds for that element.

Roadmap H101m: the same leading-pad shape arises a third way -- a
genuinely *multi*-member interface block (two or more real, distinct
members) whose first declared member also has a nonzero offset, a shape
`structHasLeadingOffsetPad`'s own trigger condition ("first member's
offset != 0") allows regardless of total member count, but which
`CanonicalizeStage.cpp`'s `TakeBlockPath` branch (the per-member
signature-building loop used for any block with more than one real
member) had never been taught to expect: it walked the **LLVM** struct's
own field count directly as if it were the real SPIR-V member index, so
the pad's own synthetic byte-array field became a spurious "element 0"
(read as an 8-bit scalar), and every real member's own decorations were
read one index off. (The access-chain/GEP side of this same shape was
already correctly, generically handled by H101n's own
`OffsetStructLeadingPadAccessChainPattern` above, which matches on
`structHasLeadingOffsetPad` regardless of member count -- only
`CanonicalizeStage.cpp`'s signature-building and offset-resolution needed
a matching fix.) Fixed by having both `addElements`'s `TakeBlockPath` loop
and `resolveOffsetWithinElement` detect the same `HasLeadingPad` condition
and shift by one whenever indexing into the real, still-padded LLVM
struct's own field list, while keeping every *real*-member-indexed lookup
(decorations, per-member `IDs`) unshifted.

Roadmap H101p: every leading-pad shape above (H6q/H101n/H101m) shares one
assumption -- a struct's members are declared in the *same relative
order* as their physical byte offsets, with at most one gap, always at
the very front. `all_unordered_and_instance_array`'s fuzzer-generated
shaders break this assumption directly: a block's members can be declared
in an order that does not match ascending `Offset` at all (e.g. a matrix
at byte 12 declared *before* a vector at byte 0), with no single "pad"
concept applicable. `layOutStructIfOffsetsMatch`'s layout cursor, which
can only ever advance forward, failed to legalize such a struct at all.
Generalized `structHasLeadingOffsetPad` and `layOutStructIfOffsetsMatch`
to lay out and validate members in ascending-`Offset` (physical) order via
a new `getOffsetSortedMemberIndices` helper (`llvm::stable_sort` by
`getMemberOffset`), rather than assuming declared order already matches
physical order. Renamed and generalized
`OffsetStructLeadingPadAccessChainPattern` to
`OffsetStructMemberReorderAccessChainPattern`, now triggered whenever a
struct has a leading pad *or* its members are declared out of physical
order (not just the single-leading-gap case), remapping each declared
member index to its rank within the offset-sorted order (plus one, if a
leading pad is *also* present). `CanonicalizeStage.cpp`'s `TakeBlockPath`
needed a matching generalization beyond H101m's own single `+1`/`-1`
shift: it now computes each member's true physical LLVM field index via
`DL.getStructLayout(ST)->getElementContainingOffset` on the member's own
`XfbOffset` in a first, declared-order pass, then visits members in a
second, physical-order (`llvm::stable_sort`-ed) pass when calling
`addElement` -- so `Location` assignment (which must follow declared
order) and per-member decoration/type lookups (which must follow physical
order) can both be correct simultaneously, something no single linear
walk in either order alone can achieve once reordering is arbitrary
rather than a single fixed shift.

Roadmap H101s: a genuinely distinct shape from every case above --
`all_unordered_and_instance_array`'s fuzzer also emits a member that is
itself a *nested* SPIR-V struct wrapping a vector or matrix (e.g.
`!spirv.struct<(vector<4xf32> [RelaxedPrecision])>`, or a two-member
`!spirv.struct<(mat3x3 [RelaxedPrecision], vector<4xsi32>)>` with no
`Offset` decoration of its own at all). A nested struct like this
converts fine in isolation: it either has no offsets to validate at all
(a struct nested inside another struct's member never needs one), or its
one member's offset is trivially 0 relative to its own start -- either
way, its own recursive `convertOffsetStructTypeIgnoringDecorations` call
accepts its natural, ABI-rounded layout unconditionally, with no chance
to retry on its own terms. The mismatch only surfaces one level up: this
nested struct's own natural size/alignment is still driven by its real
vector/matrix member's ABI rounding (e.g. a 3-lane vector rounding up to
16 bytes), which the *outer* struct's declared, tightly packed offset for
this member does not reserve room for -- the exact same tight-vector
problem `getTightVectorArrayType`'s existing retry already solves for a
bare vector member, just one (or more) levels of struct-wrapping away
from where that retry looks by default. Added `getTightNestedStructType`,
recursively rebuilding a nested struct member's own body (preserving its
own member count and order, so an access chain into any of its own
members still resolves correctly) with every vector/matrix/array-of-
vector inside it tightened, wired into the existing `VectorOnly` retry
tier. This fixed `all_unordered_and_instance_array.39` outright, but
exposed a *further*, distinct gap for `.39`'s sibling case `.2` (whose
nested struct has two real members, not one): `CanonicalizeStage.cpp`'s
own row/component-shape and per-member decoration logic has no notion
yet of a multi-member nested struct's own members each needing their own
independent `Location`/`ElementID` -- filed as new roadmap row H101t.

Roadmap H101t: closing that gap needed two distinct fixes, not one.
First, `CanonicalizeStage.cpp` construction-time logic
(`isGenuineMultiMemberNestedStruct`/`getStageIOFlattenedRowCount`/
`addStageIOStructMembers`) decomposes a genuine multi-member nested
struct member into one `SignatureElement` per real leaf member, each
with its own sequentially-assigned `Location` and a `XfbOffset` computed
as the outer member's own `XfbOffset` plus this leaf's `DataLayout`-
derived byte offset (mirroring GLSL's implicit layout rule for an
undecorated nested struct member) -- this alone verified cleanly against
a synthetic ground-truth repro, but still crashed the *real* CTS case,
because `resolveOffsetWithinElement`'s own access-time struct-member
indexing (keyed by a plain physical-field position, and its
`HasLeadingPad` detection, keyed by comparing the physical field count
against `IDs.size()`) both still assumed exactly one `ElementID` per
top-level physical field, an assumption the construction-time fix had
just broken. The second fix made leading-pad detection type-based
instead of count-based, added a leaf-count-aware starting-index
computation (`getStageIOLeafElementCount`), and made offset resolution
recurse into a nested struct's own layout to find the correct leaf
field, arbitrarily deep. The lesson: a fix verified only against a
hand-built synthetic repro of a bug report's own textual shape
description is not sufficient evidence of correctness on its own --
real-CTS re-verification remains essential.

Roadmap H131: the struct-layout narrative above (H6q/H101n/H101m/H101p)
covered every gap between a struct's declared and physical member order
*except one*: a member reordering can also leave a genuine *interior*
byte gap -- between two members that are already physically adjacent,
where the first's own natural ABI size undershoots the second's declared
offset -- as opposed to the single *leading* gap (before the first
physical member) `layOutStructIfOffsetsMatch` had supported since H6q.
`dEQP-VK.ubo.random.all_out_of_order_offsets.*`'s fuzz-generated shaders
routinely produce this exact shape, and it failed `spirv.GlobalVariable`
legalization outright, just as every earlier gap in this narrative did
before its own fix. Generalized `layOutStructIfOffsetsMatch` with an
`AllowInteriorPad` parameter (tried only as a last resort, after every
other existing retry tier has failed, so no struct an earlier tier
already handles correctly changes shape) and a `PhysicalIndexOut`
declared-to-physical index map out-parameter, recovered on demand by a
new `getStructMemberPhysicalIndex` helper rather than threading the map
through the whole `TypeConverter` registration API. `structHasLeadingOffsetPad`
is now fully subsumed by this generalization and has been removed.
`OffsetStructMemberReorderAccessChainPattern` (plain-memory structs) now
consults the physical-index map directly instead of its own
`Order`/`HasPad`-only remap logic, and gained a guard declining to fire
on a Block/Uniform-handle base pointer at all (it could previously build
an illegal GEP with a `spirv.VulkanBuffer`-typed operand in that case);
`rewriteBlockAccess` (the separate Block/Uniform-handle rewriter) gained
its own matching remap of the `llvm.spv.resource.getpointer` index
operand. Known remaining limitation: a multi-level nested reordered
struct (a member that is itself a reordered struct, indexed via further
chained GEP indices after the initial member selector) is not yet
remapped -- pre-existing, not introduced by this fix. (Confirmed by
H129 below: the 4 `dEQP-VK.ubo.*` cases hitting exactly this limitation
were already failing, for this exact reason, before H129's own fix --
H129 simply unblocked the rest of their shaders enough for the CTS run
to reach them.)

Roadmap H129: the same H124b/H124i matrix-layout narrative (RowMajor
transpose, ColMajor/RowMajor padding) only ever covered *whole-matrix*
member access; a *partial* access into an otherwise fully-representable
matrix member -- `matrix[col]` ("column-select", producing a
`vector<NumRows x T>`) or `matrix[col][row]` ("scalar-element",
producing a scalar `T`) -- still hit a hard decline, since no code path
addressed less than the matrix's own full byte range. Classification of
all 236 real `dEQP-VK.ubo.*` failures in this bucket showed exactly one
shape reachable through `spirv.AccessChain`: column-select (168 RowMajor
/ 68 ColMajor); a second shape, scalar-element, was found mid-session
co-occurring in the *same* shader source as the 236 column-select cases
(so fixing column-select alone produced no measured CTS improvement
until scalar-element access was also handled). SPIR-V's own matrix
indexing is always column-first regardless of physical majorness (a
`spirv.Matrix` is modeled as an array of column vectors at the type
level), so an `AccessChain`'s extra indices past the member selector are
always `[col]` or `[col, row]`, never `[row]` alone or `[row, col]` --
row-select alone is therefore not a reachable shape needing separate
handling.

Both shapes are resolved entirely inside `rewriteBlockAccess`
(`SPIRVToLLVMPatterns.cpp`), with different strategies per shape and
majorness:
  - ColMajor column-select: one logical column *is* one physical major
    entry -- a single, contiguous, `MatrixStride`-sized block -- so
    `member_base + col * Stride` bytes is directly computable via one
    GEP (`array<Stride x i8>` element type, one dynamic index), and an
    ordinary `spirv.Load`/`spirv.Store` of that address as
    `vector<NumRows x T>` reads/writes the right bytes with no dedicated
    pattern needed (this target's vector ABI size for 2/3/4 lanes never
    exceeds a real observed `MatrixStride`).
  - RowMajor column-select: one logical column is scattered across
    `NumRows` separate, non-contiguous row entries, so no single address
    describes it -- `rewriteBlockAccess` instead defers (returns the
    member's own base address unconverted, exactly like the existing
    whole-matrix pattern), and two new dedicated patterns,
    `MatrixColumnLoadPattern`/`MatrixColumnStorePattern` (matched on a
    `spirv::LoadOp`/`StoreOp` with a defining `AccessChainOp` of this
    exact shape), perform the real per-row gather/scatter via a GEP+
    load/store loop, recovering the already-converted column index from
    the original `AccessChain`'s own operand with
    `Rewriter.getRemappedValue()` -- a new API usage pattern in this
    file. A new `getMatrixColumnAccess` helper (mirroring
    `getMatrixWholeAccess`) and `getRowMajorPhysicalMemberType` support
    both patterns, restricted to the non-wrapper shape (see the H132
    gap below).
  - Scalar-element (both majors): simpler than column-select, since one
    scalar element is always exactly one static entry of one physical
    major/minor pair, addressable via a single GEP through a locally-
    built `!llvm.array<MajorCount x MajorEntryTy>` physical type (the
    same physical shape `getPhysicalMatrixMemberType` uses for whole-
    matrix access), with `col`/`row` swapped into major/minor position
    depending on `Layout->IsRowMajor` (since `AccessChain`'s own index
    order is always `[col, row]`, but physical major/minor order depends
    on majorness) -- resolved entirely inline, no dedicated pattern
    needed.

VK-GL-CTS impact: the full `dEQP-VK.ubo.*` sweep (13,240 cases) drops
from 401 to 73 failing cases (5286 to 5614 passing), with zero remaining
"failed to legalize" errors and a case-by-case pass/fail diff against
the pre-fix run confirming zero regressions. New gap discovered while
scoping this fix's own "invalid" decline test (not fixed this session,
filed as roadmap H132): `isMatrixMemberLayoutRepresentable` never
unwraps a `dxc`-wrapper member's array-of-Matrix element type before
checking its decorations, so a wrapper-shape RowMajor/padded-ColMajor
partial matrix access is never declined at all -- a latent, pre-existing
bug, not introduced this session, with no currently-known real CTS case
exercising it.

Roadmap H132 (`isMatrixMemberLayoutRepresentable` wrapper-shape gap,
follow-on to H129 above): the check only ever examined
`Struct.getElementType(Index)` directly to decide whether a struct
member is a matrix needing a `RowMajor`/padded-`MatrixStride`
reinterpretation -- for a `dxc`-wrapper member (`RWStructuredBuffer<
matCxR>`/`StructuredBuffer<matCxR>`, whose member is an `RTArrayType`-of-
Matrix, not a Matrix directly), this always saw the wrapper's array type
and short-circuited to "representable" regardless of the real matrix's
decorations, silently letting a wrapper-shape RowMajor/padded-ColMajor
partial access fall through to the ordinary (wrong) generic GEP path.
Fixed by splitting the function: a new `isMatrixLayoutRepresentable`
holds the original decoration-inspecting body and takes the *already-
resolved* matrix element type as a parameter, while
`isMatrixMemberLayoutRepresentable` becomes a thin wrapper preserving its
exact original (wrapper-blind) behavior for its one remaining caller
(`convertOffsetStructTypeIgnoringDecorations`, deliberately left
unfixed -- see below). `rewriteBlockAccess`'s own matrix-partial-access
branch, which had already unwrapped `SelectedType` to the real
`MatrixType` before this check (via its existing `RuntimeArrayType`-
unwrapping logic for wrapper shapes), now calls the new function
directly. Since `ElementPtr` there already points at the matrix's own
base address regardless of wrapper nesting, this one-line call-site
change is sufficient to make ColMajor-padded column-select and
RowMajor/ColMajor scalar-element wrapper-shape access *work correctly*
(not just decline) -- confirmed against real `feme-opt` output in two new
positive lit tests. RowMajor wrapper-shape column-select still correctly
declines today (`MatrixColumnLoadPattern`/`StorePattern`'s own
`getMatrixColumnAccess` helper still only recognizes the non-wrapper
shape -- an intentional, separately-tracked follow-on), now via a loud
"failed to legalize" diagnostic instead of a silent miscompile, confirmed
with a new negative test. **Deliberately left unfixed**: the general
struct-type-conversion call site (`convertOffsetStructTypeIgnoringDecorations`)
still cannot detect a wrapper-shape non-representable matrix, since doing
so would require constructing a substituted array-of-physical-matrix type
there and risks destabilizing `RowMajorMatrixLoadPattern`/`StorePattern`'s
own already-correct, independent whole-matrix reinterpretation
(`getMatrixWholeAccess`) -- judged high-risk/low-reward given no known
real CTS case exercises this shape. `check-feme`: 3046/3049 passed (3
unsupported), 0 failed. VK-GL-CTS: full `dEQP-VK.ubo.*` sweep re-run, no
regressions (no measurable count change expected, since no known real
case exercises this exact wrapper-partial-access shape).

Roadmap H130: `ResourceAddressOfPattern`, `ArrayedBlockAccessChainPattern`,
and `ResourceArrayAccessChainPattern` (`SPIRVToLLVMPatterns.cpp`) each
decided whether a `spirv.GlobalVariable` was an arrayed block/resource
by comparing `ResourceInfoMap::Count` against `1` (`!= 1`/`<= 1`/`== 1`)
-- but `Count == 1` is also the correct, structurally-computed value for
a genuine single-element array (`T blocks[1];`), numerically
indistinguishable in the map from a truly non-arrayed resource's own
default `Count` of 1. `ResourceAddressOfPattern` therefore built a
single non-arrayed handle directly from the address-of op's own
array-typed pointer (rather than erasing it for the two `AccessChain`
patterns, which build the real arrayed handle at their own leading
access-chain index) -- the target type converter cannot represent an
array-of-`StructType`/array-of-resource pointee as a real
`spirv.VulkanBuffer`/image/sampler handle, silently falling back to a
raw address-space pointer instead, unclassifiable by
`SPIRVResourceLoweringPass`. Fixed all three patterns to gate
structurally instead of on `Count`'s value: `ResourceAddressOfPattern`
now `dyn_cast`s the address-of op's own pointee type to
`ArrayType`/`RuntimeArrayType` directly; `ArrayedBlockAccessChainPattern`
now `dyn_cast`s the pointee similarly (reusing the result for its
existing subsequent code, which already assumed a successful cast);
`ResourceArrayAccessChainPattern` simply drops its redundant, incorrect
early-decline, since its own subsequent `getArrayedResourceCount` call
already performs the correct structural check. Root-caused via a new
permanent `FEME_CPU_LOG_RESOURCE_NORMALIZATION`-gated debug-logging
facility added to `SPIRVResourceLoweringPass` (`SPIRVResourceLowering.cpp`,
modeled on `feme::vulkan::creationErrorLoggingEnabled`), which
immediately pinpointed the exact failing handle
(`dEQP-VK.ubo.random.basic_instance_arrays.1`'s binding 4, an array of
exactly one uniform block instance) -- previously the only symptom was
the generic "cannot normalize" diagnostic with no indication of which
handle or use actually failed classification. New lit tests: a length-1
variant added alongside each existing multi-element case in
`spirv-to-llvm-arrayed-blocks.mlir`/`spirv-to-llvm-resource-arrays.mlir`.
`check-feme`: 3046/3049 passed (3 unsupported), 0 failed, no
regressions. VK-GL-CTS: the full `dEQP-VK.ubo.*` sweep (13,240 cases)
drops from 73 to 5 failing cases (5614 -> 5682 passed), a reduction of
exactly 68 -- the 5 remaining failures are confirmed (by individually
re-running each) to fail for unrelated reasons: 4 for the pre-known
multi-level nested-struct-reorder gap (Roadmap H133, unchanged by this
fix) and 1 newly-isolated distinct "cannot normalize" case (Roadmap
H134, not yet triaged).

Roadmap H134: `convertOffsetStructTypeIgnoringDecorations`'s existing
"array-or-matrix" retry tier (roadmap H101i) only ever looked one level
past a struct member's own type for a bare `VectorType` -- a direct
`spirv.matrix` (whose column type is the vector) or a direct array-of-
vectors (`!spirv.array<N x vector<M x T>>`) -- so an *array of
matrices* (`!spirv.array<N x !spirv.matrix<...>>`, a matrix nested one
array dimension deeper than either shape) fell through every retry tier
untouched, kept at its natural (tightly-packed, alignment-driven)
conversion, which failed to reproduce this member's own declared
offset. Since no other member could substitute for it either, the
whole struct's conversion returned null, cascading up through
`convertUniformBlockType`/`convertBufferBlockType` to the same silent
raw-pointer-handle fallback H130's own investigation above found.
Fixed by adding a third case to the same retry tier: a new
`getTightMatrixType` helper (factored out of the existing direct-matrix
case's own inline logic) builds a matrix's own tight form -- an
`!llvm.array<NumColumns x TightColumn>`, `TightColumn` built by the
existing `getTightVectorArrayType` -- and the new array-of-matrix case
wraps that in one more outer `!llvm.array<N x TightMatrix>` matching
the declared element count. `HasVectorMember`'s own per-member
classification (which gates whether this retry tier is even attempted
at all) is extended identically, since an array-of-matrices member
sharing a struct with no *other* vector/matrix/nested-struct member
would otherwise never reach this tier in the first place. New lit
test: `spirv-to-llvm-array-of-matrix-struct-member.mlir`, verified
against real `feme-opt` output. Root-caused via `dEQP-VK.ubo.random.
all_shared_buffer.26` (isolated by H130's own closing triage as a
distinct "cannot normalize" case) -- a `float4x3 m[5]` `RowMajor`
member of an explicitly-offset Uniform block. `check-feme`: 3047/3050
passed (3 unsupported), 0 failed, no regressions. VK-GL-CTS: the exact
failing case now passes outright (correct pixel output, confirming the
`RowMajor` data itself loads correctly, not merely that the type
converts); the full `dEQP-VK.ubo.*` sweep (13,240 cases) drops from 5
to 4 failing cases (5682 -> 5683 passed), exactly the expected 1-case
improvement, with the remaining 4 confirmed to be precisely H133's own
already-known nested-struct-reorder bucket, unchanged.

Roadmap H133: `OffsetStructMemberReorderAccessChainPattern` and
`rewriteBlockAccess`'s own fallback GEP path each only ever remapped the
*first* struct-member selector past their own scoping point to its
physical (post-reordering/padding) index, forwarding every further index
unchanged -- exactly wrong once a member reached by one of those further
indices is itself a reordered/padded struct (e.g. a `Block`'s member is
itself a struct whose own member is itself another struct needing
interior-gap padding). Fixed by adding `remapNestedStructMemberIndices`,
which generalizes `getStructMemberPhysicalIndex`'s single-level remap
(Roadmap H129) to an arbitrary chain depth: it walks an access chain's
remaining indices against the SPIR-V type tree, remapping every constant
struct-member selector it finds via the existing single-level helper,
transparently passing through `ArrayType`/`RuntimeArrayType` levels
(homogeneous, no remap needed), and stopping at the first matrix/vector/
scalar leaf. Wired into both patterns' tail GEP-building paths.

Root-causing why one of the four known cases still failed after the
above alone uncovered a second, distinct, pre-existing bug, unrelated to
access-chain remapping: `convertOffsetStructTypeIgnoringDecorations`
converted a struct-typed member via `Converter.convertType`, relying on
`TypeConverter`'s own type-conversion cache (keyed only on the raw
SPIR-V type) to return a consistent answer -- but that cache could
return a stale/incorrect result computed for a *different* calling
context, since nothing about a struct's own conversion is actually
context-dependent, only the (buggy) cached value was. Separately,
`getTightNestedStructType` (the array-or-matrix retry tier's own
nested-struct substitution, Roadmap H101s) tightened every vector/
matrix leaf while preserving member count/order verbatim, but never
reproduced an *interior* gap the nested struct's own declared offsets
might still need between two now-differently-sized tightened members --
correct only when the tightened, gap-free layout happens to already
match those offsets. Fixed both: a struct-typed member is now always
converted via `convertOffsetStructTypeIgnoringDecorations` directly
(bypassing the type-converter cache entirely -- safe, since that
function is a pure function of its own two arguments and cheap to
recompute given an already-necessary earlier conversion), and
`getTightNestedStructType` now runs its own `layOutStructIfOffsetsMatch`
pass (natural layout first, then interior-pad) over its tightened member
list whenever the nested struct declares offsets, degrading to its
prior (already-correct) behavior whenever no gap is actually needed.
New lit test: `spirv-to-llvm-nested-struct-reorder.mlir` (a two-level
-deep reordered/padded struct member, accessed via a dynamic-column
matrix selector). `check-feme`: 3048/3051 passed (3 unsupported), 0
failed, no regressions. VK-GL-CTS: all 4 known H133 cases
(`all_shared_buffer.47`, `nested_structs_arrays_instance_arrays_
compute.4`/`.17`, `nested_structs_compute.14`) now pass outright; the
full `dEQP-VK.ubo.*` sweep (13,240 cases) drops from 4 to 0 failing
cases (5683 -> 5687 passed).

entry's own mesh-dispatch call, had no `ConvertSPIRVToLLVMPass` conversion
pattern at all before this milestone -- unlike `spirv.EXT.SetMeshOutputs`,
which `SetMeshOutputsEXTConversionPattern` already converted, nothing
handled this op, so every real `with_task_shader` case failed to legalize.
Closed by mirroring `SetMeshOutputs`'s own precedent through the whole
pipeline: a new, non-overloaded `StageOpKind::EmitMeshTasks`
(`feme.stage.emit_mesh_tasks`, `StageOps.h`/`.cpp`), a new
`EmitMeshTasksEXTConversionPattern` (`SPIRVToLLVMPatterns.cpp`) that -- since
`spirv::EXTEmitMeshTasksOp` is itself a SPIR-V *terminator*, unlike
`SetMeshOutputsEXT` -- replaces the op with both the new call *and* a real
`llvm.return`, deliberately dropping the op's optional payload-identifying
pointer operand (its bytes were already written by a separate, earlier
`feme.stage.task.payload.store` call), the matching masking/widening/
uniformity-classification plumbing (`StageMaskCalls`, `Linearize`,
`SIMDize`, `WaveUniformity`), and a CPU lowering
(`TaskPayloadWrapperPass::lowerEmitMeshTasks`) writing the group-count
triple through a new trailing `task_mesh_group_count` wave-body parameter
into `FemeTaskArgs::MeshGroupCount` -- a field (and `EntryWrapper.cpp`'s own
load of it into `Env.TaskMeshGroupCount`, and `Executor::executeDraws`'s own
read-back into `AmplificationDispatchQueue::create`) all already scaffolded
by an earlier milestone, so this closed the very last unwired link in a
chain that was otherwise already complete.

Roadmap H6t: verifying H6s's own fix via a real `deqp-vk` re-run of a
`with_task_shader` case found two further bugs of its own, both closed in
the same milestone. First, `TaskPayloadWrapper.cpp`'s catch-all diagnostic
(the "unexpected stage op left for the task payload wrapper" error) fired
on *any* leftover `CallInst`, not only a genuinely-unlowered `feme.stage.*`
call -- the exact same over-broad-catch-all class of bug `MeshOutputWrapper.cpp`
had before an earlier milestone's own fix -- wrongly rejecting H6s's own
newly-legalized `feme.stage.emit_mesh_tasks` call itself. Closed by gating
the diagnostic on `isStageOpCall(*CI)`, mirroring that earlier fix exactly.
Second, once that was fixed, a real, previously-undiscovered gap surfaced:
the task stage's own `gl_DrawID` (SPIR-V `DrawIndex`) input load has no
lowering case in `TaskPayloadWrapperPass` at all -- an earlier milestone
only fixed the *mesh*-stage side of this identical builtin, since its own
CTS re-run never exercised a `with_task_shader` case where the task stage
also reads it. Closed by mirroring that mesh-stage fix for the task stage:
`FemeTaskArgs::Reserved32` (an existing, same-sized alignment-padding
field) renamed to `DrawID`; `TaskResources`/`PreparedTaskBatch` thread it
through `ResourceHeap.h`/`.cpp`; `Executor.cpp`'s task-stage dispatch path
sets it from `MeshDrawCommand::DrawID`; `EntryWrapper.cpp` loads it as a
new `Env.TaskDrawID` wave-body value via a new `task_draw_id` known
parameter name; and `TaskPayloadWrapper.cpp` gained a matching
`lowerTaskInputLoad` helper (mirroring `lowerMeshInputLoad`) dispatched for
`SignatureSystemValue::DrawID`. `TaskPayloadWrapperPass::run` also needed a
fix to re-derive its `WaveBodyEnv` against the freshly-spliced function
*after* `appendTaskPayloadParams` runs, since splicing invalidates any
previously-captured `Argument*` pointers -- mirroring
`MeshOutputWrapperPass::run`'s own precedent for the identical hazard.

Roadmap H6u: a real `deqp-vk` re-run of a `with_task_shader` case, once
H6s/H6t no longer blocked it, surfaced a `vkCreateGraphicsPipelines`
rejection ("a stage's root-constant span is not fully covered by a
`VkPushConstantRange` visible to it in its `VkPipelineLayout`") in a
completely different subsystem: `GraphicsPipeline.cpp`/`Pipeline.cpp`'s
own push-constant-range pipeline-layout coverage check. Root-caused via
the CTS's own source: a `with_task_shader` case shares one push-constant
struct across the mesh and task stages, with the task stage's own GLSL
block declared using a nonzero leading `layout(offset=N)` -- a real,
legal SPIR-V shape whenever multiple stages share one push-constant
block, each reading only its own, increasing-offset portion. This
project's own push-constant reflection tracked only the *highest*
accessed byte (`RootConstantSize`), never the *lowest* -- so a stage
accessing only bytes `[12,20)` of a shared 20-byte block was
indistinguishable, at reflection time, from one accessing all of
`[0,20)` -- and the pipeline-layout coverage check always demanded the
*entire* `[0, RootConstantSize)` span be covered by a stage-visible
range, rejecting the task stage's own perfectly correct
`[12,20)`-only-covering range for leaving mesh-only bytes `[0,12)`
"uncovered", even though the task shader never reads them. This is the
same architectural family of bug as H6q's earlier "assumes a struct's
own layout always starts at byte 0" gap, but at the
push-constant-*size-reflection* layer rather than the
SPIR-V-to-LLVM struct-conversion layer -- and, unlike H6q, a pure
validation-time fix with zero runtime-correctness implications (the
runtime `RootConstants` pointer, per `CommandBuffer.cpp`, always points
at the push-constant buffer's own absolute byte 0 regardless of stage,
so the existing GEP-with-absolute-offset load-rewriting logic needed no
change at all). Closed by threading a new `RootConstantMinOffset` field
alongside the existing `RootConstantSize` through the entire reflection
pipeline: `lowerSPIRVPushConstantAccess` (`SPIRVPushConstantLowering.h`/
`.cpp`) now returns a `PushConstantAccessSpan{MinOffset, MaxOffset}`
instead of a bare size; `ResourceInfo`/`StageArtifactInfo`
(`ResourceInfo.h`/`.cpp`, `ArtifactAbiVersion` bumped 5->6) gain the new
field, threaded through all three producers of the shared
`!feme.cpu.resources` metadata node (`SPIRVPushConstantLowering.cpp`'s
own `run()`, `SPIRVResourceLowering.cpp`'s combined
bound-resource-plus-push-constant case, and
`ResourceLowering.cpp`/`RootConstantLowering.cpp`'s DXIL root-constant
paths -- the latter two always emitting `0`, since a register-bound
root constant's own view always starts at byte 0); and
`pushConstantsCoverRootConstantSize` (`Pipeline.h`/`.cpp`) now takes a
`RootConstantMinOffset` parameter and checks coverage only over
`[RootConstantMinOffset, RootConstantSize)`, with every per-stage call
site in `GraphicsPipeline.cpp` (and the one compute-pipeline call site
in `Pipeline.cpp`) passing each stage's own reflected
`ResourceInfo::RootConstantMinOffset`.

## Command Buffers

Command buffers record a compact typed stream in command-pool-owned storage.
They do not execute commands at record time. Each record contains an opcode
and an aligned payload, with owned copies of variable-sized data where Vulkan
requires recording-time capture.

The first command set is:

- Bind compute pipeline.
- Bind descriptor sets and dynamic offsets.
- Push constants.
- Dispatch, dispatch base, and dispatch indirect.
- Fill, update, and copy buffers.
- Reset query pool, begin/end query, write timestamp, and copy query results.
- Pipeline barriers sufficient for supported host/buffer operations.
- Set/reset events and wait events, if events are advertised.
- Execute secondary command buffers.
- Begin/end debug labels as no-op metadata.

`vkCmdDispatchBase` is core in Vulkan 1.1 and cannot be omitted, but
`FemeDispatchArgs` carries only `GroupID` and `GroupCount` with no base offset.
The ICD emulates it by offsetting the `GroupID` it passes to `invokeGroup`
while still reporting the original dispatch size as `GroupCount`, so that
`NumWorkgroups` stays specification-correct. If a future FeMe ABI adds a base
field, the emulation collapses into it.

`vkCmdUpdateBuffer` is capped at 65536 bytes and requires 4-byte aligned offset
and size; `vkCmdFillBuffer` has the same alignment rule. Both bounds are
enforced at record time, and the update payload is copied into command-pool
storage, so both feed the command stream's checked size accounting.

Execution maintains explicit state containing the current compute pipeline,
descriptor sets, dynamic offsets, and push constants. A dispatch command
captures or prepares the state required by its pipeline, validates indirect
arguments if applicable, and schedules its workgroups.

Secondary command buffers are interpreted into the primary execution state.
Simultaneous-use support requires immutable command streams and submission-local
execution state; no cursor or bound state may be stored back into the command
buffer during execution.

**Status (V3): done as specified above.** Every row of the first command set
now has a real implementation; `debug labels` remain unimplemented (still
harmless to omit, matching Vulkan's optional-feature convention for a
debugging aid). `executeCommandBuffer`'s per-command interpretation loop is
`executeCommandsInto`, taking the bound-pipeline/descriptor-set/push-constant
state by reference so `vkCmdExecuteCommands` recurses into it for a
secondary buffer's own commands without any state living on the command
buffer object itself.

**Status (roadmap E6): `vkCmdBindDescriptorSets2`/`vkCmdPushConstants2`
(`VK_KHR_maintenance6`) are pure argument-shape wrappers around
`vkCmdBindDescriptorSets`/`vkCmdPushConstants` above, recording into the
identical shared state -- neither `VkBindDescriptorSetsInfo`'s `stageFlags`
nor `VkPushConstantsInfo`'s `layout`/`stageFlags` changes what gets
recorded, since this state is already shared across every pipeline bind
point rather than kept per-bind-point. `vkCmdPushDescriptorSet2` remains
unimplemented, deferred to roadmap F12's `pushDescriptor` groundwork.

## Queues, Scheduling, and Synchronization

Each `VkQueue` is an ordered stream. (Roadmap `L228(h)`/`L228(i)`) Each queue
owns a dedicated `QueueExecutor` worker thread (`Sync.h`/`Sync.cpp`,
`Objects.h`'s `Queue`): `vkQueueSubmit`/`vkQueueSubmit2` parse each
submission's waits/command buffers/signals on the calling thread (reading only
caller-supplied structs and already-existing objects, so this is safe without
touching shared mutable state), enqueue one task per `VkSubmitInfo`/
`VkSubmitInfo2` onto that queue's own worker thread, and return immediately --
never blocking the calling thread on an unmet wait. This is required, not
merely preferred: a submission chain shaped like
`dEQP-VK.synchronization*.timeline_semaphore.{one_to_n,wait_before_signal}`
submits a whole dependent chain up front across one or more queues, releasing
it later with a single host `vkSignalSemaphore` call from the same thread that
issued every `vkQueueSubmit` in the chain. A driver whose `vkQueueSubmit`
blocks in-call on an unmet wait can never reach that releasing call and
deadlocks outright.

Within a dispatch, independent workgroups can run on the device worker pool.
Each workgroup receives private groupshared storage. Commands before and after
the dispatch remain ordered according to the queue and barrier model.

Draws use the same pool: the rasterizer's screen tiles for one draw are claimed
from an atomic cursor by up to `getMaxConcurrency()` pool workers, and the draw
joins its task group before the next command runs. Per-tile statistics and
occlusion counts are accumulated tile-locally and published under a mutex, so
results are independent of the worker count.

The pool (`Device::ComputePool`, `Objects.h`) uses every hardware thread by
default; its threads start lazily on first use. `FEME_VULKAN_THREADS=N`
(1..1024) caps it; unset or malformed values fall back to the default.
`FEME_VULKAN_THREADS=1` makes dispatches and draws run sequentially, which is
useful for debugging and for checking that results do not depend on
scheduling.

The scheduling layers are therefore:

```text
queue order (each queue's own QueueExecutor worker thread, FIFO)
  -> submission order
    -> command-buffer order
      -> command order
        -> parallel workgroups within one dispatch, or parallel tiles within
           one draw
```

A single queue's own worker thread processes its FIFO task queue strictly in
order, so any submission sequence that only ever uses one `VkQueue` observes
bit-for-bit identical ordering to a synchronous implementation -- only genuinely
multi-queue scenarios, where two independent worker threads run concurrently,
are behaviorally new versus the retired synchronous-execution model.

For the initial coherent host-memory device, many cache operations collapse to
compiler fences and task dependencies, but Vulkan execution dependencies still
matter. A pipeline barrier cannot be treated as a universal no-op: it must
ensure earlier worker tasks covered by the source scope complete before later
commands in the destination scope start.

The first implementation gives that a deliberately coarse but obviously correct
meaning: a barrier is a join. Executing a `vkCmdPipelineBarrier` drains every
worker task previously scheduled by the command buffer under execution, then
issues an acquire/release fence pair, then continues. Per-resource dependency
tracking that would let independent tasks straddle a barrier is an optimization
to be added later with tests, not the initial semantics. The same join applies
at submission boundaries, at `vkCmdWaitEvents`, and before any host-visible
result is reported through a fence or semaphore.

Synchronization objects use monotonically changing state under a mutex and
condition variable:

- A fence becomes signaled after all work in its submission completes.
- A binary semaphore transitions between unsignaled and signaled and is
  consumed by a wait.
- A timeline semaphore stores a monotonically increasing 64-bit value.
- An event stores device-set/reset state and participates in command execution.
- (Roadmap `L354`) A query pool's own per-query `Available`/`Active`/`Values`
  state is likewise kept under a mutex and condition variable: `vkCmdBeginQuery`/
  `vkCmdEndQuery` mutate it from a `QueueExecutor` worker thread while
  `vkGetQueryPoolResults` observes it from the calling host thread, genuinely
  concurrently since `L228(h)`/`L228(i)` made submission asynchronous.
  `VK_QUERY_RESULT_WAIT_BIT` performs a real blocking wait (the same
  `getSafetyNetTimeoutNs()`-bounded pattern every other wait in this section
  uses) rather than sampling availability once and reporting `VK_NOT_READY`
  for a query whose ending command buffer simply hasn't finished executing
  yet on its own worker thread.

The queue executor waits without holding object-global locks needed by another
queue to signal. Device loss is latched once: subsequent queue/device operations
return `VK_ERROR_DEVICE_LOST`, and all pending host waits are awakened (in
practice, fence, timeline-semaphore and query-result host waits re-check
`isLost()` in slices of at most 50 milliseconds, excluding host scheduling
delays). There is no separate broadcast-wake channel.
Event status and query/timeline waits report retained loss even when called
after the failed work has already drained.

Every synchronization primitive's own state (`Fence`/`Semaphore`, both the
binary and timeline sides) is now genuinely mutex/condition-variable
protected, not only timeline semaphores: since `L228(h)`/`(i)`, a binary
semaphore or fence can legitimately be signaled by one queue's worker thread
while a different queue's worker thread (or the host, via
`vkWaitForFences`/`vkSignalSemaphore`) blocks waiting on it -- the same
genuine cross-thread race that `L228(a)` first required a timeline
semaphore's own wait/signal pair to handle correctly. A `vkQueueSubmit` that
enqueues a task and returns before that task's own waits are satisfied means
even same-queue-looking waits may now resolve from a different OS thread than
the one that issued them.

A genuinely unbounded host wait on a timeline semaphore is, in principle,
correct per the Vulkan spec (`vkWaitSemaphores`'s `UINT64_MAX` timeout means
"wait forever," and `vkQueueSubmit` takes no timeout parameter at all). In
practice this driver bounds **inactivity**, rather than total runtime, for
unbounded host waits and internal queue waits. Explicit finite Vulkan wait
timeouts are honored independently: completion progress neither extends them
nor shortens them to the development watchdog budget.
`FEME_VULKAN_SAFETY_NET_TIMEOUT_MS` overrides the default five-second
inactivity budget. Completed workgroups and commands advance monotonic
progress timestamps; watchdog polls and loop iterations do not.

Progress is scoped to the awaited work. Fences observe their producing queue,
including prerequisite tasks ahead of their signal. Pending semaphore signals
weakly reference submission progress and its producing queue; expired signals
and signals below the awaited timeline value do not keep a wait alive. Actual
timeline counter advancement also counts as progress. For wait-all, every
unsatisfied dependency must remain within its budget; for wait-any, one
progressing candidate is sufficient. No device-global heartbeat allows a busy
unrelated queue to hide a stalled dependency.

`FEME_VULKAN_EXECUTION_TIMEOUT_MS` optionally sets a separate hard execution
limit, disabled by default. Progress cannot extend this limit. It applies to
guarded dispatches and unbounded/internal waits; explicit finite caller
deadlines remain independent. A host-wait timeout is not itself shader
cancellation.

Compute pipelines with potentially nonterminating loops enable the CPU
target's existing cooperative-execution guard. Standard promotion exposes
ordinary function-local induction variables to loop analysis. Constant
maximum backedge counts and zero-based unit-step integer counters tested
with strict less-than bounds prove finite loops; changing resource
bounds cannot let those counters wrap before the header comparison fails.
Other loops retain cooperative entry/backedge/barrier-region polls.

Each guarded dispatch borrows a shared cancellation context through the
workgroup scheduler's join, including direct/base/indirect dispatches and
secondary command buffers. Its inactivity deadline uses the synchronization
safety-net budget minus two host device-loss poll slices, capped at half a short budget,
so the default five-second policy leaves 100 milliseconds for propagation.
Only completion of another workgroup in this dispatch resets that deadline;
activity in other dispatches or queues cannot extend it.
Failure is retained in the context. Watchdog loss is published to the device
only after every scheduled workgroup returns, before command execution
reports its error. This repairs the original intentional-infinite compute
case and permits safe queue/device teardown without killing native threads.

This is not a general GPU-style TDR implementation. Proven finite kernels
retain their previous unguarded execution, but their workgroup completions now
keep relevant host waits alive. A single workgroup taking longer than the
inactivity budget without completing can still need a larger budget: arbitrary
loop iterations cannot prove termination. Other shader stages and broader cross-queue recovery
need independent verification. The experimental device-loss CTS case itself
requests five-second waits: raising the global safety-net budget for that
case also delays cancellation and can produce its timeout quality warning.
Verify default recovery separately from larger-budget finite stress cases.
`QueueExecutor::waitIdle` (backing `vkQueueWaitIdle`/`vkDeviceWaitIdle`) uses a
deliberately longer inactivity budget (four times a single task's own internal
safety net), reset by completed commands, workgroups, and queue tasks, so it
comfortably outlasts a task's stalled internal wait rather than racing it.


## Pipeline Cache

The first cache may be process-local and store compiled kernels by a strong key
over:

- SPIR-V bytes and selected entrypoint.
- Specialization data.
- Pipeline-layout binding map and push-constant ranges.
- FeMe/LLVM versions, CPU target triple, CPU feature policy, wave size, and
  optimization/robustness options.
- CPU runtime ABI and artifact ABI versions.

`vkGetPipelineCacheData` must not serialize ORC pointers or process addresses.
Persistent cache support therefore depends on a FeMe API that emits relocatable
object code plus complete `ArtifactInfo`, and a loader that can safely recreate
a `CompiledKernel`. Until then, the command may return a valid empty cache blob
with the driver header and retain only in-process entries.

The blob handed to `vkCreatePipelineCache` is fully attacker-controlled input:
it is typically loaded from a file the application wrote earlier and may have
been tampered with. Once object code is serialized, deserializing it is a
direct code-execution vector. The format must therefore:

- Begin with the specification-mandated header, validated for length, vendor
  ID, device ID, and pipeline cache UUID before any further byte is read.
- Carry a cryptographic digest over the payload, checked before use.
- Bounds-check every internal offset and count with checked arithmetic, and
  treat any inconsistency as a cache miss.
- Treat *any* validation failure as an empty cache, never as an error and never
  as a partial load. Vulkan explicitly permits ignoring stale or invalid cache
  data.
- Be excluded from the trust boundary entirely under a build option, so that
  security-sensitive embedders can disable persistent cache loading.

**Status (V4):** `feme::vulkan::PipelineCache` (lib/Vulkan/PipelineCache.h/cpp)
implements the process-local strong-key cache above, keyed by
`computePipelineCacheKey` over exactly this section's listed inputs (the
device's own `pipelineCacheUUID` already folds in the FeMe/LLVM
versions/CPU target triple/feature policy/wave size row, so the key itself
does not need to re-derive it separately). The blob format's every bullet
is implemented (`parsePipelineCacheBlob`/`serializePipelineCacheBlob`,
fuzzed by `feme-vulkan-pipeline-cache-fuzzer`, gated by the
`FEME_VULKAN_TRUST_PIPELINE_CACHE_DATA` build option), but -- as this
section's own sketch anticipated -- it carries no relocatable object code
(`CompiledStage`/`CompiledKernel` still has no such API), so persistent
data round-trips a key set only, letting a *fresh* process recognize "this
was known-good before" without letting it skip recompilation; a hit
within the same process (the same `VkPipelineCache` object) does skip it,
sharing one `CachedPipelineArtifact`.

**Status (roadmap L125(o)):** `computeGraphicsPipelineCacheKey` originally
omitted the "Specialization data" bullet above entirely for every graphics
stage, even though `compileGraphicsStage` genuinely folds a stage's
`VkSpecializationInfo` into the compiled code (mirroring
`computePipelineCacheKey`'s own compute-stage handling) -- two graphics
pipelines built from the same shader module and entry point but differing
specialization data collided on the same key and silently reused each
other's stale compiled artifact. Fixed by threading a
`SpecializationOverride` list per stage through
`computeGraphicsPipelineCacheKey` and hashing each the same way the compute
key already does (`PipelineCache.cpp`'s `hashSpecializationOverrides`,
shared by both key functions). See `VulkanCTSReport.md`'s own L125(o)
section for the CTS repro and re-verification.

**Status (roadmap L89c):** the cache above is no longer consulted only when
the application supplies a `VkPipelineCache`. A `VkPipelineCache` is opt-in
in Vulkan, and much real software (and much of the CTS) never creates one --
which costs a GPU driver only a comparatively cheap native shader compile
per repeated creation, but costs this CPU/JIT-based ICD seconds of LLVM
codegen. Each `VkDevice` therefore owns an *implicit* `PipelineCache`
(`Device::getImplicitPipelineCache`, Objects.h) that
`vkCreateComputePipelines`/`vkCreateGraphicsPipelines` consult on **every**
creation, keyed by exactly the same `computePipelineCacheKey`/
`computeGraphicsPipelineCacheKey` an application-supplied cache uses -- so
it can never make two differently-keyed creations collide. The specification
explicitly anticipates implementations keeping caches of their own beyond
the application's, and an implicit hit is observationally indistinguishable
from a fast compile, with two deliberate exceptions:

- It must not report `VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_
  CACHE_HIT_BIT`, which specifically means the *application's* cache
  supplied the pipeline, so only an application-cache hit sets it.
- An implicit hit still populates the application's cache when it supplied
  one, so an application that did create a cache still observes the
  application-cache hit it expects on a later identical creation, rather
  than missing forever behind the implicit cache.

Consequently a creation carrying `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_
COMPILE_REQUIRED_BIT` now *succeeds* on an implicit hit, which is exactly
what that bit asks for: no compile was required to satisfy the request.

Because an implicit cache is never destroyed before its device, and would
otherwise retain every artifact the application ever compiled,
`PipelineCache` takes an optional entry bound with insertion-order
eviction. It is unbounded by default -- so every application-created cache
behaves exactly as before -- and only the implicit cache sets one (256
entries per table, far above any plausible working set, since the bound
exists solely to stop unbounded growth). Evicting is always safe: a live
`VkPipeline` holds its own `shared_ptr` to its artifact, so an eviction can
only cost a future recompile, never invalidate anything in use. Insertion
order rather than access order is deliberate: at a bound this far above the
working set the choice of victim is not performance-relevant, and it keeps
`lookup` a non-mutating operation.

**Status (roadmap E9):** `VK_EXT_pipeline_creation_cache_control`'s two
bits are both honored as flag-only additions to the object model above,
per this milestone's own scope (Roadmap.md's E9 row). A `VkPipeline`
creation carrying `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_
BIT` that misses every cache consulted for it (the application's, if any,
and -- since roadmap L89c -- the device's implicit one) reports
`VK_PIPELINE_COMPILE_REQUIRED` and leaves that pipeline null instead of
compiling for real (`vkCreateComputePipelines`/`vkCreateGraphicsPipelines`
in Pipeline.cpp/GraphicsPipeline.cpp); a more severe result elsewhere in
the same batch still wins, per the extension's own spec. A
`VkPipelineCache` created with `VK_PIPELINE_CACHE_CREATE_EXTERNALLY_
SYNCHRONIZED_BIT` skips `PipelineCache`'s internal mutex entirely (the
caller has promised there is no concurrent access to synchronize
against); without it, `lookup`/`insert`/`lookupGraphics`/`insertGraphics`
-- the four accessors `vkCreateComputePipelines`/
`vkCreateGraphicsPipelines` call -- take that mutex, since `pipelineCache`
is not one of those two commands' own externally-synchronized parameters
by default. `merge`/`keys` (`vkMergePipelineCaches`/
`vkGetPipelineCacheData`) never lock: their own parameters are always
host-synchronized by the base spec, with or without this extension's bit.

**Status (roadmap E19):** `VK_EXT_pipeline_creation_feedback`'s
`VkPipelineCreationFeedbackCreateInfo`, chained onto either pipeline-
creation command's `pNext`, is filled by a new shared
`fillPipelineCreationFeedback` (Pipeline.cpp): `VALID_BIT` is always set
(a pipeline that reaches the call already compiled successfully --
compile failures and a cache-miss-with-`FAIL_ON_PIPELINE_COMPILE_
REQUIRED_BIT` both skip it entirely), `APPLICATION_PIPELINE_CACHE_HIT_
BIT` is added exactly when `lookup`/`lookupGraphics` above found a real
hit, and every `duration` (the one overall feedback and each per-stage
one) is honestly `0` -- this ICD has no per-stage compile-timing
instrumentation to report a real number from, and the specification
permits `0` as a valid (if uninformative) answer rather than requiring a
fabricated estimate.

## Graphics, Presentation, and Window-System Integration

Everything above describes a compute-only device, and milestones V0–V5 build
exactly that. This section is the Vulkan-side content for the graphics
milestones V6–V8 below. It exists because
[FeMeGraphicsDesign.md](FeMeGraphicsDesign.md) deliberately does not own it:
that document supplies the FeMe-side stage ABI, image/sampler model, and
software rasterizer, and states that the Vulkan-side milestones — the graphics
queue family, `VkRenderPass`/dynamic rendering, graphics pipeline state, and
the WSI decision — still have to be written here.

### Ownership boundary

The boundary drawn in "Summary" does not move for graphics. The graphics core
owns stage identity, signature reflection, the `feme.stage.*`/`feme.image.*`
operations, stage compilation into `CompiledStage`, and the software
rasterizer's normalized pipeline and prepared-draw descriptions. This ICD owns
every Vulkan concept those know nothing about:

| Vulkan concept | Owner |
|---|---|
| Graphics queue family, `VkQueueFlags`, submission order | ICD |
| `VkRenderPass`, subpasses, dependencies, dynamic rendering | ICD |
| `VkPipeline` graphics state, dynamic state, pipeline layout | ICD |
| `VkImageLayout` transitions, attachment load/store ops | ICD |
| Draw commands, vertex/index buffer binding, indirect draw | ICD |
| Surfaces, swapchains, present modes, image acquisition | ICD |
| Stage compilation, interpolation, coverage, blend math, tests | Graphics core |
| Image layout math, format conversion, sampling | Graphics core |

The rule is the same one the compute path follows: the ICD translates Vulkan
state into a normalized prepared draw and hands it over; `FeMeGraphics` must
not acquire knowledge of `VkRenderPass`, `VkFramebuffer`, or a swapchain.

### Graphics queue family

"Queue families" above exposes one family with `VK_QUEUE_COMPUTE_BIT |
VK_QUEUE_TRANSFER_BIT`. Adding graphics does **not** add a second family: a
single software device with one worker pool has no independent graphics
engine, and reporting two families would be an untruthful description of the
hardware model. `VK_QUEUE_GRAPHICS_BIT` is instead added to the existing
family, which is also what an application expects from a universal queue.

That bit may only be set once G3 *and* G4's completion tests pass for every
format and state combination the driver reports, per the capability rule both
this document and FeMeGraphicsDesign.md state. There is no intermediate
"graphics bit set, draws unimplemented" configuration: a queue advertising
graphics must accept every core graphics command on it.

Consequences that must land with the bit, not after it:

- `timestampValidBits`, pipeline-statistics queries, and occlusion queries are
  evaluated against the graphics pipeline, not only dispatch.
- `VkPhysicalDeviceLimits`' viewport, attachment, sample-count, vertex-input,
  and interpolation limits stop being unreachable and become contracts, and
  every one of them is checked at pipeline creation and at draw time.
- `subgroupSupportedStages` grows beyond compute only as the corresponding
  stage's wave lowering is demonstrated by tests.

  **Deviation, found while re-scoping for a full graphics implementation:
  this did not land with the bit.** V6 shipped `VK_QUEUE_GRAPHICS_BIT`
  (`PhysicalDeviceInfo.cpp`) with `SubgroupSupportedStages` still hardcoded
  to `VK_SHADER_STAGE_COMPUTE_BIT`, even though vertex/fragment stages
  already share `feme::cpu::WaveLoweringPass` with compute (no stage gating
  exists in that pass; only the derivative/quad ops it lowers are restricted
  to wave sizes 4 and 8, per roadmap R28). Advertising the vertex/fragment
  bits truthfully still needs its own CTS-measured demonstration before the
  bits are set, per "Advertise only what passes" — this note exists so the
  gap is tracked rather than assumed closed by V6, and roadmap V7 is where
  it is scheduled to close (see Roadmap.md).

### Render passes and dynamic rendering

Both entry points are required. `VkRenderPass`/`VkFramebuffer` is core in every
version this driver can advertise, and `VK_KHR_dynamic_rendering` (core in
1.3) is what current applications and the CTS increasingly use.

They are not implemented twice. The ICD normalizes both into one internal
*render-target binding*: an ordered attachment list with format, sample count,
load/store or resolve behavior, clear value, and read-only-ness, plus the
render area. A `VkRenderPass` is compiled at creation time into a sequence of
these, one per subpass, with its dependency graph resolved into the same join
semantics "Queues, Scheduling, and Synchronization" already defines for
`vkCmdPipelineBarrier`. `vkCmdBeginRendering` builds one directly.

Subpasses get the deliberately coarse treatment first: each subpass boundary
is a full join and, where the attachment's store/load ops require it, an
attachment resolve or clear. Tile-local subpass merging, and therefore
`VK_ATTACHMENT_LOAD_OP_LOAD` from an input attachment without a round trip
through memory, is an optimization to be added with tests. Roadmap C5 closes
only the object-model half of input attachments: a render pass now accepts and
retains input-attachment references, and the matching
`VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT` descriptor kind is materialized as an
ordinary read-only image binding, but a shader-side SPIR-V `subpassInput`
read is still a separate lowering step rather than silently pretending one
exists.

Attachment layout transitions are tracked, validated, and — for the internal
tiled layouts FeMeGraphicsDesign.md's "Texture layout and formats" permits —
may be real conversions. They may never be silently ignored: a layout the
driver cannot honor fails at render-pass creation, not at draw time.

**Status (roadmap C6): `VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT`/
`imagelessFramebuffer` implemented.** `vkCreateFramebuffer` accepts a
framebuffer whose attachment views are deferred to each render-pass instance
(`VkRenderPassAttachmentBeginInfo` at `vkCmdBeginRenderPass`) rather than
bound at creation time; only the chained `VkFramebufferAttachmentsCreateInfo`
(attachment count, and, where a candidate view-format list is given, at
least one format-compatible entry) can be validated eagerly, with the same
format/sample-count/size check `vkCreateFramebuffer`'s concrete path already
performed deferred into `buildRenderTargetBinding` (`CommandBuffer.cpp`)
instead. This needed no layered-rendering support at the time: an imageless
framebuffer was exactly as single-layer as a concrete one (`vkCreateFramebuffer`'s
`layers != 1` rejection was untouched), so it stayed in scope even though
`multiview` itself did not (see "Physical Device and Capabilities"'s
"Limits and features" status note) -- roadmap H2 below lifts that
restriction for both.

**Status (roadmap H2): layered rendering and `multiview` implemented.**
`vkCreateFramebuffer`'s `layers != 1` rejection and `vkCreateRenderPass`/
`vkCreateRenderPass2`'s nonzero-`viewMask` rejection are both gone:
`vkCreateFramebuffer` now only requires `layers != 0` and validates each
bound attachment view's own `layerCount` against it
(`isCompatibleAttachmentView`'s new `Layers` parameter); a classic
`vkCreateRenderPass` reads `VkRenderPassMultiviewCreateInfo` from `pNext`
the way `vkCreateRenderPass2` reads `VkSubpassDescription2::viewMask`
directly, both landing in the same new `SubpassDescription::ViewMask`
field (`RenderPass.{h,cpp}`). `VK_DEPENDENCY_VIEW_LOCAL_BIT` and a nonzero
`VkSubpassDependency2::viewOffset` are both accepted (not merely tolerated):
like every other subpass dependency, the per-view join either describes is
already satisfied by this ICD's strictly sequential execution, so neither
needs any tracking of its own. `RenderTargetBinding` grows a matching
`Layers`/`ViewMask` pair (`buildRenderTargetBinding` reads them from the
framebuffer/subpass; `vkCmdBeginRenderingKHR` reads `VkRenderingInfo::
layerCount`/`viewMask` the same way for dynamic rendering), and `resolve
AttachmentView` (`RenderPass.cpp`) now returns every requested array layer
of a view (`VK_IMAGE_VIEW_TYPE_2D_ARRAY` accepted alongside plain `_2D`)
instead of only layer 0, addressed layer-major via the existing
`AttachmentView::ArrayLayers`/`feme::graphics::getAttachmentLayerByteOffset`
plumbing roadmap R34 had already built standalone (`LayeredRendering.h`)
but never wired to a real draw.

The executor side is a per-view loop for true multiview, and a
per-primitive one otherwise: `CommandBuffer.cpp`'s `runDraw` iterates one
draw per set bit of `RenderTargetBinding::ViewMask` when that mask is
nonzero, slicing every color/depth/stencil `AttachmentView` down to that
view's own array layer (`sliceAttachmentLayer`) before calling
`feme::graphics::executeDraws` and setting the new `PreparedDraw::
ViewIndex` field so the compiled stages can source `gl_ViewIndex` --
matching Vulkan's own multiview rule that a view with no explicit
`RenderTargetArrayIndex`/`gl_Layer` output writes into the array layer
numbered the same as its view index. For the non-multiview (`ViewMask ==
0`) common case, `runDraw` instead passes every attachment through with
its full, unsliced layer range: this is what lets the *general*
per-primitive case -- an explicit `gl_Layer`/`RenderTargetArrayIndex`
write from a vertex or geometry stage routing a primitive to an
arbitrary layer, independent of any view index -- reach
`Executor.cpp`'s own already-existing per-primitive routing
(`resolvePrimitiveState`/`resolveRenderTargetArrayLayer`), rather than
being collapsed to a single layer before that logic ever runs (roadmap
H5e-e; see `VulkanCTSReport.md`'s "Roadmap H5e-e: measured impact"
section for the full before/after). `applyLoadOps`'s `LOAD_OP_CLEAR`
path is symmetric: a non-multiview layered attachment's `ViewMask`
fallback is `fullLayerMask(Binding.Layers)`, clearing every one of the
attachment's layers up front (since any of them may end up as some
primitive's `gl_Layer` target), not just layer 0.

Two new stage system values complete the wiring: `SignatureSystemValue::
ViewIndex` (`Core/Signature.h`), mapped from SPIR-V `BuiltIn ViewIndex`
(code 4440, `CanonicalizeStage.cpp`) and sourced by `VertexWrapper.cpp`/
`FragmentWrapper.cpp` from a new `FemeVertexInvocation::ViewIndex`/
`FemeFragmentInvocation::ViewIndex` ABI field (the same value for every
invocation of one draw, unlike a real per-invocation system value); and
`RenderTargetArrayIndex`/`gl_Layer`, whose SPIR-V import mapping already
existed (`BuiltIn Layer`, code 9) and is now a working consumer for both
a vertex stage's and a geometry stage's own output (roadmap H5e-e), for
the non-multiview case described above.

`multiview` is now advertised `VK_TRUE` (both
`VkPhysicalDeviceMultiviewFeatures` and the aggregate
`VkPhysicalDeviceVulkan11Features`); `multiviewGeometryShader`/
`multiviewTessellationShader` stay `VK_FALSE` (H4/H5). `VK_KHR_multiview`
is added to `getSupportedDeviceExtensions` by name, since `dEQP-VK.
multiview`'s own cases enable it regardless of the advertised
`apiVersion`.

**Deviation from this milestone's own roadmap text**: "add ... then
advertise `multiview`" undersold how much of the real `dEQP-VK.multiview`
group a targeted run still leaves failing, and for reasons entirely
outside this row's own file scope. Of 838 cases, only 1 passes outright;
454 hit the pre-existing `feme-cpu-simdize` "divergent vector value ...
component decomposition is not yet supported" diagnostic (a *different*
shape than the four roadmap C3 already closed -- these multiview shaders'
own divergent per-invocation output apparently reaches SIMDize by some
path C3's fix does not cover; root-causing which shape is unstarted, see
roadmap H2a below), 42 hit `view_mask_iteration`'s `VK_FORMAT_R8G8B8A8_UINT`
color attachment (an integer format `isSupportedColorAttachmentFormat`
correctly, and pre-existingly, does not accept -- roadmap H8's own
mandatory-format-table gap, not a new one), 3 hit a zero-color-attachment
"depth without a fragment shader" pipeline shape this executor has never
supported (roadmap H2b below), and the small remainder are legitimately
`NotSupported` (`secondary_cmd_buffer_geometry` needing `geometryShader`,
`VK_EXT_depth_range_unrestricted`). A synthetic, self-contained regression
test (`DrawTest.MultiviewRendersDifferentColorPerViewIntoItsOwnLayer`)
confirms the object-model/executor wiring this row actually owns is
correct end to end (two views, two layers, two different `gl_ViewIndex`-
selected colors, each landing in its own layer) -- what remains is real,
but belongs to three separate, already-scoped gaps (H2a, H2b, H8), not to
this row. See "Roadmap H2: measured impact" in VulkanCTSReport.md for the
full breakdown.

**Status (roadmap H2f): occlusion query availability under multiview
fixed.** `dEQP-VK.multiview.non_precise_queries_with_availability`'s own
"occlusion availability bit N is 0" root cause: per the Vulkan spec, an
occlusion query recorded inside a multiview render pass instance
implicitly spans one query index per set bit of the active subpass's
view mask (ordered by ascending bit position), not the single index a
non-multiview query uses -- `QueryPool::begin`/`markAvailable` now take
a `ViewCount` (the popcount of `GraphicsState::Binding.ViewMask` at
`vkCmdBeginQuery` time, 1 outside multiview) and operate on
`[Query, Query+ViewCount)`, and `CommandBuffer.cpp` tracks each active
occlusion query as an explicit `ActiveOcclusionQuery{Pool, FirstQuery,
ViewCount}` rather than a plain `QueryPool *` set. `runDraw`'s own
per-view loop resets its passed-sample counter for each rendered view
and routes each view's own count to its own enumerated query index
(`accumulateOcclusionSamples`), rather than the prior behavior of
summing every view's samples into the query's single first index and
leaving every other implicit index permanently unavailable.
`DrawTest.MultiviewOcclusionQueryWritesOneQueryIndexPerView` (a two-view
`viewMask == 0b11` render pass, a single `vkCmdBeginQuery`/
`vkCmdEndQuery` pair at query index 0) confirms both query index 0 and 1
end up available with the fullscreen draw's own sample count.

**Status (roadmap E5): a dynamic-rendering color attachment's
`VkRenderingAttachmentInfo::imageView == VK_NULL_HANDLE` is a slot that is
present -- it still counts against the pipeline's `colorAttachmentCount`,
and toward `Gfx.Binding.Colors.size()`'s own match against it -- but
unused.** No image needs to be bound for it: `normalizeRenderingAttachment`
(CommandBuffer.cpp) already produces a `RenderTargetView` with a null
`View` for it exactly as before, and every place downstream that used to
unconditionally call `resolveAttachmentView` on it (the render-target
binding's own load-op clear, and each draw's per-attachment write and
optional multisample resolve) now skips it instead, in favor of the empty-
`AttachmentView` "not bound" convention `DepthStencilAttachment` already
established. A fragment shader may still declare (and even write) an
output at that location -- the spec says it must not, but nothing about
this software rasterizer's own correctness depends on enforcing that; the
write is simply discarded along with everything else about the slot.

**Status (roadmap F8/F8a/F8b): `vkCmdSetRenderingAttachmentLocations`/
`vkCmdSetRenderingInputAttachmentIndices` implemented; `dynamicRendering
LocalRead` now advertised for a color, depth, or stencil attachment.** Both
commands are restricted to a `vkCmdBeginRendering` instance (a classic
`VkRenderPass`'s attachment/location correspondence is fixed by its
`VkSubpassDescription`, which this extension does not touch) and reset to
their identity-mapping default on every `vkCmdBeginRendering`, per each
command's own man page. `vkCmdSetRenderingAttachmentLocations`' remap is
genuinely honored: the mapping flows from `GraphicsState` (CommandBuffer.h)
through `PreparedDraw::ColorAttachmentLocations` into the executor, whose
fragment-output-to-attachment linkage (Executor.cpp) now searches by each
attachment's own mapped location -- including `VK_ATTACHMENT_UNUSED`'s "this
location writes nowhere" case -- rather than assuming location `i` always
feeds attachment `i`. `vkCmdSetRenderingInputAttachmentIndices`' mapping is
now genuinely consulted too (roadmap F8a): a fragment shader's `subpassInput`
read (`OpTypeImage(Dim=SubpassData)`/`OpImageRead`'s subpass-local form)
converts directly into `feme.stage.subpass.load` calls
(`feme::spirv::SubpassLoadPattern`, SPIRVToLLVMPatterns.cpp) naming the
variable's own `InputAttachmentIndex` decoration, resolved by
`feme::vulkan::runDraw`'s `buildSubpassInputHeap` (CommandBuffer.cpp) into a
`FemeImageDescriptor` per logical index straight from the currently-bound
color/depth/stencil attachments -- not a descriptor-set image -- and read
back by FragmentWrapper.cpp's `lowerFragmentSubpassLoad` at the invocation's
own `FragCoord`, closing the pre-existing gap this document's own
"shader-side SPIR-V `subpassInput` read is still a separate lowering step"
note (above) had flagged for roadmap C5.
`dynamicRenderingLocalRead`/`VK_KHR_dynamic_rendering_local_read` are now
advertised, proven end to end by `DrawTest.
SubpassLoadReadsBackTheColorAttachmentItWrote`'s real read-after-write pixel
round-trip. Roadmap F8b closed the depth/stencil half of the remaining gap:
the CPU runtime's texel-unpack table (FeMeRuntimeCPU.c) now decodes
`D16_UNORM`/`D32_FLOAT`/`S8_UINT` -- the format-decode gap that had left
every such fetch reading zero, not anything in `buildSubpassInputHeap`
itself -- proven by `DrawTest.SubpassLoadReadsBackThe{Depth,Stencil}
AttachmentItWrote`, so `dynamicRenderingLocalReadDepthStencilAttachments`
now advertises `VK_TRUE`. F8b also gave `buildSubpassInputHeap` a correct
per-sample layout for a multisampled attachment's heap slot, but no caller
threads an explicit sample index through a subpass load yet (`feme::
StageOpKind::SubpassLoad` has no `Sample` operand, and `SubpassLoadPattern`
rejects any `spirv.ImageRead` that carries one), so
`dynamicRenderingLocalReadMultisampledAttachments` stays `VK_FALSE` --
tracked as roadmap F8c.

**Status (roadmap H2h): `buildSubpassInputHeap`'s "straight from the
currently-bound color/depth/stencil attachments" resolution above is now
only the `vkCmdBeginRendering` half of the story.** A classic
`VkRenderPass`'s current subpass has its own `SubpassDescription::
InputAttachments` list, which may name a render-pass attachment that is
not one of that subpass's own color/depth/stencil attachments at all
(e.g. a later subpass reading back an earlier subpass's own color
output) -- the identity-mapping resolution this section describes cannot
see such an attachment, since it only ever looks at the current
subpass's own bound attachments. `RenderTargetBinding` (RenderPass.h) now
grows an `Inputs` field, populated by `buildRenderTargetBinding`
(CommandBuffer.cpp) by resolving `SubpassDescription::InputAttachments`
against the whole framebuffer rather than the current subpass's own
attachments; `runDraw` resolves and per-view-slices `Inputs` into a
`SubpassInputs` list passed as a new `buildSubpassInputHeap` parameter,
which is authoritative -- mapping directly onto each `InputAttachmentIndex`
-- whenever it is non-empty. The identity-mapping resolution this section
already documents is unchanged and still applies whenever `SubpassInputs`
is empty, which is always true for `vkCmdBeginRendering` (no classic
input-attachment list of its own exists to populate it from). See
"Roadmap H2h: measured impact" in VulkanCTSReport.md for the
`dEQP-VK.multiview.input_attachments` regression this closes.

**Known gap (roadmap `ENV6(b)(1)`, found but not yet fixed): no fallback to
the descriptor-set's own bound image when `vkCmdSetRenderingInputAttachmentIndices`
maps an index to `VK_ATTACHMENT_UNUSED`.** Per `VkRenderingInputAttachmentIndexInfo`'s
own man page, `VK_ATTACHMENT_UNUSED` in `pColorAttachmentInputIndices`/
`pDepthInputAttachmentIndex`/`pStencilInputAttachmentIndex` means that
attachment does *not* back any `subpassInput`'s `InputAttachmentIndex` --
a `subpassInput` the shader still declares at that index must instead read
whatever image its own bound `VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT`
descriptor names, exactly like an ordinary image descriptor (the only
legal way to read an image that is not one of the current rendering's own
attachments through a `subpassInput`, e.g. `dEQP-VK.pipeline.*.multisample.
misc.dynamic_rendering.emulate_msrtss.*`'s "unresolve" draw, which
deliberately sets every index to `VK_ATTACHMENT_UNUSED` and reads its
resolve attachments through the descriptor set instead). `SubpassLoadPattern`
(SPIRVToLLVMPatterns.cpp) has no such fallback: it unconditionally discards
`Adaptor.getImage()` -- the resolved descriptor-set handle -- and always
serves the read from `buildSubpassInputHeap`'s index-addressed array, which
is empty for an unmapped index. Every `subpassInput` test in the corpus
before this one happened to bind its descriptor to the same view already
sitting at that attachment position, so the gap was invisible until this
case, which deliberately binds a *different* image. Fixing this needs the
descriptor-set handle threaded through as a second `feme.stage.subpass.load`
operand (alongside the existing index-addressed heap) and a runtime-level
fallback when the heap slot for a requested index is unmapped -- see
`VulkanCTSReport.md`'s `L501` and `Roadmap.md`'s `ENV6(b)(1)` for the full
scope.

**Status (roadmap H2b): zero color attachments now accepted, both at
pipeline creation and at draw time.** `GraphicsPipeline.cpp`'s own
`Targets->Colors.empty()` rejection and `feme::graphics::executeDraws`'s
own `Draw.Attachments.empty()` rejection both assumed a render target
always has at least one color attachment; a depth/stencil-only render
target (no color attachments at all) is legal Vulkan and is exactly the
shape `dEQP-VK.multiview.depth_without_fragment_shader` uses. Both checks
are now relaxed to allow zero, relying on the existing `Pipeline.
getColorBlends().size() == Draw.Attachments.size()` count match (already
enforced) for consistency in the zero-attachment case the same as any
other. This alone is not sufficient to make the named CTS case pass,
though: it turns out to omit the fragment shader stage from its
`VkGraphicsPipelineCreateInfo::pStages` entirely (also legal Vulkan
whenever the render target has no color attachments), which
`GraphicsPipeline.cpp`'s unconditional "needs both a vertex and a
fragment stage" check still rejects -- left to roadmap H2j. See
"Roadmap H2b: measured impact" in VulkanCTSReport.md for the full
reproduction.

**Status (roadmap H9a): a fragment-less pipeline may now also declare a
*nonempty* set of color attachments, not only an empty one.** H2j above
only relaxed the "needs both a vertex and a fragment stage" rejection
for the zero-color-attachment case; a fragment-less pipeline with one or
more color attachments (`dEQP-VK.query_pool.statistics_query`'s own
`VertexShaderTestInstance::createPipeline` shape) was still rejected
outright. The local Vulkan spec text ("Valid Combinations of Stages for
Graphics Pipelines": "If a fragment shader is omitted, fragment color
outputs have undefined values") confirms no VUID conditions a fragment
shader's optionality on the render target's color-attachment count, so
the rejection was simply removed, along with a stale
`validateStageInterfaces` assertion and an `Executor.cpp` bug that
assumed a fragment stage always exists whenever color attachments are
present. See "Roadmap H9a: measured impact" in VulkanCTSReport.md.

**Status (roadmap F13): `VK_ATTACHMENT_LOAD_OP_NONE`/`STORE_OP_NONE`
(`VK_KHR_load_store_op_none`) needed no new behavior at all.** Every
attachment's `LoadOp` already took the "do nothing" path for anything
other than `VK_ATTACHMENT_LOAD_OP_CLEAR` (`applyClear`, CommandBuffer.cpp),
so `NONE` -- like `LOAD`/`DONT_CARE` before it -- simply leaves whatever the
attachment's bound memory already held. `StoreOp` is carried on
`RenderTargetView` for API completeness but never read to act on: this
software renderer writes straight into an attachment's real memory with no
discard-on-store optimization to skip, so `STORE`/`DONT_CARE`/`NONE` are
indistinguishable outcomes. The extension is now simply advertised
(`PhysicalDeviceInfo.cpp`).

**Status (roadmap H5e-c): `resolveAttachmentView` accepts a 1D/1D-array/
cube/cube-array render-target view, not only 2D/2D-array.** Vulkan
permits `VK_IMAGE_VIEW_TYPE_1D`, `_1D_ARRAY`, `_CUBE`, and `_CUBE_ARRAY`
as a color (or depth/stencil) attachment's own view type, alongside the
already-accepted `_2D`/`_2D_ARRAY`; `resolveAttachmentView` rejected
every other dimension outright, which silently failed every draw into
such an attachment at `vkQueueSubmit` time (`VK_ERROR_INITIALIZATION_
FAILED`, previously with no attributable diagnostic even with
`FEME_VULKAN_LOG_CREATION_ERRORS` set -- `vkQueueSubmit`'s own error path,
`Sync.cpp`, discarded the failure with a bare `consumeError` instead of
routing it through `logCreationFailure` the way `vkCreateGraphicsPipelines`
already does; both are now fixed together). All four newly-accepted
dimensions are addressed exactly like the existing 2D/2D-array case:
`Image` itself never has a "1D" or "cube" dimension of its own
(`mapImageDimension` only ever derives `Texture1D(Array)`/`Texture2D
(Array)`/`Texture3D` from a `VkImageType` plus array-layer count) -- a 1D
image's `extent.height` is always 1, and a cube(-array)'s six faces per
cube are simply consecutive array layers of a `VK_IMAGE_CREATE_CUBE_
COMPATIBLE_BIT` 2D image; only the *view's* own `ImageDimension`
(`TextureCube`/`TextureCubeArray`) records the addressing convention,
and `resolveAttachmentView`'s existing layer-major addressing needs no
change to honor it. Found via `dEQP-VK.geometry.layered.{1d_array,
2d_array,cube,cube_array}.*`'s own `multiple_layers_per_invocation`/
`render_to_one`/`render_to_default_layer` cases (a geometry stage's own
`gl_Layer` output into such a render target), though the gap itself has
nothing to do with the geometry stage -- any stage's draw into a 1D/cube
render target hit it. See "Roadmap H5e-c: measured impact" in
VulkanCTSReport.md for the full breakdown.

**Status (roadmap L239): a `VK_IMAGE_TYPE_3D` image may be created with
`VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT` and rendered to one depth slice
at a time through a `VK_IMAGE_VIEW_TYPE_2D`/`_2D_ARRAY` view.** Per spec,
this flag only applies to a 3D image, and repurposes such a view's
`baseArrayLayer`/`layerCount` subresource-range fields to address depth
slices instead of real array layers (a 3D image always has exactly one
real array layer, `VUID-VkImageCreateInfo-imageType-00961`). A new
`effectiveViewLayerCount(const Image &, VkImageViewType)` free function
(`Image.h`/`Image.cpp`) returns `Img.depth()` instead of
`Img.arrayLayers()` for exactly this case (a non-`_3D`-typed view of a
`VK_IMAGE_TYPE_3D` image); `vkCreateImageView`'s own `baseArrayLayer`/
`layerCount` resolution and bounds check, and `resolveAttachmentView`/
`isCompatibleAttachmentView` (via the new `ImageView::
resolvedLayerCount()` method built on it), both now resolve/bound against
this count instead of the image's real (always-1) array-layer count.
`Image`'s own texel addressing already treats depth slices and array
layers identically via a shared `SlicePitch`-multiplied stride
(`Image::texelPointer`'s own comment), so no addressing math changed --
only which count a view's subresource range resolves against. Found via
`dEQP-VK.pipeline.monolithic.render_to_image.core.3d.*`, which renders
into every depth slice of such an image in turn. See "Roadmap L239" in
VulkanCTSReport.md for the full breakdown.

### Graphics pipeline state

`vkCreateGraphicsPipelines` compiles each stage through the same flow the
compute path uses, with `StageCompileOptions` naming the stage, and then
translates the fixed-function state into `FeMeGraphics`' normalized pipeline
description. Every state block has an explicit owner:

| `VkGraphicsPipelineCreateInfo` state | Translation |
|---|---|
| Stages | One `CompiledStage` each, linked through `StageInterfaceMap` |
| Vertex input bindings/attributes | Normalized vertex fetch description; formats resolved through the central format table |
| Input assembly | Primitive topology and restart, validated against the advertised topologies |
| Tessellation | Patch control points, hull/patch-constant/domain `CompiledStage`s; implemented (roadmap H4a/H4b) |
| Viewport/scissor | Normalized viewport transform and scissor rects |
| Rasterization | Cull mode, front face, fill mode, depth bias, depth clamp/clip |
| Multisample | Sample count, sample mask, alpha-to-coverage, sample shading |
| Depth/stencil | Compare ops, write masks, stencil state, bounds test |
| Color blend | Per-attachment blend equations, write masks, logic op |
| Dynamic state | The subset that may vary per draw, snapshotted into the prepared draw |

Cross-stage interface matching is validated at pipeline creation against the
core reflection G0 produces, and a mismatch is a pipeline-creation failure with
a diagnostic, never a silently mislinked varying. A pipeline whose state
combination has no implemented path must also fail at creation; a draw is not
permitted to be the place a state combination is discovered to be unsupported.

Dynamic state is what makes the prepared draw a snapshot rather than a
pipeline pointer: the ICD resolves pipeline state and dynamic state together at
each draw, exactly as it snapshots descriptors and push constants at each
dispatch today.

The pipeline cache key from "Pipeline Cache" gains the normalized pipeline
description, the render-target binding, and every stage's SPIR-V and
specialization data. Two pipelines differing only in dynamic state that is
genuinely dynamic must produce the same key; anything folded into generated
code must not.

**Status (roadmap H3): multiple viewports and scissors implemented.**
`maxViewports` is now 16 (`PhysicalDeviceInfo.h`'s `MaxViewportCount`,
Vulkan's mandatory multi-viewport floor) instead of a hard-coded 1;
`translateViewportState` (GraphicsPipeline.cpp) accepts any static
`viewportCount`/`scissorCount` up to that limit (rejecting 0 or anything
larger), and `GraphicsPipelineState`/`DynamicGraphicsState` both carry a
`Viewports`/`Scissors` array rather than a single element.
`vkCmdSetViewport`/`vkCmdSetScissor` write a `first*`-relative sub-range of
the currently-bound dynamic array; the new `vkCmdSetViewportWithCount`/
`vkCmdSetScissorWithCount` (and their already-implemented `*EXT` aliases)
replace the whole array starting at element 0, truncating it down as well
as growing it (`RecordedCommand::ResetViewportOrScissorCount`). Per-
primitive routing is new in the executor: a vertex stage's `ViewportArrayIndex`
output (`gl_ViewportIndex`, SPIR-V `BuiltIn` 10) selects which array element
(and its paired scissor) a triangle/line/point projects and clips through
(`Executor.cpp`'s `resolvePrimitiveState`), with `resolveViewportArrayIndex`
(LayeredRendering.h, alongside roadmap R34's own `resolveRenderTargetArrayLayer`)
discarding a primitive whose index is negative or out of range rather than
clamping or wrapping it into a valid slot -- the same rule
`resolveRenderTargetArrayLayer` already applied to `RenderTargetArrayIndex`/
`gl_Layer`. A vertex stage that writes no `ViewportArrayIndex` still resolves
to array element 0, the long-standing single-viewport behavior. Both halves
of `VK_EXT_shader_viewport_index_layer`'s promoted-to-1.2 feature pair,
`shaderOutputViewportIndex` and `shaderOutputLayer`, are now advertised
`VK_TRUE`: both `gl_ViewportIndex` and `gl_Layer` are real vertex-stage
outputs, and this ICD has no geometry stage for either bit's "no geometry
shader required" promise to be moot against. See
`unittests/Vulkan/{GraphicsPipelineTest,DrawTest,PhysicalDeviceInfoTest}.cpp`'s
new cases and "Roadmap H3: measured impact" in VulkanCTSReport.md.

**Status (roadmap H4a/H4b): tessellation control/evaluation stages
implemented.** `vkCreateGraphicsPipelines`'s `mapStage`/stage-mask loop
accepts `VK_SHADER_STAGE_TESSELLATION_{CONTROL,EVALUATION}_BIT`, requiring
exactly one of each when either is present and rejecting any topology
other than `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST` for such a pipeline (and
rejecting patch-list topology without them). `translateFixedFunctionState`
validates `VkPipelineTessellationStateCreateInfo::patchControlPoints`
against `maxTessellationPatchSize` and stores it into
`graphics::TessellationState::InputControlPointCount`.
`compileAndValidateStages` compiles the tessellation-control module twice
-- once for its own control-point entry point, once for the
`<entry>.patchconstant` phase `feme::graphics::CanonicalizeStagePass`'s
`splitTessellationControlEntry` (roadmap H4a) produces by splitting the
SPIR-V module's single entry point at its one required
`OpControlBarrier` -- and the tessellation-evaluation module once, merging
their independently-optional reflected `TessellationState` halves (no one
SPIR-V entry point declares both control- and evaluation-side state) and
validating the merged result via `feme::graphics::validatePatchControlPointCounts`.
The resulting hull control-point, patch-constant and domain `CompiledStage`s
are handed to `graphics::GraphicsPipeline::setTessellationStages`, which
`Executor::executeDraws` has consumed since roadmap H4/R34's own
graphics-executor half of this milestone. `PhysicalDeviceInfo.cpp`
advertises `tessellationShader = VK_TRUE`, with `maxTessellationPatchSize`/
`maxTessellationGenerationLevel` reporting this implementation's own honest
ceilings, `feme::graphics::MaxPatchControlPoints` (32) and
`DefaultMaxTessFactor` (64) respectively -- neither may be advertised
higher without raising those first. See
`unittests/Vulkan/{GraphicsPipelineTest,PhysicalDeviceInfoTest}.cpp`'s new
cases and "Roadmap H4b: measured impact" in VulkanCTSReport.md for the
real `dEQP-VK.tessellation.*` numbers this unlocked, and roadmap H4c/H4d
for the two gaps that CTS run found still open in
`splitTessellationControlEntry`'s own splitting logic (a patch-constant
phase cannot yet capture an SSA value defined before the barrier, and a
distinct JIT symbol-resolution failure on a separate set of
tessellation-control shapes).

**Status (roadmap H4i): `VkTessellationDomainOrigin` honored.**
`VkPipelineTessellationStateCreateInfo::pNext` is now walked for a
chained `VkPipelineTessellationDomainOriginStateCreateInfo`
(`hasLowerLeftTessellationDomainOrigin`, `GraphicsPipeline.cpp`); when its
`domainOrigin` is `VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT` (the spec
default, and the merged `TessellationState`'s own API-neutral
representation, is upper-left), `flipTessellationWindingForDomainOrigin`
swaps the merged `TessellationState::OutputPrimitive`'s `TriangleCw`/
`TriangleCcw` before `compileGraphicsPipeline` returns -- the lower-left
domain origin mirrors the tessellator's `(u,v)` parameter frame relative
to upper-left, which reverses every generated triangle's winding as a
side effect, independent of `Tessellator.cpp`'s own (fixed, upper-left
relative) Cw/Ccw convention. See "Roadmap H4i: measured impact" in
VulkanCTSReport.md for the real `dEQP-VK.tessellation.winding.*` numbers,
and roadmap H4j for a distinct, smaller rasterizer-precision defect that
run surfaced next.

**Status (roadmap H29a-H29d): `VK_EXT_graphics_pipeline_library`
implemented and advertised.** A `VkGraphicsPipelineCreateInfo` with
`VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` set, plus a chained
`VkGraphicsPipelineLibraryCreateInfoEXT`, no longer runs the monolithic
path above at all: `vkCreateGraphicsPipelines` instead produces a
`GraphicsPipelineLibrary` (`GraphicsPipeline.h`/`.cpp`, a new
`Pipeline::Kind::GraphicsLibrary` distinct from the table's own
`VkPipeline` row), which deep-copies each requested
`VkGraphicsPipelineLibraryFlagBitsEXT` part's own sub-state verbatim.
H29c closed the remaining gap: a non-library `vkCreateGraphicsPipelines`
call whose `pNext` chain includes a `VkPipelineLibraryCreateInfoKHR`
naming one or more of these library objects has
`synthesizeLinkedGraphicsPipelineCreateInfo` (`GraphicsPipeline.cpp`)
merge each of the four parts from whichever linked library captured it
(falling back to the call's own directly-supplied state for a
partially-monolithic/partially-library mix, which the spec permits),
then reuses the existing, unmodified `compileGraphicsPipeline` above to
produce a real executable pipeline --
`PIPELINE_CONSTRUCTION_TYPE_LINK_TIME_OPTIMIZED_LIBRARY` and
`FAST_LINKED_LIBRARY` are treated identically internally, since a
CPU-emulated ICD has no genuine fast-vs-optimized-link tradeoff to
honor. `graphicsPipelineLibrary` is now `VK_TRUE`;
`graphicsPipelineLibraryFastLinking`/
`graphicsPipelineLibraryIndependentInterpolationDecoration` remain
`VK_FALSE` (honestly: no genuinely cheaper link path exists, and no
interpolation-decoration-independence work has landed). Both
`VK_KHR_pipeline_library` (a hard dependency) and
`VK_EXT_graphics_pipeline_library` itself are now advertised. Advertising
this row's own extension newly exposed a real, unrelated crash: this
extension's spec text also legalizes a null `VkPipelineShaderStageCreateInfo::module`
with a chained `VkShaderModuleCreateInfo` in `pNext` for *any* pipeline
stage (not just a library one), which `compileComputePipeline`
(`Pipeline.cpp`) dereferenced unconditionally; fixed with the same guard
`compileGraphicsStage` already had, deferring full inline-shader-module
support to roadmap H29d, which now implements it: a shared
`resolveShaderStageModule` (`Pipeline.h`/`.cpp`) resolves either a real
`VkShaderModule` handle or, when `module` is null, compiles a chained
`VkShaderModuleCreateInfo` directly into an owned, caller-held
`ShaderModule` -- used by both `compileComputePipeline` and
`compileGraphicsStage`/`validateMeshOrTaskGroupSize`, so a stage compiled
this way needs no separate `vkCreateShaderModule` call at all. See
"Roadmap H29c: measured impact" and "Roadmap H29d: measured impact" in
`VulkanCTSReport.md` for the real before/after `dEQP-VK.pipeline.
pipeline_library.*` figures and the remaining named gaps (H29e, H29f).

**(Roadmap L137 correction)** A prior session speculated that the 108-case
`fast_linked_library`/`pipeline_library`
`multisample_interpolation.centroid_interpolation_consistency.pushc_component_*`
`VK_ERROR_INITIALIZATION_FAILED` failures were caused by this row's own
honestly-`VK_FALSE`
`graphicsPipelineLibraryIndependentInterpolationDecoration` gap, since
they occurred exclusively under the pipeline-library construction types.
This was **wrong**: `FEME_VULKAN_LOG_CREATION_ERRORS=1` tracing revealed
the real error is an unrelated, purely compiler-side
`feme-graphics-validate-stage` "unresolved stage-IO global-variable
access" diagnostic (see `L137`'s own roadmap entry) -- nothing to do with
pipeline-library linking at all; the construction-type restriction was
coincidental (only those construction types happened to compile this
particular shader shape down this particular path in practice). Recorded
here as a caution against trusting a failure bucket's own construction-
type/extension correlation as proof of causation without first checking
the real underlying error via `FEME_VULKAN_LOG_CREATION_ERRORS=1`.


### Draw commands and vertex data

`fullDrawIndexUint32` is supported, with `maxDrawIndexedIndexValue` set to
`UINT32_MAX`. The shared direct/indexed-indirect executor retains all index
bits, adds the signed base-vertex offset, and allocates vertex-stage storage
by invocation count rather than the largest index. `UINT32_MAX` is ordinary
index data when primitive restart is disabled. Native rendering and guarded
storage-buffer readback cover the upper 24-bit boundary, the signed 32-bit
boundary, the maximum index, and positive/negative base-vertex offsets
without requiring a giant vertex buffer.

The command set from "Command Buffers" grows by:

- Bind graphics pipeline, vertex buffers, and index buffer.
- Begin/end render pass, next subpass; begin/end rendering.
- Set the supported dynamic state.
- Draw, indexed draw, indirect and indexed-indirect draw, and their count
  variants once they are advertised.
- Clear attachments, blit, and resolve image.
- Image copies and image/buffer copies (V5 supplies the layouts these move).

Indirect draw arguments are attacker-controlled and validated exactly like
indirect dispatch: read once, bounds-checked against the bound buffers and the
advertised limits, and rejected rather than clamped when they cannot be
honored. `firstInstance`/`vertexOffset` participate in the fetch bounds check,
not only in the index arithmetic.

Secondary command buffers recorded inside a render pass inherit the render-pass
state through `VkCommandBufferInheritanceInfo` and are interpreted into the
primary's execution state, with the same immutability rule the compute path
already requires for simultaneous use.

**Status (roadmap E5): `vkCmdBindIndexBuffer2` (`VK_KHR_maintenance5`)
adds a `size` bound to the classic `vkCmdBindIndexBuffer`'s always-"through
the end of the buffer" bind.** Both share the same `GraphicsState`/
`CommandBuffer::bindIndexBuffer` recording and the same draw-time bounds
check (`validateDrawFetchBounds`/`runDraw`, CommandBuffer.cpp); `size ==
VK_WHOLE_SIZE` (what a plain `vkCmdBindIndexBuffer` bind always records)
keeps the pre-E5 "whole buffer" behavior exactly, while any other `size`
narrows the readable range to `[offset, offset + size)`, rejecting a draw
whose index range reaches past it the same way one reaching past the whole
buffer already was.

### Window-system integration

WSI is a decision, not a feature list, because a software ICD can be useful
with no presentation path at all. The decision recorded here:

1. **Headless first.** `VK_EXT_headless_surface` plus the swapchain machinery
   is the first target. It exercises every swapchain state transition —
   creation, acquire, present, out-of-date, retirement — with no display
   dependency, no platform-specific build configuration, and no CI display
   server. It is also what the CTS's WSI tests can run against.
2. **One platform next, chosen by CI, not by preference.** After headless,
   exactly one real platform surface is implemented, and it is whichever one
   this tree's CI can actually exercise. On Linux that is expected to be
   `VK_KHR_xcb_surface` or `VK_KHR_wayland_surface`; presenting a
   host-memory image to either is a blit, and the copy path is the same one
   `vkCmdCopyImage` already needs.
3. **No `VK_KHR_display`, no direct mode, no cross-driver image sharing.**
   Those require external memory and modifier negotiation, which "Initial
   Non-Goals" already excludes.
4. **Presentation is not a graphics prerequisite.** A swapchain can be
   presented from a compute or transfer queue writing an image. WSI is
   therefore scheduled in V8 rather than V6, and V6's completion is defined by
   off-screen rendering, matching how FeMeGraphicsDesign.md's G3 completion
   test compares off-screen images against lavapipe and WARP.

Surfaces and swapchains are ordinary objects under "Object Model" rules: an
unadvertised surface extension's `vkCreate*SurfaceKHR` is simply not exposed,
and `vkCreateSwapchainKHR` fails cleanly until implemented rather than
returning a half-initialized object.

**Status (roadmap H10):** step 1 above is implemented. `Surface.{h,cpp}`
implements `VK_KHR_surface` + `VK_EXT_headless_surface` (`Surface` is an
empty marker object for now -- headless has no platform state to hold), and
`Swapchain.{h,cpp}` implements the full `VK_KHR_swapchain` state machine.
This required actually building out the "instance-level extension list
distinct from the device-level one" this section's decision already implies
but the ICD did not yet honor: `vkEnumerateInstanceExtensionProperties`/
`vkCreateInstance` now validate against a new `getSupportedInstanceExtensions()`
(`Surface.cpp`) rather than reusing or unconditionally rejecting against
`PhysicalDeviceInfo.cpp`'s device-extension list. Advertised headless
capabilities were chosen to reflect only what this ICD's synchronous
execution model genuinely, distinctly implements, not the widest legal
range: `minImageCount=1`/`maxImageCount=0` (unlimited), a sentinel
`currentExtent` of `{UINT32_MAX, UINT32_MAX}` (spec's own "no fixed size"
value), `maxImageArrayLayers=1`, FIFO-only present modes, OPAQUE-only
composite alpha, and IDENTITY-only transform -- there is no compositor or
real display latency in this model to distinguish any richer set of values
by. Acquire/present reuse `vkQueueSubmit`'s existing synchronous-execution
precedent (Sync.h): every command buffer already runs to completion
in-line, so `vkAcquireNextImageKHR` signals its semaphore/fence immediately
(returning `VK_TIMEOUT` only when every swapchain image is genuinely still
acquired) and `vkQueuePresentKHR` consumes its wait semaphores the same way
`vkQueueSubmit` already does, using the same `VK_ERROR_INITIALIZATION_FAILED`
code for a detected application ordering error (e.g. presenting an image
never acquired) as `vkQueueSubmit` already uses for an unresolved wait.
Step 2 (one real CI-exercisable platform surface) and confirming the whole
`dEQP-VK.wsi` CTS group against it are still open, tracked as roadmap H10a.

**Status (roadmap H10a):** step 2 above is implemented, resolving this
section's own decision point 2 above: `VK_KHR_xcb_surface`, backed by
`libxcb` against a real `Xvfb`-hosted X window. `Xvfb` is this
environment's own answer -- the only display server genuinely
CI-exercisable here, with no real GPU/display hardware or Wayland
compositor present, so the choice between the two named candidates was
made by feasibility rather than preference, exactly as this section's
decision anticipates. `Surface` gained a `SurfaceKind` discriminator
(`Headless`/`Xcb`) plus opaque xcb connection/window state rather than a
new sibling class, since every `VkSurfaceKHR` still shares the same
`vkDestroySurfaceKHR`/`vkGetPhysicalDeviceSurface*KHR` query entry
points regardless of backing kind; `XcbSurface.cpp` implements
`vkCreateXcbSurfaceKHR`/`vkGetPhysicalDeviceXcbPresentationSupportKHR`,
and this section's own "presenting a host-memory image is a blit"
decision is realized as a scanline-at-a-time `xcb_put_image` sequence
(one scanline per request to stay under the X protocol's own
`max-request-size` cap for large swapchain images), reusing
`Swapchain.h`'s existing `vkQueuePresentKHR` machinery unchanged apart
from a new post-present `presentToSurface` call that reports
`VK_ERROR_SURFACE_LOST_KHR` on failure (a lost X connection). A real
window's live size is now reported as `currentExtent` (via a real
`xcb_get_geometry` query) instead of headless's `{UINT32_MAX,
UINT32_MAX}` sentinel. `VK_KHR_xcb_surface` is only advertised when
`libxcb` was actually found at configure time (`FEME_HAVE_XCB`, see
`feme/CMakeLists.txt`), so a build without it is unaffected. Confirming
the whole `dEQP-VK.wsi` CTS group against this new backend needs a real
`deqp-vk` build, which does not exist in this environment -- tracked as
roadmap H10b.

**Status (roadmap H10g):** the `currentExtent` query above had a gap this
section did not originally anticipate -- a failed live `xcb_get_geometry`
query (the same "lost X connection" case `presentToSurface` above already
reports as `VK_ERROR_SURFACE_LOST_KHR`) was, at capabilities-query time,
instead silently conflated with a *headless* surface's own unrelated
"no fixed size" `{UINT32_MAX, UINT32_MAX}` sentinel, reporting `VK_SUCCESS`
either way. `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` now reports
`VK_ERROR_SURFACE_LOST_KHR` for this case too, matching
`presentToSurface`'s own precedent: any real Xcb-surface query that
depends on a live connection now consistently reports a lost connection
the same, spec-correct way, rather than only the present-time path doing
so.


### Mesh shading and ray tracing exposure

Mesh shading (`VK_EXT_mesh_shader`) and ray tracing (`VK_KHR_ray_query`,
`VK_KHR_ray_tracing_pipeline`, `VK_KHR_acceleration_structure`) are exposed
through the same rule as everything else: not until the corresponding graphics
milestone's completion test passes, and never partially.

Mesh shading's own milestone (roadmap H6f) is complete: `vkCreateGraphics
Pipelines` accepts a mesh pipeline (task stage optional, mesh stage required,
no vertex-input/input-assembly state, `GraphicsPipeline.cpp`),
`vkCmdDrawMeshTasksEXT`/`vkCmdDrawMeshTasksIndirectEXT`/
`vkCmdDrawMeshTasksIndirectCountEXT` route through the same prepared-draw
code `vkCmdDraw*` already uses (`CommandBuffer.cpp`'s `runPreparedDraw`),
and `PhysicalDeviceInfo.cpp`/`EntryPoints.cpp` advertise
`VK_EXT_mesh_shader`, `taskShader`/`meshShader`, and every
`VkPhysicalDeviceMeshShaderPropertiesEXT` limit at this implementation's own
honest, bounded ceilings, mirroring H4b/H5e's own "advertise only what the
implementation actually enforces" discipline. What remains out of scope for
H6f, tracked separately (roadmap H6c-a-a/H6c-a-b, now that H6h's payload
address-space/import work and H6i's `CanonicalizeStagePass` mesh-stage
filter/task-payload-store canonicalization have both landed), is a mesh/task
shader's *own compiled content* actually reaching the compute-reused ABI:
`MeshOutputBuilder`/`TaskPayloadBuilder` wired into a real dispatched
meshlet/payload, and `EmitMeshTasksEXT`/`SetMeshOutputsEXT` themselves. A
pipeline with only empty mesh/task stage bodies dispatches and draws
correctly today (the mesh/task dispatch machinery, attachment
resolution, and multiview handling are all real), but produces no mesh
output content of its own yet -- the same "advertise the wiring, not
unimplemented content" precedent `tessellationShader`/`geometryShader`
already established for their own still-partial stages.

Roadmap H6p (closed): `gl_DrawID` (SPIR-V's `DrawIndex` builtin) does
**not** get a row in the "Builtin and execution-shape mapping" table
above, deliberately -- unlike that table's entries, a draw's own index
within a multi-draw indirect batch is genuine host-supplied, per-draw
state, not a value any real GPU driver would expose as a free-standing
intrinsic (the same treatment `VertexID`/`InstanceID`/`BaseVertex`/
`BaseInstance` already receive on the vertex-stage side). It flows
through the ordinary stage-IO-global canonicalization path instead, and
a mesh entry's own per-draw value is sourced from a new
`MeshDrawCommand::DrawID` field (`PreparedDraw.h`, set from an indirect
multi-draw's own loop index by `CommandBuffer.cpp`'s
`readIndirectMeshDraws`), threaded to the compiled entry through a
repurposed `FemeMeshArgs::Reserved32` field -- same size and struct
position, zero ABI impact.

Ray tracing (`VK_KHR_ray_query`, `VK_KHR_ray_tracing_pipeline`,
`VK_KHR_acceleration_structure`) is inside this document's declared
conformance scope (see "Conformance Target"). It is not one extension but a
dependency set, and advertising any member of it without the rest is
exactly the partial exposure the rule above forbids, so all six are
advertised together:
`VK_KHR_acceleration_structure` requires `VK_KHR_deferred_host_operations`
and buffer device address (core since 1.2, verified for ordinary bound buffers);
`VK_KHR_ray_tracing_pipeline` additionally requires `VK_KHR_pipeline_library`
for library-linked pipelines. `VK_KHR_ray_tracing_maintenance1` and
`VK_KHR_ray_tracing_position_fetch` are separable follow-ons, not
prerequisites.

Two Vulkan-specific obligations do not come from the graphics core and are
owned here:

- Acceleration-structure build inputs, `VkAccelerationStructureBuildRangeInfo`
  counts and strides, and device-address-based instance data are
  attacker-controlled and must be validated before any traversal structure is
  built. `VK_KHR_buffer_device_address` becomes reachable at this point, which
  the compute milestones deliberately avoided.
- Shader binding tables are application-authored memory with API-defined
  strides and alignments. Translating one into the graphics core's shader
  records requires the same checked arithmetic the pipeline-cache blob parser
  uses, and a malformed table must fail the trace, not index out of the buffer.

**Status (roadmap J1(b)/J3-J8):** `VK_KHR_deferred_host_operations`,
`VK_KHR_acceleration_structure`, `VK_KHR_ray_query`,
`VK_KHR_ray_tracing_position_fetch`, `VK_KHR_ray_tracing_pipeline` and
`VK_KHR_ray_tracing_maintenance1` are implemented and advertised by
default, with their features, entry points, the acceleration-structure
descriptor and query types, the ray tracing bind point and
`VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR`. The
`FEME_VULKAN_EXPERIMENTAL_RAY_TRACING` gate they were developed behind
(roadmap RT-D3) has been removed, following the D3D12 side's removal of its
own experimental ray tracing gate. `dEQP-VK.ray_query.*` and
`dEQP-VK.ray_tracing_pipeline.*` run with no `Fail`, crash or timeout
(VulkanCTSReport.md, "Ray tracing").

Features deliberately left false, each of which accounts for some of the
remaining `NotSupported` cases: `accelerationStructureCaptureReplay` and
both `rayTracingPipelineShaderGroupHandleCaptureReplay*` bits (handles and
structure addresses are per-device ids and host pointers, not replayable
values); `sparseBinding` (no sparse resources); the opacity-micromap,
linear-swept-sphere, invocation-reorder, pipeline-library-group-handles and
device-address-commands extensions (not implemented); optional
acceleration-structure vertex formats beyond the mandatory set;
`shaderInt64`/`shaderFloat64`/robustness2/long vectors, which are absent
device-wide; and a few device-wide limits (`maxImageDimension3D`,
`maxStorageBufferRange`, `maxComputeWorkGroupCount`) that some large cases
exceed.

#### Ray queries and ray tracing stages

SPIR-V ray instructions are raised by `SPIRVRayRaising` onto the canonical
`feme.ray.*` operations (FeMeCPUDesign.md, "Ray tracing"), so ray queries
run in compute, every graphics stage and the ray stages through the shared
`FeMeRayTracing` traversal engine. A query object is a handle allocated in
the entry block; its committed hit starts at `TMax`, as both APIs specify.
Ray-stage `Private` storage is localized to allocas aligned for the
strictest access the import emits. Incoming payload, callable data, hit
attributes and the shader record bind to `feme.ray.incoming`, whose
accesses are relaxed to byte alignment because the caller (or the
application's SBT) owns that memory. Position fetch reads the triangle
vertices the builder keeps for structures built with
`ALLOW_DATA_ACCESS`.

Every compute dispatch and draw passes a `RayContext` (`CommandBuffer.cpp`'s
`RayQueryBinding`), since nothing records whether a stage uses ray queries
and a query may name a structure by a raw 64-bit address rather than a
descriptor. The binding holds the address registry's shared lock for the
whole dispatch or draw, so buffer binding, destruction and memory frees on
other threads wait for the in-flight dispatch or draw to finish.

#### Ray tracing pipelines

`RayTracingPipeline` (`RayTracingPipeline.{h,cpp}`) compiles every stage
on its own as a cached artifact and flattens linked libraries' stages and
groups into the pipeline, so a linked pipeline never refers back to a
library object. Creation accepts every group type, libraries via
`VK_KHR_pipeline_library`, deferred creation on a
`VkDeferredOperationKHR`, `maxPipelineRayRecursionDepth` up to 31 and the
dynamic stack-size state (accepted and ignored: stages run on the native
stack, and `vkGetRayTracingShaderGroupStackSizeKHR` reports a fixed
conservative estimate).

Shader group handles are 32 bytes: a process-unique group id, the id mixed
with a constant, and zeros. A group keeps its id when its library is
linked, so library handles stay valid in every linking pipeline; an
all-zero handle is the null shader; anything else the pipeline does not
recognize resolves to an out-of-range group that the executor rejects.
Handles and records are read with unaligned loads, so
`shaderGroupHandleAlignment` is 1.

`vkCmdTraceRaysKHR`, `vkCmdTraceRaysIndirectKHR` and
`vkCmdTraceRaysIndirect2KHR` resolve the shader binding table regions and
indirect arguments through the device-address registry while holding its
shared lock for the whole trace. The pipeline's
`SKIP_TRIANGLES`/`SKIP_AABBS` flags join every trace's traversal flags but,
unlike D3D12's `RayFlags()`, are not reported by `IncomingRayFlagsKHR`,
which holds only the flags passed to the trace
(`RayPipeline::IncomingRayFlagsIncludePipelineFlags` is false). Each stage
gets its own bindings from the ray tracing bind point's descriptor sets and
push constants. A malformed
table, an unresolvable address, an over-limit launch or too-deep recursion
is undefined behavior in Vulkan; the trace is skipped or cut short (logged
under `FEME_VULKAN_DEBUG_RAY_TRACING`), never read out of bounds or
reported as device loss. `feme-vulkan-sbt-fuzzer` exercises this path with
forged handles and addresses.

### Device addresses

A buffer device address is the host pointer of the buffer's bound data, so
an application-supplied address could be dereferenced directly. API-side
consumers never do: acceleration-structure build inputs, instance BLAS
references, indirect build ranges and serialized data (and later the shader
binding table) resolve every address through the per-device
`DeviceAddressRegistry` (`DeviceAddress.h`). It records the bound range of
every buffer created with `SHADER_DEVICE_ADDRESS` or
`ACCELERATION_STRUCTURE_STORAGE` usage when it is bound, and drops it when
the buffer is destroyed or its memory freed. A lookup succeeds only if one
registered range covers the whole request (checked arithmetic, no wrap), so
stale, forged and out-of-bounds addresses resolve to nothing. Aliased
buffers are all registered; any one covering the range suffices. Lookups
hold the registry's shared lock for as long as the caller uses the bytes,
and bind/destroy/free take it exclusively, so memory cannot be released
under a running build. `RegistryAddressResolver` is the shared engine's
`AddressResolver` over it: an instance reference resolves only to the start
of a live acceleration structure whose blob header validates.

Every allocation is aligned to 256 bytes, so offset 0 of any allocation
satisfies the largest alignment a resource reports (storage buffers,
acceleration structures, serialization destinations).

### Deferred host operations

`VkDeferredOperationKHR` (`DeferredOperation.h`) holds at most one deferred
host command. A host acceleration-structure command given an operation
returns `VK_OPERATION_DEFERRED_KHR` and stores its work; the first
`vkDeferredOperationJoinKHR` runs it to completion on the joining thread and
returns `VK_SUCCESS`, and a concurrent joiner gets `VK_THREAD_DONE_KHR`
(the work is not divisible, so `vkGetDeferredOperationMaxConcurrencyKHR` is
1 while pending and 0 otherwise). `vkGetDeferredOperationResultKHR` reports
`VK_NOT_READY` until the work finishes, then its result; destroying an
operation waits for a running join. Ray pipeline creation will reuse it.

### Acceleration structures

A `VkAccelerationStructureKHR` (`AccelerationStructure.h`) is a window onto
a 256-byte-aligned buffer range holding a canonical `FeMeRayTracing` blob;
its device address is the address of that range. Builds (device, indirect
and host; build and update modes; triangles in every vertex format the
shared builder decodes, `NONE`/`UINT8`/`UINT16`/`UINT32` indices,
transforms, AABBs, instances including `arrayOfPointers`), copies (clone,
compact, serialize, deserialize) and property queries (compacted size,
serialization size and ray_tracing_maintenance1's size and bottom-level
pointer count) translate the Vulkan inputs with checked arithmetic and call
the shared engine. Device commands are recorded as one snapshot each and
run on the queue thread; host commands run the same code on the calling
thread or a joining thread. An input a device command cannot reject (bad
address, misalignment, undersized destination, corrupt source) never
touches memory outside registered ranges and leaves the destination with a
zeroed header that every later consumer rejects; host commands report it
as `VK_ERROR_UNKNOWN`. Scratch memory is never touched (the engine builds
in host memory); build sizes pass through the engine's prebuild scratch
estimates, and `minAccelerationStructureScratchOffsetAlignment` is 128.

Serialized data starts with the specification's header: the driver UUID
(the pipeline-cache UUID), a compatibility UUID naming the blob format
version, the serialized size, the deserialized size and the handle count,
followed by the referenced bottom-level addresses and the engine payload.
`vkGetDeviceAccelerationStructureCompatibilityKHR` compares both UUIDs.

The acceleration-structure descriptor stores the structure's buffer range,
so a shader-side consumer reads it as the structure's 64-bit device
address; a null handle writes a null descriptor. Limits follow the engine:
`maxGeometryCount` and `maxInstanceCount` are 2^24-1, `maxPrimitiveCount` is
2^29-1, and the per-stage and per-set descriptor limits are 16.
Capture/replay is not supported. Update-after-bind is (the extension makes
it mandatory): descriptor sets are read when a command executes, so a later
write is seen like any other update-after-bind descriptor's. The extension
also requires a Vulkan 1.2 device to report `descriptorIndexing`, which is
true (roadmap J2/K5), so `dEQP-VK.info.device_mandatory_features` passes
with ray tracing advertised.

## Error Handling and Security

Vulkan applications supply untrusted SPIR-V, object counts, offsets, indirect
dispatch dimensions, and pipeline cache blobs. The runtime must:

- Use checked arithmetic for allocation sizes, descriptor ranges, command
  stream growth, and dispatch workgroup products.
- Cap allocations and compiler resource use according to advertised limits.
- Translate `llvm::Error` into the narrowest applicable `VkResult`, while
  preserving diagnostics for `VK_EXT_debug_utils` or an opt-in log callback.
  (Status, roadmap C4a: `feme::vulkan::logCreationFailure`
  (`feme/lib/Vulkan/Diagnostics.h`) is the opt-in log callback this bullet
  named ahead of either it or `VK_EXT_debug_utils` existing --
  `vkCreateGraphicsPipelines` calls it in place of a bare `consumeError`,
  printing the discarded `llvm::Error`'s message to `errs()` when the host
  environment sets `FEME_VULKAN_LOG_CREATION_ERRORS`, and remaining silent
  otherwise. It is deliberately an environment variable rather than
  `VK_EXT_debug_utils` itself: the latter is an unimplemented extension with
  its own object model (`VkDebugUtilsMessengerEXT`) and severity/type
  filtering that roadmap C4a's actual problem -- a state-side pipeline
  rejection triaged from source instead of from output -- does not need.
  Other `consumeError`-shaped call sites (e.g. `vkCreateComputePipelines` in
  `Pipeline.cpp`) are not yet routed through it; C4a's own scope is the
  graphics pipeline rejections the roadmap named.)
- Never print from reusable library code or mutate process-global diagnostic
  state.
- Run SPIR-V import and the new Vulkan-to-FeMe translation surfaces under
  fuzzers.
- Treat unsupported shader operations as pipeline-creation failures, never as
  partially lowered executable code.
- Keep robust and non-robust access modes distinct. The ICD must never set
  `FEME_DESCRIPTOR_TRUSTED` for application-controlled accesses unless it has
  proved the complete accessed range.

Host memory safety is independent of the advertised `robustBufferAccess`
feature. Vulkan leaves the *values* produced by an out-of-bounds access
undefined when robustness is not enabled, but for a software driver an
undefined value must never become an arbitrary host read or write: the shader
and the application share one address space. Descriptor bounds are therefore
always enforced, and `robustBufferAccess` controls only whether the driver
promises the specification's defined return values and no-op writes.
`FEME_DESCRIPTOR_TRUSTED` is off by default and is set only where the complete
accessed range has been proved at compile time.

Out-of-host-memory conditions return `VK_ERROR_OUT_OF_HOST_MEMORY`. A shader
compile failure returns `VK_ERROR_INVALID_SHADER_NV` only when that extension's
semantics apply; otherwise pipeline creation should use the core-permitted
failure result and emit a useful debug diagnostic. Internal execution failures
after submission generally become device loss.

## Threading Rules

- Independent `VkDevice` objects share no mutable FeMe context.
- Each concurrent pipeline compile uses its own `feme::Context`, and the
  resulting `CompiledKernel` owns that context for the lifetime of the
  `VkPipeline`. No `feme::Context` is shared between threads.
- LLVM's process-global target initialization runs exactly once per process
  under a `std::once_flag`, guarded so that repeated `vkCreateInstance` calls
  and concurrent instances are safe. This is the one piece of global state the
  driver cannot avoid, and it is the reason the ICD must not export LLVM
  symbols (see "Process Coexistence and Symbol Visibility").
- Vulkan externally synchronized objects rely on the application's required
  synchronization; internally synchronized entrypoints protect their state.
- Command buffers are immutable while pending.
- Compiled kernels and pipeline metadata are immutable and may be invoked by
  multiple worker threads.
- Descriptor snapshots and push constants are submission-local.
- Allocation callbacks are called with the scope and alignment required by the
  Vulkan specification and never while holding unrelated queue locks.
- (roadmap `L228(j)`, fixed) `DescriptorSet` (`Descriptor.h`) internally locks
  the *contents* of its per-binding arrays (`Bindings`/`ImageBindings`/
  `InlineUniformBlockBindings` -- the map keys themselves are fixed for a
  set's whole lifetime, set once from its immutable `DescriptorSetLayout`, so
  only element contents need guarding): `write`/`writeInlineUniformBlock`
  lock while mutating, and `bindingArray`/`imageBindingArray`/
  `inlineUniformBlockData` return a snapshot copy taken under the same lock
  rather than a live `ArrayRef` into storage a concurrent write could still
  mutate afterward. This is what makes the previous bullet's "Descriptor
  snapshots ... are submission-local" claim actually true now that a
  submission's command buffers run on a background `QueueExecutor` worker
  thread (roadmap `L228(h)`/`(i)`) concurrently with further API calls
  (including `vkUpdateDescriptorSets`) on the caller's own thread --
  previously, an `updateAfterBind`-eligible descriptor set updated
  concurrently with a still-running submission that reads it had a genuine
  data race (a non-atomic per-element struct assignment could be observed
  torn: some fields from one write, some from another). See
  `DescriptorTest.cpp`'s `ConcurrentUpdateDescriptorSetsDoesNotRaceWithDispatchRead`
  for the regression test (verified to reliably fail without this locking
  and pass clean under Helgrind with it).

### Optional core 1.0 feature bits

Roadmap H7 surveyed every one of the ~52 optional `VkPhysicalDeviceFeatures`
bits this ICD still advertised `VK_FALSE` (beyond the handful earlier
milestones already claim -- `robustBufferAccess`/`dualSrcBlend`/
`textureCompressionASTC_LDR`/`multiViewport`/`tessellationShader`/
`geometryShader`), to find which ones the executor/pipeline layer already
genuinely implements and simply never advertised, versus which need real new
work. **Status (roadmap H7a): done for the first, low-risk cluster this
survey found.** `independentBlend` (`GraphicsPipeline.cpp`'s
`translateColorBlendState` already stores one `BlendState` per color
attachment, and `Executor.cpp`'s `mergeColor` already consumes each
independently), `logicOp` (the same function already reads
`logicOpEnable`/`logicOp`, and `Executor.cpp`'s `applyLogicOp` already
implements every `VkLogicOp` value), `occlusionQueryPrecise`
(`QueryPool.cpp`'s occlusion-query support, roadmap H2f, already
accumulates the real per-sample passed count, not a boolean
any-samples-passed), `multiDrawIndirect`, and `drawIndirectFirstInstance`
(`CommandBuffer.cpp`'s `readIndirectDraws`/`readIndirectMeshDraws` already
loop over an arbitrary `DrawCount` and already copy a nonzero
`firstInstance` through unconditionally) were all already correct behavior,
just never advertised -- flipped together as one commit, with
`maxDrawIndirectCount` raised from the spec-mandated `multiDrawIndirect ==
false` floor of `1` to `UINT32_MAX` to match (`readIndirectDraws`'s own
loop has no smaller real ceiling of its own). See "Roadmap H7a: measured
impact" in VulkanCTSReport.md for the full before/after CTS breakdown --
flipping each bit legitimately unblocks a real block of previously
`NotSupported` cases to attempt real execution, most of which now fail on
a separate, already-tracked, pre-existing gap (chiefly C8's own
matrix/aggregate `feme-cpu-simdize` legalization limitation and a broader
`vkCreateGraphicsPipelines` content gap unrelated to any of these five
bits), not a regression in any case that previously passed. **Status (roadmap H7d):
done for the depth-pipeline cluster.** `depthClamp` (`Executor.cpp`'s
`clipTriangle` skips its near/far Z-clip planes, and the *interpolated*
per-fragment depth is clamped to the viewport range at the single
barycentric-interpolation choke point shared by the triangle/line/point
paths -- not per-vertex in `projectVertex`, which real `deqp-vk`
reproduction found produces a false gradient instead of Vulkan's own
required uniform clamped result for a primitive with mixed in-range/
out-of-range vertex depths), `depthBiasClamp`
(`GraphicsPipeline.cpp` translates `depthBiasEnable`/the three bias
factors onto `RasterState`, and `Executor.cpp` computes
`depthBiasConstantFactor * r + depthBiasSlopeFactor * maxSlope`, clamped
via `depthBiasClamp`, once per triangle -- applied ahead of H7c's own
`PolygonMode` branch so Fill/Line/Point modes all inherit it), and
`depthBounds` (`GraphicsPipeline.cpp` drops the old `depthBoundsTestEnable`
rejection, and `Executor.cpp`'s `testDepthStencil` runs the depth bounds
test first, before the stencil test, against the value already stored in
the depth attachment) all needed real new translation and executor work,
unlike H7a's already-correct-but-unadvertised cluster. See "Roadmap H7d:
measured impact" in VulkanCTSReport.md for the full before/after CTS
breakdown. **Status (roadmap H7f/H7p): `alphaToOne` and `sampleRateShading`
both done.** `alphaToOne`
(`Executor.cpp`'s `processTile` forces every color attachment's output
alpha to `1.0` when `GraphicsPipeline::getAlphaToOneEnable()`) is real,
new executor work, confirmed conformant against a real
`dEQP-VK.pipeline.monolithic.multisample.alpha_to_one.*` re-run (4/4
feme-supported-sample-count cases passing) -- flipped to `VK_TRUE`.
`sampleRateShading`'s own executor plumbing (`processTile`'s outer
per-sample pass loop, narrowing each pass's `FemeFragmentInvocation` copy
to one sample) is likewise implemented and unit-tested, and roadmap H7o
went on to fix two real, distinct pipeline-creation-time gaps that had
blocked every `min_sample_shading*`/`sample_id.*` case from even
attempting real pipeline creation (a `SIMDize.cpp` divergent-vector-load
producer gap -- the real root cause, not the divergent buffer-store
address an earlier diagnosis incorrectly assumed, which was already
supported -- and a `RootConstantLowering.cpp`/
`SPIRVPushConstantLowering.cpp` metadata-copy bug dropping
`!feme.signature` for any push-constant-only function). With both fixed,
11/60 real `min_sample_shading_*` cases executed for the first time (up
from 0), but a third, distinct functional gap surfaced in
that re-run: `processTile`'s per-sample pass loop deliberately
kept every interpolated varying, including `gl_FragCoord`, at the pixel
center on every pass, so a `gl_FragCoord`-derived shader color recomputed
the identical value on every per-sample pass, genuinely failing (not
merely `NotSupported`) the strictest `min_sample_shading_enabled.
min_1_0.samples_2.quad` case. Roadmap H7p fixed this (re-deriving each
pass's `gl_FragCoord` from its own real per-sample position), but the
real case *still* failed identically even with that fix: a fourth,
independently-blocking bug, `CommandBuffer.cpp`'s `buildSubpassInputHeap`
using the currently-bound draw's own pipeline sample count for subpass
**input** attachments too, silently mis-addressing every `subpassLoad`
read whenever a later subpass's own pipeline sample count differs from
the earlier subpass's attachment it reads back (exactly this CTS test's
own render-pass structure). Fixed by threading a new, real
per-input-attachment `SubpassInputSampleCounts` vector through
`resolveDrawAttachments`/`buildSubpassInputHeap`. With all four gaps
closed, every feme-supported-sample-count `min_sample_shading*` case now
passes for real, so `sampleRateShading` flips to `VK_TRUE`. See
"Roadmap H7f: measured impact", "Roadmap H7o: measured impact", and
"Roadmap H7p: measured impact" in
VulkanCTSReport.md for the full before/after CTS breakdown. `alphaToCoverageEnable`
(roadmap H7n) is also now real: `Executor.cpp`'s per-lane `BaseCoverage` mask
clears a sample's coverage bit whenever the shaded fragment's location-0
alpha falls below a per-sample threshold `(S + 0.5) / SampleCount`, confirmed
against a real `dEQP-VK.pipeline.monolithic.multisample.alpha_to_coverage.*`
re-run (12/12 feme-supported-sample-count cases passing); it has no
`VkPhysicalDeviceFeatures` gate in the spec, so there is no feature bit to
flip. H7n's own real CTS re-run also surfaced (and H7q fixed) an unrelated,
pre-existing bug in a zero-color-attachment `VkRenderPass`'s render-target
sample-count derivation, and surfaced (and H7r fixed) a pre-existing,
unrelated lack of `VK_FORMAT_R5G6B5_UNORM_PACK16` (and 6 other packed
16-bit formats) support. H7r's own re-run then surfaced (and H7s fixed) a
separate, previously-untracked gap: a classic `VkRenderPass` subpass's
`VK_ATTACHMENT_UNUSED` color-attachment slot was rejected outright at both
pipeline-creation and render-pass-binding time, unlike dynamic rendering's
already-working `VK_NULL_HANDLE`-imageView equivalent (roadmap E5); both
call sites now reuse that same "present but unused" mechanism. H7s's own
re-run in turn surfaced a fourth gap (H7t, now closed): a fragment stage's
color output narrower than 4 components (e.g. a `vec3`) at a *used*
attachment location was rejected outright by both `GraphicsPipeline.cpp`'s
`validateStageInterfaces` and `Executor.cpp`'s fragment-output linkage;
both now accept `ComponentCount` in `{1, 2, 3, 4}`, with `Executor.cpp`'s
new `readFragmentColor` helper synthesizing any missing trailing
components to their spec-defined identity default (`0.0` for a missing
G/B, `1.0` for a missing A), mirroring the pre-existing
`ImageFixture.cpp` `unpackColor` precedent for a color format lacking a
channel entirely. With H7t closed, the H7n-H7s chain's own original
motivating case, `alpha_to_coverage_unused_attachment.*`, now passes in
full. See "Roadmap H7n: measured impact", "Roadmap H7r: measured impact",
"Roadmap H7s: measured impact", and "Roadmap H7t: measured impact" in
VulkanCTSReport.md for the full before/after CTS breakdown.

**Known gap (roadmap `ENV6(b)(2)(a)`, found but not yet fixed): `centroid`-
qualified interpolation uses the plain pixel center, not a true coverage-
weighted centroid.** `FragmentWrapper.cpp`'s `StageOpKind::InterpolateAtCentroid`
case (and ordinary `centroid`-qualified varying loads along the same path)
always sample at `PixelCenterX`/`PixelCenterY`, which per spec is only a
valid stand-in for the centroid when every covered sample's own weighted
average happens to equal the pixel center -- true on a fully-covered pixel,
but not guaranteed on a triangle edge, where only some samples are
covered. A correct implementation needs this quad's own per-sample
coverage mask threaded through into `FemeFragmentPrimitive` so the
centroid location can be computed as the coverage-weighted average of
only the actually-covered samples' own positions, rather than assumed to
equal the pixel center unconditionally. `dEQP-VK.pipeline.*.
multisample_interpolation.centroid_qualifier_inside_primitive.*` (9 cases)
is the CTS corpus's own direct test of this invariant (verifying the
interpolated centroid location stays within the triangle for every
pipeline-construction type and `2x`/`4x`/`8x` sample count) and fails for
exactly this reason. See "Roadmap `L502`" in VulkanCTSReport.md for the
root-cause investigation and `Roadmap.md`'s `ENV6(b)(2)(a)` for the scoped,
not-yet-started fix.
`vertexPipelineStoresAndAtomics`/`fragmentStoresAndAtomics` (roadmap H7g)
are now real too: a survey of `feme::cpu::runPipeline` (`Pipeline.cpp`)
confirmed no stage-based gate on storage-buffer/-texel-buffer writes ever
existed -- every pass touching a resource store already operates
identically regardless of stage -- so both feature bits simply flip to
`VK_TRUE` with zero compiler/executor changes, confirmed by a real
`dEQP-VK.binding_model.shader_access.*.storage_buffer.{vertex,fragment,
vertex_fragment}*` re-run (1200/1200 passing). Real SPIR-V atomic
operations and `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` writes both remain
separate, pre-existing, out-of-scope gaps unaffected by this row. H7g's
own re-run surfaced two further, unrelated gaps: `VK_KHR_push_descriptor`
(advertised, but never listed in `vk_gen_entrypoints.py`'s
`SUPPORTED_EXTENSIONS`) had its own `_KHR`-suffixed entry points resolve
to null, SIGSEGV'ing any `with_push` case -- fixed (roadmap H7u, folded
into H7g's own commit) by registering both as thin forwarders to their
already-implemented core names. A second, pre-existing `VK_KHR_
maintenance6` `bind2` (`vkCmdBindDescriptorSets2`) failure, confirmed
stage-independent via `git stash`, was investigated further as roadmap
H7v (closed): the "compute fails cleanly" half turned out to be an
unrelated, pre-existing, `bind2`-independent gap -- every real
`dEQP-VK.binding_model.shader_access.*.storage_buffer.compute*` case
failed at `vkCreateComputePipelines`, regardless of update method,
because `classifyVulkanBufferHandle` (`SPIRVResourceLowering.cpp`)
misclassified a pre-1.3-spelled storage buffer block (`Uniform` storage
class plus a `BufferBlock` decoration, still glslang's default spelling)
as a read-only uniform block, since that ambiguous storage-class value is
shared with a real uniform block and only the handle's own `Writable` int
parameter -- previously ignored -- tells them apart; fixed, confirmed by
a real re-run (80/80 non-`bind2` `storage_buffer.compute*` cases passing,
up from 0/80). The actual `bind2` SIGSEGV itself, once re-investigated
with a fresh gdb backtrace against both a `vertex` and (now reachable for
the first time) a `compute` case, is the identical crash shape in both: a
call through a null function-pointer slot in CTS's own cached
device-dispatch struct, traced to this environment's system Vulkan loader
(`libvulkan.so.1` 1.3.275.0, predating `VK_KHR_maintenance6`) never
querying this ICD for a device command name it does not itself know --
even though this ICD's own `EntryPoints.cpp`/`ProcAddr.cpp` fully
implement and expose `vkCmdBindDescriptorSets2` correctly (confirmed via
the existing `CommandBufferTest.cpp` unit test calling it directly). This
is an environment/toolchain limitation outside this repository, not a
feme defect, so H7v closes as "root-caused, no in-repo fix possible or
needed." See "Roadmap H7g: measured impact" and "Roadmap H7v: measured
impact" in VulkanCTSReport.md for the full before/after CTS breakdown.
The rest of H7's own survey
(`shaderClipDistance`/`shaderCullDistance`, `samplerAnisotropy`, and the
four `shaderStorageImage*` bits) each need real, independent work first
and remain open.

## Implementation Milestones

### V0: Loader-visible skeleton

- Add the optional Vulkan SDK dependency (via `find_package(Vulkan)`) and
  `vk.xml` entrypoint generator.
- Build the ICD shared library with hidden visibility and an export version
  script, and generate the development JSON manifest.
- Implement instance, physical-device, device, and one compute queue family.
- Implement truthful properties, features, memory properties, and extension
  enumeration, including device identity and the pinned subgroup size.
- Pass a loader smoke test and run a small client through
  `vkEnumeratePhysicalDevices` and `vkCreateDevice`.
- Pass a coexistence test with a second, LLVM-based system driver visible to
  the loader.

No shader execution is required in this milestone.

**Status: done.** `feme/utils/vk_gen_entrypoints.py` reads the Vulkan SDK's
`vk.xml` directly (core `VK_VERSION_1_0`/`VK_VERSION_1_1` commands only,
resolved transitively through any `VK_{BASE,COMPUTE,GRAPHICS}_VERSION_1_x`
sub-features a `vk.xml` revision links in via `depends`) and generates an
`FEME_VK_COMMAND`/`FEME_VK_COMMAND_IMPL` X-macro table, classifying
each command's dispatch level (global/instance/device) the same way the
Vulkan loader itself does; `lib/Vulkan/ImplementedEntrypoints.txt` lists the
~29 commands this milestone actually implements; every other core command
still occupies a table entry that resolves to null. `lib/Vulkan/Objects.h`
implements `Instance`/`PhysicalDevice`/`Device`/`Queue` with
`VkAllocationCallbacks`-aware allocation (`Icd.h`'s `Allocator`);
`PhysicalDeviceInfo.cpp` computes truthful properties, Vulkan 1.0 core
limits (the spec's own required minima, plus host-derived values for memory
size and the pinned subgroup size -- see `feme::cpu::resolveWaveSize`), an
all-false `VkPhysicalDeviceFeatures` (nothing is implemented well enough to
claim any yet), a single compute+transfer queue family, and an
`llvm::MD5`-derived device/pipeline-cache UUID pair folding in the LLVM
version, host triple/CPU name, and subgroup size. `lib/Vulkan/EntryPoints.cpp`
implements every command needed for the acceptance-test scenario in
"Testing Strategy" below, plus the loader's *required* entrypoints
(`vkGetPhysicalDeviceImageFormatProperties`/
`vkGetPhysicalDeviceSparseImageFormatProperties`, honestly unsupported since
no image exists yet, but present because the loader refuses to load an ICD
missing them -- `vkGetPhysicalDeviceImageFormatProperties` itself, and its
sibling `vkGetPhysicalDeviceFormatProperties`, stayed unconditional stubs
long after V5 added real image support; roadmap E24 replaced both with
real, format-accurate answers -- see "V5: Images and sampling"'s own
status note below). `feme/tools/feme-vulkan/VulkanICD.cpp` defines the four
loader-facing symbols (`vk_icdNegotiateLoaderICDInterfaceVersion`,
`vk_icdGetInstanceProcAddr`, `vk_icdGetPhysicalDeviceProcAddr`, the legacy
`vkGetInstanceProcAddr`) with explicit default visibility, restoring it
against `feme_vulkan`'s hidden-by-default preset; `libfeme_vulkan.map`
(alongside it in that same directory) exports exactly those four.
`feme/tools/feme-vulkan-loader-smoke` is a tiny
client linked against the *real* Vulkan loader (not `libfeme_vulkan`
directly); `feme/test/Vulkan/loader-smoke.test` runs it against the
build-tree manifest, and `two-icd-coexistence.test` runs it again with
Mesa's lavapipe manifest also on `VK_DRIVER_FILES`, both gated on lit
features (`system-vulkan-loader`/`system-second-vulkan-icd`) so a host
without a real loader or a second LLVM-based ICD installed skips them
instead of failing. `unittests/Vulkan` covers the object model, capability
truthfulness/determinism, and entrypoint-table dispatch-level filtering
directly against `FeMeVulkanCore` (a static library `feme_vulkan` links
into a real shared object; unit tests link it directly instead, since
hidden visibility only affects a *shared* object's exports).

Two scope decisions, recorded as deviations from this document's original
text:

- Formerly, V0 advertised `apiVersion = VK_API_VERSION_1_1` specifically so
  `VkPhysicalDeviceDriverProperties` did not need to be queryable yet. That
  deviation is now closed in part: this ICD advertises 1.2, answers both
  `VkPhysicalDeviceDriverProperties` and the promoted
  `VkPhysicalDeviceVulkan12Properties` chain with non-empty identifying
  strings plus a truthful zero `VkConformanceVersion`, and folds the same
  identity values into the device/pipeline-cache UUIDs. What remains open is
  the registered-driver-ID half: until FeMe has a Khronos-assigned
  `VkDriverId` of its own, the queried value stays `VK_DRIVER_ID_MAX_ENUM`
  alongside the reserved implementation-defined `vendorID`, rather than
  impersonating another driver.
- "Subgroup size"'s host-vector-width detection does not stand up a full
  `llvm::TargetMachine`/`TargetTransformInfo` the way `feme::Driver`'s own
  `getHostVectorBits` does; it uses `llvm::sys::getHostCPUFeatures()`
  directly instead. V0 does no shader compilation and therefore has no
  reason yet to perform the one-shot LLVM target-registry initialization
  "Process Coexistence and Symbol Visibility" requires before any such
  machinery runs; that initialization is deferred to whichever milestone
  (V0.5/V1) first JIT-compiles a pipeline.
- **Roadmap D0** bumped the advertised `apiVersion` again, from 1.2 to 1.4
  (`VK_API_VERSION_1_4`), reversing this document's own "Loader
  Integration" framing that the advertised version is "selected during
  implementation from the core command and CTS coverage actually
  achieved" -- D0 is a deliberate advance *ahead of* that coverage, to
  give Roadmap.md's new §1.9.2 a fixed target to plan the 1.3/1.4
  mandatory-feature work against, rather than re-deriving the target
  version at the end of every future roadmap step the way C6 had to
  re-derive it for 1.2. `vk_gen_entrypoints.py` still resolves only core
  `VK_VERSION_1_0`/`VK_VERSION_1_1` commands (see "Loader Integration"
  below); the 1.2-1.4 core command names it does not yet resolve remain
  future work, tracked by §1.9.2's D-series rows rather than by this
  document. See VulkanCTSReport.md's "Roadmap D0: measured impact" for
  what advertising 1.4 without the corresponding mandatory-feature work
  costs against a stock CTS run.

### V0.5: SPIR-V import that survives real shaders

This milestone exists because the importer, not the runtime, is the first
blocker. It is scheduled before V1 and its outcome may change V1's design.

- Assemble a corpus of glslang-, DXC-, and Clang-produced compute SPIR-V,
  including loops with value-carrying breaks, nested control flow, and
  `OpCopyObject`.
- Decide between fixing MLIR's SPIR-V structurized deserialization and adding
  an unstructured SPIR-V-to-LLVM path that relies on
  `feme::cpu::PreparePass`'s structurizer; prototype the chosen approach.
- Import the whole corpus without failure and round-trip it through the CPU
  pipeline's front half.
- Extend the SPIR-V importer fuzzer to the new path.

Status: decided in favor of the unstructured-CFG path and implemented as
`SPIRVImporter`'s unconditional default (see "SPIR-V import prerequisites"
above for the full writeup, including the downstream `spirv.mlir.loop` ->
`llvm` dialect conversion crash the prototype found and that the decision
avoids entirely, not only the originally-documented deserialization
rejection). Corpus: DXC-compiled (`feme/test/Tools/feme-run/SPIRV/{diamond,
loop-merge-phi}.hlsl`, gated on a new `system-dxc` lit feature so builds
without `dxc` installed skip cleanly) plus the pre-existing `llc`/SPIRV-
backend-sourced fixtures (`feme/test/Import/SPIRV/spirv-import-unstructured-
{default,fallback}.ll`); glslang was unavailable, so a GLSL-sourced entry is
still missing. "Round-trip it through the CPU pipeline's front half" is done
for both DXC entries -- `diamond.hlsl` JIT-dispatches end to end,
`loop-merge-phi.hlsl` imports/translates to raised LLVM IR (its own full
dispatch is blocked on `feme::cpu::LinearizePass`'s separate, pre-existing
loop-shape limitation, not on import). The fuzzer's seed corpus
(`feme/tools/feme-spirv-import-fuzzer/seed-corpus`) gained
`loop-merge-phi.spv`, an unstructured multi-block seed with a
merge-block-phi shape, alongside the pre-existing single-block seeds.
`OpCopyObject` was not reproduced with the DXC shaders this pass tried, so
it stays open rather than confirmed closed.

### V1: Empty compute dispatch

- Add device memory, buffers, shader modules, pipeline layouts, command pools,
  and command buffers.
- ~~Factor `CompiledKernel`/per-workgroup invocation out of `JITEngine`, with
  the wave loop and entry mask owned by `invokeGroup`~~ (closed by roadmap
  R21 under the name `feme::cpu::CompiledStage`, see "CPU Runtime API
  Changes" for the one deviation: the wave loop stays inside the compiled
  entry wrapper rather than moving to `invokeGroup`).
- Resolve group size from `LocalSize`, `LocalSizeId`, and the
  `BuiltIn WorkgroupSize` specialization-constant decoration.
- Compile and execute a resource-free SPIR-V compute shader using builtins.
- Implement queue submit, fences, queue/device idle, and private groupshared
  allocation.
- Implement direct dispatch, `vkCmdDispatchBase` emulation, and indirect
  dispatch, with dimension validation on all three.
- Populate `ArtifactInfo`'s wave size, group size, and groupshared fields.

This is the first end-to-end Vulkan-to-FeMe execution milestone. It remains a
development subset until all mandatory limits and operations for the manifest's
advertised core version are implemented. Push constants are deliberately *not*
here: they require root constant lowering broader than the single
`(b0, space0)`, non-array, constant-row-index shape `feme::cpu` implements
today, which is a multi-pass change of its own and is scheduled in V3.

**Status: done**, implemented across `feme/lib/Vulkan/{Memory,Buffer,
Pipeline,CommandBuffer,Sync,GroupSize}.{
  h, cpp}`, covered by
`feme/unittests/Vulkan/{Memory,Buffer,Pipeline,CommandBuffer,Sync,
GroupSize}Test.cpp`. `SyncTest.SubmitDispatchAndWaitOnFence` is this
milestone's own end-to-end scenario: it records `vkCmdBindPipeline` +
`vkCmdDispatch` against a real (MLIR-assembled) SPIR-V compute shader,
submits it to a queue, and observes the fence signal.

Deviations from this section's sketch, all with fuller rationale in the
implementing headers' own file comments:

- Group-size resolution (`LocalSize`/`LocalSizeId`/`BuiltIn WorkgroupSize`)
  is a Vulkan-ICD-local raw-SPIR-V-word scanner
  (`feme::vulkan::resolveComputeGroupSize`, GroupSize.h), not a change to
  the shared `feme::spirv::createConvertSPIRVToLLVMPass`. MLIR's
  `mlir::spirv::deserialize` does not preserve a `BuiltIn` decoration
  applied to a specialization-constant composite at all -- verified by
  reading `Deserializer::processSpecConstantComposite`/
  `processConstantComposite`, which never consult the generic
  per-result-id `decorations` map the way ops dispatched through the
  auto-generated instruction table do -- so there is no structured API
  left to recover it from. `VkSpecializationInfo` overrides are honored
  only for the specialization constants group-size resolution itself
  depends on (`SpecId`s reachable from `LocalSizeId`/the `WorkgroupSize`
  composite); a shader's other, unrelated specialization constants are
  not applied at all, since nothing in V1's own resource-free scope
  exercises them.
- `vkQueueSubmit` executes every submitted command buffer synchronously on
  the calling thread, one of the two first-implementation options
  "Queues, Scheduling, and Synchronization" explicitly allows, rather than
  a dedicated per-queue executor thread. A fence is therefore always
  already in its final state by the time `vkGetFenceStatus`/
  `vkWaitForFences`/`vkQueueWaitIdle`/`vkDeviceWaitIdle` could observe it.
- Dispatch execution (`feme::vulkan::executeCommandBuffer`,
  CommandBuffer.cpp) now shares `feme::cpu::dispatchGroups` scheduling with
  `JITEngine`. A device-owned pool lazily starts at most four workers and
  is shared across its queues; queues drain before the pool is destroyed.
  Each dispatch joins only its own task group before subsequent commands,
  fences or query updates. At most one task per worker owns reusable private
  groupshared scratch, so queued tasks and scratch allocations do not grow
  with grid size. Base offsets, indirect runtime counts, descriptor heaps
  and snapshotted push constants retain their existing semantics.
  Zero-sized grids do nothing and single groups use the calling thread.
  Standalone command buffers without a device pool retain serial execution.
- `VkPipelineLayout` accepts only `setLayoutCount == 0` and
  `pushConstantRangeCount == 0` (descriptor sets are V2, push constants
  are V3), matching "compile and execute a resource-free SPIR-V compute
  shader using builtins"; `vkCreateComputePipelines` also rejects a
  shader whose `ResourceInfo` shows it needs descriptor-heap, root-
  constant, or sampler-heap resources, since this milestone's pipeline
  layout has nothing to bind them to.
- The V1 command set is restricted to exactly the bullet list above:
  `vkCmdBindPipeline` (compute only), `vkCmdDispatch`, `vkCmdDispatchBase`,
  `vkCmdDispatchIndirect`. Buffer copies/fills, pipeline barriers, query
  pools, events, and secondary command buffers from "Command Buffers"'s
  fuller first command set are not yet implemented; buffer copies and
  barriers are explicitly scheduled in V2.
- `ArtifactInfo`'s wave size/group size/groupshared fields were already
  populated by roadmap R22 before this milestone began (see "CPU Runtime
  API Changes"); this milestone only consumes them
  (`StageArtifactInfo::GroupSharedSize` sizes each dispatch's private
  groupshared allocation).

### V2: Storage buffers and descriptors

- ~~Add a SPIR-V binding-to-heap normalization, since
  `BoundResourceNormalizationPass` handles DXIL only.~~ (closed by roadmap
  R26 for the shader-compiler half: `feme::cpu::SPIRVResourceLoweringPass`
  now normalizes an arrayed binding into a contiguous heap range with a
  range-checked, possibly-dynamic array index, matching
  `BoundResourceNormalizationPass`'s own DXIL treatment -- see "Required
  SPIR-V resource work" above. The Vulkan object-model half -- descriptor
  pools/sets/updates actually producing `BoundResourceBinding`s for a
  dispatch -- remains this milestone's own work, listed below.)
- ~~Complete SPIR-V `StorageBuffer` lowering to the CPU resource model.~~
  (already covered by R26's `SPIRVResourceLoweringPass`, plus this
  milestone's own storage-buffer descriptor writes/dynamic offsets below --
  no further shader-compiler change was needed once both existed)
- ~~Implement descriptor layouts, pools, sets, updates, binding, and dynamic
  storage-buffer offsets, with contiguous heap ranges for arrayed
  bindings.~~ (done: `feme::vulkan::DescriptorSetLayout`/`DescriptorPool`/
  `DescriptorSet` (Descriptor.h/.cpp) implement the object model; a
  descriptor set stores source Vulkan records -- bound buffer, offset,
  range -- per "Descriptor Model", not a `FemeDescriptor` directly.
  `vkCmdBindDescriptorSets` records the bound sets and the dynamic offsets
  consumed for them, in ascending (set, binding) order per spec; dispatch
  execution's `buildBoundResources` (CommandBuffer.cpp) then materializes
  one `FemeDescriptor` array per (set, binding) with a non-empty declared
  array, folding a dynamic binding's offset into the descriptor's `Data`
  pointer with no shader-side change, matching "Memory and Buffers". A
  (descriptor set, binding) identity is exactly
  `feme::cpu::BoundResourceRange`'s `(Space, BaseRegister)`, so
  `VkPipelineLayout`'s ordered `VkDescriptorSetLayout` list needs no
  translation table -- `vkCreateComputePipelines` validates each of a
  shader's `BoundResourceRange`s directly against it)
- ~~Implement buffer copy/fill/update commands and buffer barriers with the
  join semantics described above.~~ (done: `vkCmdCopyBuffer`/
  `vkCmdFillBuffer`/`vkCmdUpdateBuffer` (CommandBuffer.cpp) bounds-check
  every region before copying; `vkCmdPipelineBarrier` is recorded as a
  plain marker, since this milestone's execution model already runs every
  command to completion strictly in record order on a single thread -- see
  "Queues, Scheduling, and Synchronization" -- so the join it specifies is
  already satisfied by construction rather than needing any tracked
  dependency state)
- ~~Implement divergent groupshared access in `feme::cpu`, without which
  `maxComputeSharedMemorySize` cannot be honored for realistic shaders.~~
  (closed by roadmap R23, a prerequisite that landed before this milestone
  began; this milestone's own remaining work was raising the Vulkan-
  advertised `maxComputeSharedMemorySize` itself from the core-required
  minimum (16384) to 32768 now that the CPU-target gap is closed -- see
  "Limits and features")
- ~~Run a Vulkan compute shader that reads and writes storage buffers.~~
  (`StorageBufferDispatchTest.ReadsAndWritesThroughBoundDescriptorSet`/
  `.DynamicOffsetShiftsBoundBinding`, feme/unittests/Vulkan/
  CommandBufferTest.cpp, are this milestone's own end-to-end scenario:
  bind a descriptor set over two storage buffers, dispatch a shader that
  reads one and writes the other, and observe the host-visible result)
- ~~Differentially compare results with lavapipe for the supported
  subset.~~ (`feme-vulkan-storage-buffer-diff` (feme/tools/
  feme-vulkan-storage-buffer-diff) links the real Khronos loader, binds
  the same two storage buffers through a real `VkDescriptorSet`, and
  prints its output; `test/Vulkan/storage-buffer-lavapipe-diff.test` runs
  it once against FeMe's ICD and once against Mesa lavapipe's, with
  `VK_DRIVER_FILES` restricted to a single manifest each time, and diffs
  the two outputs)

**Status: done**, implemented across `feme/lib/Vulkan/{Descriptor,
Pipeline,CommandBuffer}.{
  h, cpp}`, covered by
`feme/unittests/Vulkan/{Descriptor,Pipeline,CommandBuffer}Test.cpp` and
`feme/test/Vulkan/storage-buffer-lavapipe-diff.test`.

Deviations from this section's sketch:

- Per-descriptor-type pool-size accounting (`VkDescriptorPoolCreateInfo::
  pPoolSizes`) is not modeled -- `DescriptorPool` only enforces `maxSets`.
  This milestone's only two descriptor types share one simple accounting
  rule, and a real application's pool-size list beyond that is otherwise
  upstream validation's job, not this ICD's own correctness surface.
- Descriptor copies (`vkUpdateDescriptorSets`'s `pDescriptorCopies`) are
  implemented (`DescriptorSet::write` reused from the copy source's
  already-written array), even though "Descriptor updates obey Vulkan's
  host synchronization rules" above only discusses writes -- it was no
  additional design surface once writes existed, so it is not left as a
  gap.
- Update-after-bind and descriptor update templates remain unimplemented,
  matching "The first version should omit those features and snapshot all
  used descriptors into a prepared dispatch before worker execution" --
  `buildBoundResources` runs once per dispatch preparation, reading
  whatever a descriptor set's bindings hold at that moment.

### V3: Uniform data, push constants, and synchronization

- ~~Complete FeMe root constant lowering beyond the single `(b0, space0)`,
  non-array, constant-row-index shape it supports today~~ (closed by roadmap
  R25, a prerequisite that landed before this milestone began -- see V3's
  own dependency on R25 in Roadmap.md), ~~and map Vulkan push constants onto
  it, covering the full advertised `maxPushConstantsSize`~~ (done: discovered
  a second, SPIR-V-specific prerequisite R25 did not cover -- a SPIR-V
  push-constant block had no CPU-target lowering into the root-constant
  block at all, since `feme::cpu::RootConstantLoweringPass` only recognizes
  DXIL's register-bound `dx.CBuffer`. `feme::cpu::
  SPIRVPushConstantLoweringPass` (plus `feme::cpu::
  SPIRVResourceLoweringPass`'s own combined-case handling for a function
  that also uses bound resources) fills that gap, recognizing a load
  through the push-constant global directly or through a constant-index
  `getelementptr` into it. Doing this also surfaced and fixed a real,
  previously-latent MLIR SPIRVToLLVM conversion bug: any `Block`-decorated
  struct with explicit per-member `Offset` decorations -- the shape every
  real (`dxc`-compiled or binary-round-tripped) push-constant or uniform
  block actually has -- failed to convert at all, because MLIR's own
  `convertStructTypeWithOffset` sanity-checks itself by comparing against
  `VulkanLayoutUtils::decorateType`, which drops any struct-level
  decoration when it recomputes a canonical layout. `feme::vulkan::
  PipelineLayout` now records `VkPushConstantRange`s, and
  `vkCreateComputePipelines` validates a shader's root-constant span is
  fully covered, byte for byte, by the layout's compute-visible ranges and
  fits `maxPushConstantsSize`; `vkCmdPushConstants` writes into new
  per-command-buffer push-constant execution state, snapshotted into
  `RootConstants` for every dispatch)
- ~~Implement uniform buffers and dynamic uniform offsets~~ (done: the
  Vulkan object model -- `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`/`_DYNAMIC`
  share storage buffers' pool/set/dynamic-offset accounting, materializing
  a read-only `FemeDescriptor` -- and the SPIR-V shader-compiler side both
  landed: a `Uniform` storage-class block's access shape,
  heterogeneously-typed fixed fields at fixed byte offsets, does not fit
  `feme::spirv::convertBufferBlockType`'s existing homogeneous-runtime-
  array model, so it needed its own conversion
  (`feme::spirv::convertUniformBlockType`, wrapping the block's own field
  struct directly in the same `spirv.VulkanBuffer` handle representation)
  and access-chain pattern (`feme::spirv::BlockAccessChainPattern`,
  resolving a field access to `llvm.spv.resource.getpointer` with the
  field's own struct index, one member per access -- deeper nesting into a
  field's own fields is left unmodeled, matching
  `feme::cpu::SPIRVPushConstantLoweringPass`'s own "one member per access"
  scope). `feme::cpu::SPIRVResourceLoweringPass` was generalized
  (`BufferKind::Storage`/`Uniform`) to lower that shape too: a uniform
  buffer's field index (always a compile-time constant) resolves directly
  to the field's own struct-layout byte offset -- no runtime index
  multiplication needed, unlike a storage buffer's dynamically-indexed
  array element -- and there is no `store` case at all, matching Vulkan's
  own read-only restriction on `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`.
  `UniformBufferDispatchTest` (feme/unittests/Vulkan/CommandBufferTest.cpp)
  is the end-to-end scenario: bind a uniform buffer and a storage buffer in
  one descriptor set, dispatch a shader that reads the uniform buffer's
  *second* field (proving the field resolves to its own offset, not just
  field 0's) and writes it to the storage buffer, and observe the result)
- ~~Implement binary and timeline semaphores across queues, including the
  host `vkSignalSemaphore`/`vkWaitSemaphores` paths~~ (done:
  `feme::vulkan::Semaphore` covers both kinds; the host timeline-semaphore
  functions are core-only, not `KHR`-suffixed, in Vulkan 1.2's feature set
  rather than 1.1's, so the advertised API version and
  `vk_gen_entrypoints.py`'s `CORE_FEATURES` both moved to 1.2, consistent
  with this ICD's existing precedent of advertising a version while
  implementing only a growing subset of its mandatory surface)
- ~~Add secondary command buffers and the supported event subset~~ (done:
  `vkAllocateCommandBuffers` accepts `VK_COMMAND_BUFFER_LEVEL_SECONDARY`,
  and `vkCmdExecuteCommands` interprets one into the primary command
  buffer's own execution state -- `executeCommandBuffer`'s per-command
  switch is now `executeCommandsInto`, taking the bound-pipeline/
  descriptor-set/push-constant state by reference so it composes for
  this rather than each secondary buffer needing its own; `feme::vulkan::
  Event` plus `vkCreateEvent`/`vkSetEvent`/`vkResetEvent`/`vkGetEventStatus`
  (host) and `vkCmdSetEvent`/`vkCmdResetEvent`/`vkCmdWaitEvents` (device))
- ~~Implement query pools with zero-valued timestamps~~ (done, broadened by
  roadmap C5 now that V6's graphics path exists: `feme::vulkan::QueryPool`
  still reports zero-valued `VK_QUERY_TYPE_TIMESTAMP` results, but also
  accepts `VK_QUERY_TYPE_OCCLUSION` and accumulates the exact number of
  covered samples whose depth/stencil tests pass across draws recorded
  between `vkCmdBeginQuery`/`vkCmdEndQuery`, reusing
  `feme::graphics::executeDraws`' real per-sample coverage and
  depth/stencil-test results rather than fabricating zero. Pipeline-
  statistics queries remain rejected: unlike occlusion, this ICD still has
  no truthful counter for them)
- ~~Verify workgroup barrier correctness for multi-wave groups under
  sequential wave execution~~ (done: every prior barrier/groupshared test,
  end to end and at the `feme::cpu::EntryWrapperPass` structural level
  alike, dispatched a group of exactly one wave;
  entry-wrapper-barrier-multi-wave.ll and multi-wave-barrier-groupshared.ll
  are the first coverage of a group spanning more than one -- see the
  latter's own comment for exactly what it does and does not prove, and
  why a per-wave-uniform published value cannot yet be expressed to prove
  the rest)

**Status: done.** Deviations from this section's sketch:

- A uniform buffer's field access supports only one struct member per
  access -- a nested field within one of the block's own struct- or
  array-typed fields is left unmodeled, the same "flat access only"
  narrowing `feme::cpu::SPIRVResourceLoweringPass` already applied to a
  storage buffer's own element fields (see that pass's header comment).
- Dynamic uniform buffer offsets are covered by the same
  `isDynamicDescriptorType`/dynamic-offset machinery storage buffers
  already used -- no separate implementation was needed once the
  descriptor-type acceptance was extended.


### V4: Typed buffers and broader compute

- ~~Map supported `VkFormat` values to `ResourceFormat`~~ (done:
  `feme::vulkan::mapVkFormat`/`formatElementSize`, Format.h/cpp, cover
  every format `feme::cpu::ResourceFormat` itself lists).
- ~~Implement uniform/storage texel buffers~~ (done, scoped: `VkBufferView`
  (Buffer.h/cpp) plus `VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER`/
  `_STORAGE_TEXEL_BUFFER` resolve to a `Kind::Typed` `FemeDescriptor`;
  `feme::cpu::SPIRVResourceLoweringPass` normalizes the `Dim::Buffer`
  `target("spirv.Image", ...)` handle LLVM's SPIRV backend materializes
  for one -- `OpImageRead`/`OpImageFetch`/`OpImageWrite` were already
  converted generically by the pre-existing `ImageReadPattern`/
  `ImageWritePattern` -- into `createTypedLoad`/`createTypedStore`.
  `VK_FORMAT_R32G32B32A32_SFLOAT`, `VK_FORMAT_R32G32B32A32_{
  UINT, SINT}`
  (added in a later V4 pass, alongside `femeCpuResourceLoadTypedV4I32`/
  `StoreTypedV4I32` and `isSupportedTexelElementType`'s `<4 x i32>`
  acceptance), and `VK_FORMAT_R8G8B8A8_{
  UNORM, SNORM, UINT, SINT}` (the
  latter three added in a still-later V4 follow-up pass, alongside
  `femeRTUnpackR8G8B8A8Snorm`/`Uint`/`Sint` and their `Pack` counterparts
  in FeMeRuntimeCPU.c) are usable in a texel buffer's `VkBufferView`,
  matching the formats the CPU runtime's typed-load/store helpers
  implement a conversion for; every other format `Format.h` maps is
  rejected at `vkCreateBufferView` by
  `feme::vulkan::isTexelBufferFormatSupported` (previously unenforced --
  any `mapVkFormat`-recognized format was silently accepted and would
  have been misconverted at dispatch time rather than rejected up front).
  Broader coverage (narrower-than-`<4 x T>` channel counts, the remaining
  16-bit-per-component packed formats, `R11G11B10_FLOAT`/
  `R10G10B10A2_*`) needs the runtime helper library to grow more
  `ResourceCallKind` mangled variants and, for the narrower channel
  counts, per-format zero/one-padding logic -- see Descriptor.h's file
  comment).
- ~~Expand subgroup, atomic, numeric-type, and robustness coverage~~ (done,
  scoped -- see "Deviations" below): `robustBufferAccess` is now
  advertised (`feme::cpu`'s bounds checking was already unconditional, so
  this closes an honesty gap rather than adding new checking), and
  `feme::cpu::SIMDizePass` now lowers Vulkan's `SubgroupSize`/
  `SubgroupLocalInvocationId` builtins -- previously raised to
  `llvm.spv.subgroup.*` calls with no CPU-target lowering at all, despite
  every other row of "Builtin and execution-shape mapping"'s table already
  working. Atomic and general numeric-type coverage are unchanged this
  milestone: SPIR-V has no dialect-conversion pattern for any
  `OpAtomic*` op at all yet (a gap this milestone's investigation found,
  not one already tracked), so a shader using one still fails to import a
  full pipeline; closing that is deferred, see "Deviations".
- ~~Add persistent pipeline cache object-code serialization, with header,
  UUID, and digest validation and a fuzzer over the blob parser~~ (done,
  scoped: `feme::vulkan::PipelineCache` -- previously `vkCreatePipelineCache`
  et al. did not exist at all, and `vkCreateComputePipelines` silently
  ignored its `VkPipelineCache` argument. The persistent blob is a
  `VkPipelineCacheHeaderVersionOne` header plus this ICD's own recorded
  key set and a SHA-256 digest, not relocatable object code -- see
  "Deviations" -- validated by `feme::vulkan::parsePipelineCacheBlob`
  (header/UUID/digest/bounds, any failure treated as an empty cache) and
  fuzzed by `feme-vulkan-pipeline-cache-fuzzer`. An in-process
  `CachedPipelineArtifact` *is* actually shared across a cache hit within
  one process, skipping recompilation).
- Begin Vulkan CTS runs for the intentionally advertised subset (see
  "Deviations": infrastructure only, no actual run).

**Status: partially done.** Deviations from this section's sketch:

- **Atomics are unraised from SPIR-V entirely.** MLIR's own
  `SPIRVToLLVM.cpp` conversion has no pattern for any `spirv.Atomic*` op
  (confirmed by inspection while scoping this milestone, not merely
  undocumented), unlike the buffer/image/sampling coverage this milestone
  otherwise builds on. Closing it needs a new `feme::spirv` conversion
  pattern (an atomic op's pointer already resolves through the same
  `spirv.VulkanBuffer`/image handle machinery this milestone extended for
  texel buffers) *and* a corresponding `feme::cpu` canonicalization step
  (a new `ResourceCallKind`-shaped call, or extending
  `SPIRVResourceLoweringPass`'s `hasOnlySupportedUses`/`lowerAccesses` to
  recognize an `AtomicRMWInst` alongside `load`/`store`) before it reaches
  `feme::cpu::SIMDizePass`'s existing (and already broad, DXIL-proven)
  atomic-widening support. Deferred past V4.
- **Numeric-type coverage is broader but still bounded.** The runtime now
  converts `R32G32B32A32_UINT`/`_SINT` (identity `<4 x i32>` reinterpret,
  `femeCpuResourceLoadTypedV4I32`/`StoreTypedV4I32`) and all four
  `R8G8B8A8_{
  UNORM, SNORM, UINT, SINT}` packed 8-bit-per-component formats
  (`femeRTUnpackR8G8B8A8Snorm`/`Uint`/`Sint` and their `Pack`
  counterparts, added in a follow-up V4 pass alongside the 32-bit float
  identity formats and `R8G8B8A8_UNORM` -- see
  `feme::vulkan::isTexelBufferFormatSupported`, the single place that
  whitelist lives and is enforced at `vkCreateBufferView`). ~~Roadmap L9~~
  (done): the single-channel 32-bit-identity formats (`R32_FLOAT`,
  `R32_UINT`, `R32_SINT` -- the `RWBuffer<int>`/`RWBuffer<float>` shape)
  are now supported too, at all three layers a single-channel texel
  buffer touches: `feme::cpu::SPIRVResourceLoweringPass::
  isSupportedTexelElementType` accepts a bare scalar `float`/`i32`
  element type (not just `<4 x float>`/`<4 x i32>`), matching the scalar
  shape `dxc`'s own `OpImageWrite` emits for one (`OpImageRead`/
  `OpImageFetch`'s Texel operand is unaffected -- SPIR-V's own spec
  already requires a full `<4 x T>` there regardless of channel count,
  which is why `femeCpuResourceLoadTypedV4F32`/`V4I32` needed their own
  fix below, not just the pass); `feme::vulkan::isTexelBufferFormatSupported`
  now accepts these three `VkFormat`s at `vkCreateBufferView`; and
  `femeCpuResourceLoadTypedV4F32`/`StoreTypedV4F32`/`LoadTypedV4I32`/
  `StoreTypedV4I32` (FeMeRuntimeCPU.c) now recognize these formats
  directly, zero/one-padding the unread G/B/A lanes on load and writing
  only the addressed R lane on store -- this last piece was only found by
  writing a real end-to-end `vkCmdDispatch` unit test
  (`ScalarIntTexelBufferDispatchTest`, CommandBufferTest.cpp): without it,
  a genuinely-bound `R32_UINT`/`R32_FLOAT`/`R32_SINT` buffer's *read* side
  silently produced zero, an entirely separate gap from the one the
  milestone's own text named. A distinct, dedicated scalar entry point
  pair (`femeCpuResourceLoadTypedF32`/`StoreTypedF32`/`LoadTypedI32`/
  `StoreTypedI32`) also exists, reusing the image-sampling path's own
  `femeRTImageFormatElementSize`/`femeRTUnpackImageTexel(I32)` tables,
  for any future caller that needs a scalar (rather than `<4 x T>`)
  load/store ABI directly. ~~Roadmap L7a~~ (done): the two-channel
  32-bit-identity formats (`R32G32_FLOAT`/`_UINT`/`_SINT` -- the
  `RWBuffer<float2>`/`RWBuffer<int2>` shape) are now supported at the
  `SPIRVResourceLoweringPass` layer too:
  `isSupportedTexelElementType` now accepts a genuine `<2 x float>`/
  `<2 x i32>` element type alongside the pre-existing scalar and `<4 x T>`
  shapes, matching the narrower `OpImageWrite` Texel operand `dxc` emits
  for a 2-channel `RWBuffer<T2>` (found via a real IR reduction of
  `Basic/Matrix/matrix_m-based_getter.test`'s own `RWBuffer<float2>
  OutVec2` write -- see roadmap L7a's own closure text). `<3 x T>` remains
  rejected (no 3-channel mandatory SPIR-V texel-buffer format exists).
  `vkCreateBufferView`'s own `isTexelBufferFormatSupported`/
  `isStorageTexelBufferFormatSupported` (Format.cpp) already accepted
  `R32G32_{FLOAT,UINT,SINT}` before this fix (added by an earlier,
  unrelated H8s/H19n format-properties pass) -- this fix's own gap was
  purely the resource-lowering pass's own width gate, not format
  validation; `femeCpuResourceLoadTypedV2F32`/`StoreTypedV2F32`/
  `LoadTypedV2I32`/`StoreTypedV2I32` (FeMeRuntimeCPU.c) are the new
  runtime entry points this shape needed, reusing the existing
  `femeRTUnpackImageTexel`/`PackImageTexel`(`I32`) per-format tables the
  image-sampling and V4 typed-buffer paths already shared. A real
  `deqp-vk` re-run (`dEQP-VK.image.load_store.{with,without}_format.
  buffer.r32g32_*`, 36 cases) shows 36/36 Pass both before and after this
  fix -- `deqp-vk` compiles every case via `glslang`, whose own
  `imageStore()` GLSL intrinsic always takes a full `vec4` regardless of
  format channel count, so it never reaches this narrower-than-`<4 x T>`
  shape at all; only `dxc`-compiled HLSL's `RWBuffer<T2>` does, confirmed
  instead via a real `offload-test-suite`/`feme-vk` A/B comparison
  (231 -> 235 Passed, exactly +4, zero regressions). Every other format
  `feme::cpu::ResourceFormat` lists -- the narrower-than-32-bit-per-
  component formats, the 16-bit-per-component packed formats
  (`R16G16B16A16_*`), and the `R11G11B10_FLOAT`/`R10G10B10A2_*` formats --
  remains rejected at `vkCreateBufferView` rather than misconverted.
- **The persistent pipeline cache blob carries no object code.** Per this
  section's own original sketch: "Persistent cache support therefore
  depends on a FeMe API that emits relocatable object code plus complete
  `ArtifactInfo`", which does not exist yet. `vkCreatePipelineCache`'s
  initial data can therefore only tell a fresh process which keys were
  known-good in some earlier one (real value for diagnostics/telemetry,
  and for `PipelineCacheTest.cpp`'s round-trip/tamper coverage, and for
  the fuzzer), not skip recompiling them -- an in-process hit (the same
  `VkPipelineCache` object, same process) *is* a real skip.
- **A real Vulkan-CTS run has now happened** (a later pass, once a
  VK-GL-CTS checkout became available in the environment) -- see
  `feme/docs/VulkanCTSReport.md` for the full report. `deqp-vk` is a
  separate, large upstream binary this milestone's own environment had no
  way to build or fetch (no network access to the Vulkan-CTS repository at
  the time); `feme/utils/filter_vulkan_cts_cases.py` (filtering a full case
  list to this ICD's advertised, compute-only subset) and
  `test/Vulkan/cts-compute-subset.test` (gated on a new `system-vulkan-cts`
  lit feature, so it skips cleanly everywhere `deqp-vk` is absent, the same
  way `system-dxc`/`system-second-vulkan-icd` already gate their own
  optional external tools) remain the in-tree, `lit`-integrated version of
  the same idea for any other host.

### V5: Images and sampling

- Design an image layout and sampler ABI rather than forcing images into the
  current buffer descriptor.
- Implement image memory requirements, image views, layout tracking, copies,
  storage images, sampled images, and samplers.
- Add the corresponding SPIR-V raising and CPU runtime helpers.

**Status: partially done.** The image layout/sampler ABI this section asked
for is not new work: roadmap R29 already designed and landed it as
`feme::cpu::FemeImageDescriptor`/`FemeSamplerDescriptor`
(feme/include/feme/Target/CPU/RuntimeABI.h), ahead of this milestone, exactly
so images did not have to be forced into `FemeDescriptor`'s buffer-oriented
shape -- this milestone's own work is entirely the Vulkan object model that
produces and consumes those descriptors:

- `feme::vulkan::Image`/`ImageView`/`Sampler` (lib/Vulkan/Image.{h,cpp}):
  `vkCreateImage`/`vkGetImageMemoryRequirements{
  , 2}`/`vkBindImageMemory{
  , 2}`/
  `vkCreateImageView`/`vkCreateSampler` and their destroy entry points. An
  image's storage is a packed, mip-major table of
  `feme::cpu::FemeImageSubresourceLayout` entries computed once at creation
  time (`Image`'s own file comment): `VK_IMAGE_TILING_LINEAR` and `_OPTIMAL`
  are not distinguished, since there is no real hardware tiling to model.
  Every subresource's `VkImageLayout` is tracked independently
  (`Image::layout`/`setLayout`).
- `vkCmdCopyBufferToImage`/`vkCmdCopyImageToBuffer`/`vkCmdCopyImage`
  (lib/Vulkan/CommandBuffer.cpp), and `vkCmdPipelineBarrier` gained real
  payload for the first time: an image memory barrier's layout transition is
  applied to its target image's tracked layout at execution time (every
  other barrier, buffer or memory, remains the no-op join V2 already
  documents, since this ICD's single-threaded sequential execution already
  satisfies it by construction).
- `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`/`_STORAGE_IMAGE`/`_SAMPLER`/
  `_COMBINED_IMAGE_SAMPLER`/`_INPUT_ATTACHMENT` descriptor types
  (lib/Vulkan/Descriptor.{h,cpp}): a `DescriptorSet` now holds a per-binding
  `DescriptorImageBinding` array alongside its existing buffer-oriented one,
  written by `vkUpdateDescriptorSets`/`vkCmdBindDescriptorSets`'s existing
  paths and copyable by `vkCmdCopyDescriptorSet`, exactly like a buffer
  binding. `INPUT_ATTACHMENT` is retained as the same read-only image-view +
  layout record as a sampled image here: creation/update/bind are part of the
  mandatory object model even though subpass-input shader consumption remains a
  separate follow-up.

**Former deviation, now closed: a real dispatch can consume an image and a
sampler.** This milestone originally stopped at the object model, because
materializing a `FemeImageDescriptor`/`FemeSamplerDescriptor` heap from a
Vulkan descriptor set at dispatch time needs the same kind of reflection
the CPU target already built for a *bound buffer* -- a
`(descriptor set, binding) -> heap slot` assignment discovered from the
shader itself -- which did not exist for an image or sampler handle. R30's
follow-up added it:

- `feme::cpu::BoundResourceRange` gained a `BoundResourceClass`, and
  `ResourceInfo`/`StageArtifactInfo` gained `ReservedImageHeapSize`/
  `ReservedSamplerHeapSize` (artifact ABI version 5), so a range can name
  the image or sampler heap rather than the buffer-oriented resource one.
- `feme::cpu::SPIRVResourceLoweringPass` normalizes a bound 2D sampled
  image and sampler into those heaps and lowers their accesses to
  `feme.cpu.image.*` (see "Canonical image operations" in
  FeMeGraphicsDesign.md).
- `buildBoundResources` (lib/Vulkan/CommandBuffer.cpp) resolves a set's
  `SAMPLED_IMAGE`/`STORAGE_IMAGE`/`SAMPLER`/`COMBINED_IMAGE_SAMPLER`
  bindings into those descriptor arrays -- a combined binding into both,
  since this ICD keeps the two separate -- and `PreparedDispatch`
  materializes each heap from the ranges of its own class. A view's mip
  subrange is expressed by slicing the image's own mip-layout table while
  keeping `Data` at the image base, which the ABI's base-relative
  `FemeImageSubresourceLayout::Offset`s make exact.
- `compileComputePipeline` no longer rejects `UsesSamplerHeap`; instead
  every bound range must be satisfied by a descriptor type of its own
  class, so a shader that samples through (set, binding) can no longer be
  handed a storage buffer there.

`unittests/Vulkan/CommandBufferTest.cpp`'s `SampledImageDispatchTest` runs
the whole path (a compute shader sampling a bound 2x2
`R32G32B32A32_SFLOAT` image through a bound sampler, writing the texel to a
storage buffer), and `feme/test/Vulkan/sampled-image-loader-smoke.test`
does the same through the real Khronos loader -- the sampling counterpart
to this milestone's copy-only `image-loader-smoke.test`.

Remaining narrowings, all inherited from R30's own scope (see
FeMeGraphicsDesign.md's "Canonical image operations") rather than specific
to this ICD: only a single-sampled, float sampled image could originally be
*read* by a shader, non-arrayed 2D only, and a nonzero base array layer was
left unwritten because the image descriptor ABI had no base-layer field --
roadmap H7b's own fix widened `materializeImageDescriptor` to a real
nonzero-`baseArrayLayer` descriptor, and H7b-a's own fix (below) widened
shader-visible handle classification itself to also accept
`Texture2DArray`/`TextureCube`/`TextureCubeArray`, so only "single-sampled,
float" remains a real narrowing today. A texel offset must still be zero.
Writing a storage image from a shader needs a `feme.cpu.image.store.*`
runtime helper that does not exist yet, so a `STORAGE_IMAGE` binding is
materialized but not yet writable. A shader-side `INPUT_ATTACHMENT` read is
likewise not lowered yet: the object model can carry the binding, but
subpass-input consumption remains part of the render-pass follow-up rather
than silently pretending an ordinary sampled-image lowering exists.
part of the render-pass follow-up rather than silently pretending an
ordinary sampled-image lowering exists.

Also out of scope, narrower deviations: a 3D array image is not modeled
(Vulkan itself does not allow one). Three of this section's own former
narrower gaps closed in a follow-up pass rather than staying open for R30:
multisample images are now accepted at the object-model level (a 2D
sampled/storage image may request up to 4 samples per texel, each stored
contiguously per R29's own `FemeImageSubresourceLayout::SampleStride` --
`Image.h`'s file comment; `vkCmdCopyImage` copies every sample of a
matching-sample-count region verbatim, but nothing resolves or reads an
individual sample from a shader yet, so a multisample image remains a pure
copy source/destination until R30 *and* V6 both land); `vkCmdCopyImage` now
requires only a matching texel size between its two images, not an
identical `VkFormat` (`CommandBuffer.cpp`'s `runCopyImage`) -- matching real
Vulkan's own "compatible formats" copy rule, which never converts values on
either side; and `vkCreateSampler` now explicitly rejects a chained
`VkSamplerCustomBorderColorCreateInfoEXT`/
`VkSamplerBorderColorComponentMappingCreateInfoEXT`, not only the
`..._CUSTOM_EXT` `VkBorderColor` enumerators it already rejected, since
neither extension is advertised.

Also confirmed, while investigating roadmap E15/E20/E21 (ASTC texture
compression): `FemeImageSubresourceLayout`'s stride is per-texel only
(`Image.cpp`'s `formatElementSize(Format) * SampleCount`-shaped math), so
no block-compressed `VkFormat` (ASTC, BC, or ETC2) can be accepted by
`vkCreateImage` yet regardless of `Format.cpp`'s own recognition of one --
a real block-compressed format needs this layout reworked to a
block-aligned extent and a bytes-per-block stride first. Tracked as part
of roadmap E20's scope rather than a narrowing of this milestone, since no
compressed format was ever in V5's own goals above.

**Roadmap L125(d)/L125(e)** closed another pre-existing narrowing:
`ImageView` used to drop `VkImageViewCreateInfo::components` entirely
(every image view was, in effect, always identity-swizzled). It now
stores the mapping verbatim (`ImageView::components()`, Image.h), and
`materializeImageDescriptor` (CommandBuffer.cpp) packs it into
`FemeImageDescriptor::Swizzle` (`resolveImageSwizzle`), which
`femeRTFetchTexel2D`/`femeRTFetchTexel3D` (FeMeRuntimeCPU.c) apply to a
synthesized border color (`SamplerAddressMode::ClampToBorder` resolving
out of range) via `femeRTApplyImageSwizzle` -- matching core Vulkan's own
rule that a `VK_BORDER_COLOR_*_TRANSPARENT_BLACK`/`*_OPAQUE_WHITE` border
is swizzled by the image view's own component mapping with no
`VK_EXT_border_color_swizzle` needed (`*_OPAQUE_BLACK`/custom border
colors do need that extension for a non-identity swizzle -- still
unimplemented, `vkCreateSampler` still rejects both border-color
extensions' `pNext` structs unconditionally, see above). L125(e) then
closed this fix's own residual gap: the border color itself is now
re-expanded per the sampled format's own channel count before the
swizzle applies (`femeRTImageFormatComponentMask`/
`femeRTExpandBorderColorForFormat`, FeMeRuntimeCPU.c) -- core Vulkan's
"conversion to RGBA" rule defaults a format's *missing* channels (e.g.
alpha, for a 3-component format) to `0`/`1` based on the *sampled
image's* format, not the nominally-named border color
(`VK_BORDER_COLOR_*_TRANSPARENT_BLACK` is conceptually `(0,0,0,0)`, but
samples as `(0,0,0,1)` through an alpha-less format like
`R32G32B32_FLOAT`, exactly like a real in-bounds texel of that format
would).

**Roadmap L125(f)** closed the residual gap noted above: an in-bounds
texel fetch now applies the image view's own component swizzle too, via
a new `ApplySwizzle` bool threaded through `femeRTFetchTexel2D`/
`femeRTFetchTexel3D` (and the `femeRTFetchTexel1D`/
`femeRTFetchTexel1DArray`/`femeRTFetchCubeSeamlessTexel` wrappers over
them). These helpers are shared between two different Vulkan semantics
-- a sampled-image fetch (`OpImageSample*`/`OpImageFetch`) must apply the
component mapping, while a storage-image load (`OpImageRead`,
`feme.cpu.image.load.*`) must not -- so every `Sample*`-family call site
now passes `ApplySwizzle=1` and every `Load*`-family call site passes
`ApplySwizzle=0`. **Still narrower than full `VkComponentMapping`
support**: `SampleCmp*`/`Gather*`/`GatherCmp*` (depth-compare and
four-tap gather, whose swizzle interaction with a single-channel dref
read or a `Component` selector is not yet resolved) still pass an
explicit `ApplySwizzle=0` -- tracked as new roadmap row L125(g).

**Roadmap L125(h)** closed the remaining gap noted above: the
integer-sampled (`*I32`) fetch family shares no code with the float
path L125(f) fixed, so it never picked up that fix at all. Mirroring
L125(f)'s exact design, a new `femeRTApplyImageSwizzleI32` (the
`FemeRTv4i32` counterpart of `femeRTApplyImageSwizzle`) and the same
`ApplySwizzle` bool now thread through `femeRTFetchTexel2DI32`/
`femeRTFetchTexel1DI32`/`femeRTFetchTexel1DArrayI32`/
`femeRTFetchTexel3DI32`, with every `femeCpuImageSample*V4I32` call
site passing `ApplySwizzle=1` and every `femeCpuImageLoad*V4I32` call
site passing `ApplySwizzle=0`. Unlike the float path, there is no
integer `SampleCmp*`/`Gather*`/`GatherCmp*` family at all (no such
intrinsics exist), so every `*I32` call site is now fully covered --
**L125(g)'s own deferred `SampleCmp*`/`Gather*`/`GatherCmp*` scope is
the only remaining gap** in this milestone's `VkComponentMapping`
support.

**Roadmap L125(g)** closed the plain-`Gather*` (non-Cmp) portion of
that remaining gap: per the Vulkan spec (`Vulkan-Docs`'s own
`textures.adoc`), a plain gather independently converts, substitutes,
and **swizzles** each of the four gathered neighbor texels first, and
only then does `OpImageGather`'s `Component` operand select a channel
from each already-swizzled result -- i.e. `Component` is post-swizzle,
not pre-swizzle. `femeCpuImageGather2DV4F32`/`GatherArray2DV4F32`/
`GatherCubeV4F32` now pass `ApplySwizzle=1` to each gathered-neighbor
`femeRTFetchTexel2D` call, so `Chan` indexes the already-swizzled
result. `SampleCmp*`/`GatherCmp*` remain deferred (now tracked as
roadmap row L125(i)): the spec confirms a depth-compare result flows
through the same substitution/swizzle pipeline as any texel's own
depth channel, but no CTS coverage combining a non-identity swizzle
with depth-compare was found, so implementing it would be spec-only
reasoning without a verifiable CTS repro.

This same investigation also found `shaderImageGatherExtended` had
never been advertised at all (default `VK_FALSE`), despite the runtime
and MLIR lowering already handling `Component` fully generically --
flipping it to `VK_TRUE` was a pure advertisement fix with no runtime
change, and is what unlocked the `dEQP-VK.glsl.texture_gather.*` CTS
group used to verify this row (previously entirely `NotSupported`).
That same CTS group also surfaced a **pre-existing, swizzle-unrelated**
Cube-gather correctness bug (reproduces with an identity swizzle too),
tracked separately as roadmap row L125(j).

**Roadmap L125(j)** closed that Cube-gather bug: `Gather*`/`GatherCmp*`
against a `Cube`/`CubeArray` view now share the exact same seamless
cross-face footprint remap that plain cube `Sample` already used
(`femeRTComputeCubeBilinearSupport`/`femeRTFetchCubeSeamlessTexel`,
including doubly-out-of-bounds corner averaging), replacing the
`femeRTComputeBilinearSupport`/`femeRTFetchTexel2D`-with-forced-
`ClampToEdge` approximation that clamped an edge-straddling footprint
in place instead of remapping it onto the correct neighboring face --
a real correctness gap under Vulkan's spec-mandated seamless cube
filtering, confirmed via VK-GL-CTS's own reference implementation
(`TextureCubeView::gather` reuses its sampling path's
`getCubeLinearSamples` verbatim) and a genuinely-failing CTS case.

**Roadmap L125(k) closed a third, previously-unfiled gap in this same
milestone: plain `Gather*` against an integer-sampled (`usampler*`/
`isampler*`) image was rejected outright**, since
`hasOnlySupportedImageUses` only ever recognized a `<4 x float>`
`OpImageGather` result. Widened that classification (and added the
matching `Gather2DI32`/`GatherArray2DI32`/`GatherCubeI32` call-builder
plumbing and `femeCpuImageGather*V4I32` runtime entries) to accept
`<4 x i32>` as well, reusing `femeRTFetchTexel2DI32` (L125(h)) for the
`Plain2D`/`Array2D` shapes and a new `femeRTFetchCubeSeamlessTexelI32`
(the integer counterpart of L125(j)'s own seamless cube-remap fetch)
for the `Cube` shape. `GatherCmp*` has no integer counterpart at all
(depth-format images are never integer-sampled in Vulkan), so that
family's rejection is unaffected and remains correct, permanent
behavior. With this row closed, **the only remaining gap in this
milestone's `VkComponentMapping`/`Gather*` coverage is L125(i)'s own
deferred `SampleCmp*`/`GatherCmp*` depth-compare swizzle question**,
still blocked on the same missing-CTS-coverage finding noted above.

**Roadmap H7b/H7b-a closed a separate, pre-existing narrowing: a shader
could not sample `Texture2DArray`/`TextureCube`/`TextureCubeArray`.** This
milestone's own `feme::vulkan::Image` never gained (and still does not
have) a real "Cube" physical dimension -- `Image`'s packed mip-major
subresource table above is array-of-2D-layers shaped regardless of the
view's `VkImageViewType`, and a cube(array) view is purely an *addressing*
convention over that same storage: 6 consecutive physical layers per cube,
in the fixed `+X,-X,+Y,-Y,+Z,-Z` face order Vulkan itself mandates. H7b's
own fix widened `materializeImageDescriptor`
(lib/Vulkan/CommandBuffer.cpp) to compute the correct base physical layer
for any of the 4 shapes rather than always hard-coding layer 0, which was
sufficient to make a cube(array) view's remaining layers/faces reach a
shader-visible descriptor at all; H7b-a's own fix then widened shader-side
*consumption* of that descriptor, which had been rejected earlier in the
pipeline, at pipeline-creation-time handle classification, before H7b's
fix could even matter:
`feme::cpu::SPIRVResourceLoweringPass::classifySampledImage2DHandle`
(lib/Transforms/CPU/SPIRVResourceLowering.cpp) and DXIL's
`classifyImageHandle` (lib/Transforms/CPU/ResourceLowering.cpp) now both
accept `Dim::Cube`/arrayed `Dim::2D`/arrayed `Dim::Cube` (SPIR-V) and
`Texture2DArray`/`TextureCube`/`TextureCubeArray` (DXIL) sampled-image
handles, alongside the pre-existing non-arrayed `Dim::2D`/`Texture2D`
case, each producing a distinct `ImageShape` the runtime lowering
dispatches on. A new CPU runtime primitive,
`femeRTSelectCubeFace` (feme/runtime/CPU/FeMeRuntimeCPU.c), implements the
classic "major axis" algorithm: the largest-magnitude component of the
3-component direction vector picks one of the 6 faces and its sign picks
which of the pair, and the other two components (divided by that
magnitude and rescaled into `[0, 1]`) become the face's 2D UV --
`CubeArray`'s 4th (array-layer) component is rounded to the nearest
integer and clamped, exactly like a real GPU's own driver, before being
folded into the physical-layer computation above (`cubeIndex*6 + face`).
This algorithm choice (nearest-face selection with no seam blending) is
new to this project as of H7b-a and is not otherwise justified by an
earlier design decision, since no earlier milestone sampled a cube face at
all; it was chosen because it is the standard, widely-implemented
convention (matching, e.g., a real GPU driver's own filtering-independent
face/UV derivation step) and keeps the existing nearest/bilinear texel
filtering in `femeRTSamplePoint2D` unmodified and reusable once the face
and UV are known. `unittests/Vulkan/CommandBufferTest.cpp`'s
`CubeArraySampledImageDispatchTest` exercises the full pipeline
end-to-end, including this face-selection math, against a
`VK_IMAGE_VIEW_TYPE_CUBE_ARRAY` view.

**Roadmap E24 closed a separate, pre-existing gap this milestone's own
scope never covered: `vkGetPhysicalDeviceFormatProperties`/
`vkGetPhysicalDeviceImageFormatProperties` themselves.** Both had stayed
V0-era stubs (`vkGetPhysicalDeviceFormatProperties` unconditionally
reporting an all-zero `VkFormatProperties`, `vkGetPhysicalDeviceImage
FormatProperties` unconditionally returning `VK_ERROR_FORMAT_NOT_
SUPPORTED`) for every `VkFormat`, more than ten commits after this
milestone gave images real support -- roadmap E22's own CTS run found
this blocked every texture-creation-shaped `dEQP-VK.texture.*` case
outright, since `vktTextureTestUtil.cpp`'s own capability probe calls
`vkGetPhysicalDeviceImageFormatProperties` before creating any image, of
any format. `feme::vulkan::formatFeatureFlags` (Format.h) now computes
the real `VkFormatFeatureFlags` this ICD implements per format, reusing
existing, already-tested predicates rather than a fresh guess:
`RenderPass.h`'s `isSupportedColorAttachmentFormat`/
`isSupportedDepthAttachmentFormat`/`isSupportedStencilAttachmentFormat`
for the two attachment bits, the CPU runtime's own three-format sampling
table (plus the ASTC LDR bridge `materializeImageDescriptor` builds on
top of it, roadmap E23) for the two sampled-image bits, and
`ImageOps.cpp`'s `runBlitImage` block-compressed-destination/HDR-ASTC-
source rejections for the two blit bits.
`VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT` is never set for any format: no
`feme.cpu.image.store.*` runtime helper exists yet (this milestone's own
"Writing a storage image from a shader needs a `feme.cpp.image.store.*`
runtime helper that does not exist yet" narrowing above), so a
`STORAGE_IMAGE` binding stays materialized-but-not-writable exactly as
already documented; advertising the feature bit anyway would have been a
capability claim no shader could actually exercise.
`vkGetPhysicalDeviceImageFormatProperties` rejects any `usage` this
`VkFormatFeatureFlags` result has no matching bit for, then reports real
`maxExtent`/`maxMipLevels`/`maxArrayLayers`/`sampleCounts`/
`maxResourceSize` values computed by reusing `vkCreateImage`'s own shape
validation (`isValidImageShape`/`supportedSampleCounts`, now exposed from
Image.cpp for exactly this) and subresource-size math
(`computeImageCreateInfoSize`) against the maximal shape this device's
own limits allow -- so a real application, or `deqp-vk`, gets the same
answer `vkCreateImage` itself would give for that shape, not an
independently-maintained second guess. Measuring this against `deqp-vk`
found (and this row's own fix closed) a real, `blockPointer`-assertion
crash in `CommandBuffer.cpp`'s `runCopyImage`: a single `Compressed` flag
derived from the *source* image alone and applied to both sides of a
`vkCmdCopyImage` call asserted the moment a real
`dEQP-VK.api.copy_and_blit.*` case -- unreachable before this row made
the capability query answer honestly enough for `deqp-vk` to create a
compressed/uncompressed image pair at all -- copied a block-compressed
source into a same-byte-size uncompressed destination (one ASTC block
<-> one `R32G32B32A32_UINT` texel, both 16 bytes), a copy real Vulkan's
own "compatible formats" rule already permits. `runCopyImage` now tracks
each side's compressed-ness (and block shape) independently; see
VulkanCTSReport.md's "Roadmap E24: measured impact" for the CTS numbers
this unblocked.

**Update (roadmap E25, closed):** the CPU runtime's typed sample table
(`femeRTImageFormatElementSize`/`femeRTUnpackImageTexel`,
feme/runtime/CPU/FeMeRuntimeCPU.c) broadened from the three formats above
to every non-integer, non-block-compressed, non-depth/stencil format
`feme::cpu::ResourceFormat` lists: the partial-component identity float
formats (`R32_FLOAT`/`R32G32_FLOAT`/`R32G32B32_FLOAT`, padding a missing
component the way `OpImageFetch` does), `R8G8B8A8_SNORM`, a hand-written
binary16-to-`float` conversion for `R16G16B16A16_FLOAT` (this file cannot
assume hardware half-float support), and three more packed-word formats
(`R11G11B10_FLOAT`, `R10G10B10A2_UNORM`, `B8G8R8A8_UNORM`) plus the two
`VK_KHR_maintenance5` formats (`A8_UNORM`, `A1B5G5R5_UNORM`).
`formatFeatureFlags` (Format.cpp) now advertises `SAMPLED_IMAGE_BIT`/
`SAMPLED_IMAGE_FILTER_LINEAR_BIT` for exactly this broadened set. A
`_UINT`/`_SINT` format is deliberately still excluded: every
`feme.cpu.image.*` entry point returns `<4 x float>`, and no
integer-returning counterpart exists yet to consume an integer format's
decoded value, so this row leaves that gap for whichever future milestone
adds one, the same "mechanical, added on demand" scoping this row's own
predecessors used.

**Update (roadmap E26, closed):** that integer-format gap is closed for
the mandatory-sampled subset the Vulkan spec's own "Mandatory Format
Support" tables require. A new `feme.cpu.image.load.2d.v4i32` entry point
(`feme::cpu::ImageCalls`' `ImageCallKind::Load2DI32`) and a new
`femeRTUnpackImageTexelI32` decode table (feme/runtime/CPU/
FeMeRuntimeCPU.c, sharing `femeRTImageFormatElementSize` with the float
path -- a texel's byte size does not depend on which vector type reads it
back) give `R32G32B32A32_UINT`/`_SINT`, `R16G16B16A16_UINT`/`_SINT`,
`R8G8B8A8_UINT`/`_SINT`, and `R10G10B10A2_UINT` somewhere correct to go.
`feme::cpu::SPIRVResourceLoweringPass` raises an integer 2D
`OpImageFetch` to it the same way it already raised a float one, but
raises no filtered-sample counterpart: SPIR-V never legalizes
`OpImageSample*` against an integer-sampled image, only `OpImageFetch`,
so "what would filtering even mean for one" -- this row's own open
question -- has a definite answer: nothing, there is no such op to lower.
`formatFeatureFlags` (Format.cpp) now advertises `SAMPLED_IMAGE_BIT` (never
`_FILTER_LINEAR_BIT`, for the same reason) for exactly that mandatory-
sampled integer set. Left open, and narrower than "every integer format":
the non-mandatory partial-component integer formats (`R32_UINT`/
`R32G32_UINT`/`R32G32B32_UINT` and their `_SINT` counterparts) are not
decoded either, the same "mechanical, added on demand" scoping this row's
own predecessor used.

**Update (roadmap H7r, closed):** 7 more packed 16-bit formats --
`R4G4B4A4_UNORM_PACK16`, `B4G4R4A4_UNORM_PACK16`, `R5G6B5_UNORM_PACK16`,
`B5G6R5_UNORM_PACK16`, `R5G5B5A1_UNORM_PACK16`, `B5G5R5A1_UNORM_PACK16`,
and `A1R5G5B5_UNORM_PACK16` -- gained real, working color-attachment
support (`Format.cpp`'s `mapVkFormat`/`formatElementSize`, `RenderPass.cpp`'s
`isSupportedColorAttachmentFormat`, `ImageFixture.cpp`'s `getFormatInfo`/
`packClearColor`/`unpackColor`), matching `A1B5G5R5_UNORM`'s tier of
support (a real, functional attachment) rather than `A4R4G4B4_UNORM`'s
recognized-only one, since the CTS case motivating this row
(`alpha_to_coverage_unused_attachment.*`, hard-coded to
`VK_FORMAT_R5G6B5_UNORM_PACK16`) needs a real attachment. None of the 7
gets a `FeMeRuntimeCPU.c` sampling case (matching `A4R4G4B4_UNORM`'s
precedent for un-sampled recognized formats), so `formatFeatureFlags`
correctly leaves `SAMPLED_IMAGE_BIT` unset for all 7. All 7 are appended
at the very end of the `ResourceFormat` enum (after `ASTC_12x12_SFLOAT`),
not grouped near their thematic siblings, because `FeMeRuntimeCPU.c`'s
image-sampling tables switch on `ResourceFormat`'s raw ordinal via
hard-coded integer case labels, not symbolic names -- any future addition
to `ResourceFormat` must follow this same append-only convention, or
manually update every hard-coded case in `FeMeRuntimeCPU.c` to match the
new ordinals instead. See VulkanCTSReport.md's "Roadmap H7r: measured
impact" for the CTS numbers this unblocked.

**Update (roadmap E20, closed):** that block-aligned layout rework has
landed. `computeSubresourceLayouts` (Image.cpp) now takes a block
width/height/bytes-per-block triple (`Format.h`'s `blockWidth`/
`blockHeight`/`bytesPerBlock`, which fall back to `{1, 1,
formatElementSize(Format)}` for a non-block-compressed format) instead of
a bare texel size, so the same formula this milestone's own per-texel math
used now generalizes to either family without special-casing. This is
still not enough to accept a block-compressed image, though: `Image::
texelPointer` (and every `ImageOps.cpp`/`CommandBuffer.cpp` caller of it)
still addresses one texel at a time, which is meaningless for compressed
storage, so `vkCreateImage` keeps rejecting every ASTC `VkFormat` outright
-- the same "object model first, shader/copy consumption later" boundary
this milestone's own R30 follow-up already drew for image/sampler
descriptors, now drawn again one layer down. Roadmap E22 is the follow-up
that reworks the copy/blit/resolve paths to address a block-compressed
image per block and removes that rejection.

**Update (roadmap E21, closed):** the 14 HDR-only ASTC `VkFormat` values
(`VK_EXT_texture_compression_astc_hdr`) are now recognized by
`mapVkFormat` and have a real decoder (`feme::vulkan::decodeASTCBlockHDR`,
`ASTCDecode.h`), same as E20's LDR ones. This does not change anything
above: `vkCreateImage` rejects an HDR ASTC `VkFormat` for the identical
"no per-block copy/sampling path yet" reason it already rejects an LDR
one, so E22 covers both dynamic ranges' pipeline wiring together rather
than needing its own HDR-specific follow-up.

**Update (roadmap H8c, partially closed):** a complete ETC2/EAC block
decoder (`feme::vulkan::decodeETC2Block`/
`decodeETC2PunchthroughAlphaBlock`/`decodeEACBlock`, `ETC2Decode.h`) now
exists, covering all 10 `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*` formats'
own algorithm, following the same "decoder first, wiring later" shape
E20 established. Unlike E20 at the time it landed, this decoder has no
block-aligned-layout prerequisite left to build (E20/E22's own rework
already generalized `computeSubresourceLayouts` to any block
width/height/bytes-per-block triple) -- the remaining wiring is purely
`Format.h`'s `ResourceFormat`/`mapVkFormat` entries plus the same
per-block copy/sampling path `ImageOps.cpp`/`CommandBuffer.cpp` already
grew for ASTC, tracked as roadmap H8j. BC1-7 (the other half of H8c's
original scope) remains fully unimplemented, tracked as roadmap H8i.

**Update (roadmap H8i, partially closed):** a complete BC1-5 block
decoder (`feme::vulkan::decodeBC1Block`/`decodeBC2Block`/
`decodeBC3Block`/`decodeBC4Block`/`decodeBC5Block`, `BCDecode.h`) now
exists, covering 12 of the 16 `VK_FORMAT_BC*` formats' own algorithm,
mirroring `ETC2Decode.h`'s own H8c precedent (decoder first, no wiring
yet, no block-aligned-layout prerequisite left to build since E20/E22's
generalization already covers any block width/height/bytes-per-block
triple). Two deliberate deviations from a literal reading of the
Khronos S3TC/RGTC specification prose are documented directly in
`BCDecode.h`'s own file comment, both resolved in favor of matching
`VK-GL-CTS`'s own `tcuCompressedTexture.cpp` reference decoder (the
actual ground truth for CTS pass/fail) rather than the spec text: BC1's
`color0 == color1` four-color/three-color mode-selection edge case, and
BC4/BC5's index-table arithmetic (this implementation stays truncating
integer, matching the spec table's own formula shape and BC3's alpha
channel exactly, while CTS's own BC4/BC5 reference decoder computes in
`float` -- a difference not expected to matter until a future wiring row
does a real numeric comparison). BC6H/BC7 remain fully unimplemented,
deferred to new roadmap row H8k; wiring the now-complete BC1-5 decoder
into a real consumer is deferred to a future row alongside H8j's own
ETC2/EAC wiring.

**Update (roadmap H8k, closed):** a pure scoping pass, no code change.
Read `bptc.txt` (the Khronos `DataFormat` specification file covering
both BC6H and BC7) directly, confirming BC7's own 8-mode,
partition/subset/rotation/index-selection/P-bit bit-packing complexity
and BC6H's own further half-float-endpoint-unquantization complexity on
top of a comparable partition/subset foundation. Split into new sibling
rows H8l (BC7, attempt first) and H8m (BC6H, attempt second, reusing
H8l's own partition-table/anchor-index machinery) rather than
attempting either here.

**Update (roadmap H8l, closed):** a complete BC7 block decoder
(`feme::vulkan::decodeBC7Block`, `BC7Decode.h`) now exists, covering all
8 BC7 modes' own algorithm (1-3 subsets, partition selection, rotation,
index selection, per-endpoint or shared P-bits, the anchor-index
bit-saving convention), mirroring `BCDecode.h`'s own H8i precedent
(decoder first, no wiring yet). Unlike H8i, the partition/anchor-index
lookup tables (`kPartitions2`/`kPartitions3`, 64x16 entries each, plus
three 64-entry anchor tables) were copied verbatim from `VK-GL-CTS`'s
own `tcuCompressedTexture.cpp` reference decoder rather than
hand-transcribed from `bptc.txt`'s own spec prose, since these are pure
lookup tables (no formula to derive/verify) and CTS is the actual
conformance ground truth this project is scored against; understanding
was still cross-checked against the spec's own worked numeric example.
Also unlike H8i, no CTS-vs-spec discrepancy needed documenting: BC7's
own interpolation formula (a single shared weighted-rounding formula,
`((64-w)*a + w*b + 32) >> 6`) is identical in both sources for every
mode and channel. BC6H remains fully unimplemented, tracked as roadmap
H8m, which can now reuse this row's own partition-table and
per-subset/anchor-index code directly; wiring the now-complete BC7
decoder into a real consumer is deferred to a future row alongside
H8j's own ETC2/EAC wiring and H8i's own BC1-5 wiring.

**Update (roadmap H8m, closed):** a complete BC6H block decoder
(`feme::vulkan::decodeBC6HBlock`, `BC6HDecode.h`) now exists, covering
all 14 BC6H modes (2-subset "partitioned" and 1-subset "direct"
endpoint layouts, per-mode delta-encoded or full-precision endpoints)
and both `VK_FORMAT_BC6H_{U,S}FLOAT_BLOCK` sign conventions, ported
directly from `VK-GL-CTS`'s own `decompressBc6H` reference decoder --
this time both its lookup tables *and* its per-mode bit-layout logic,
extending H8l's own "CTS is the ground truth for enumerated data"
reasoning to the per-mode field-extraction code itself, given the size
and irregularity of BC6H's own 14-mode table versus BC7's 8. A small
preparatory refactor factored BC7's own 2-subset-only partition/anchor
tables out of `BC7Decode.cpp` into a new shared
`bcpartitions::Partitions2`/`AnchorSecondSubset2` (`BCPartitionTables.h`/
`.cpp`), since BC6H needs the identical tables verbatim and has no
3-subset modes of its own (BC7's own `kPartitions3` stays private).
BC6H also needed one genuinely new capability no other decoder in this
file's own family has needed: two modes (12, 13) store a couple of
"extra precision" endpoint bits in a deliberately bit-reversed field,
requiring `getBits128` to grow a reversed-range extraction mode
alongside its existing forward-range one. Given BC6H's much higher
per-mode irregularity, verification did not hand-construct bit-exact
test vectors (as H8l did for BC7) but instead cross-checked an
independent, separately-typed Python re-transcription of the same CTS
algorithm against the compiled decoder over 840 randomly generated
blocks (all 14 modes x signed/unsigned x 30 trials) plus all 4
reserved/invalid mode patterns -- this caught a genuine
unsigned/signed-promotion bug in `interpolate` (BC6H's endpoints, unlike
BC7's, can be negative) before any test vector was hardcoded. **This
closes the entire BC1-7 decoder family**: all 16 `VK_FORMAT_BC*`
formats now have a complete, directly-unit-tested decoder (BC1-5/H8i,
BC7/H8l, BC6H/this row); only the shared wiring step remains, newly
tracked as roadmap H8n since no BC wiring row existed yet (H8j only
covers ETC2/EAC's own wiring).

**Update (roadmap H8j, closed):** H8c's own complete ETC2/EAC decoder
(`ETC2Decode.h`) is now wired into a real consumer, mirroring the exact
shape E22/E23 gave ASTC and (later) H8n/H8o gave BC: 10 new
`ResourceFormat` enumerators plus `Format.cpp`'s `mapVkFormat`/
`formatFeatureFlags` entries (`BLIT_SRC_BIT` granted directly, in the
same commit as the mapping -- unlike BC, ETC2/EAC has no half-float
sampling-bridge-target bug to necessitate deferring it), a new
`ETC2SamplingBridge.h`/`.cpp` (`etc2SamplingTarget`/
`decodeETC2FormatBlock`, mirroring `BCSamplingBridge.h`), and a new
`isETC2Format` branch in both `CommandBuffer.cpp`'s
`materializeImageDescriptor` (shader sampling) and `ImageOps.cpp`'s
`runBlitImage` (blit source). One real pre-existing gap surfaced while
choosing `EAC_R11`/`EAC_R11G11`'s own sampling-bridge targets:
`ImageFixture.cpp`'s `packClearColor`/`unpackColor` had no case at all
for `R16_UNORM`/`R16_SNORM`/`R16G16_UNORM`/`R16G16_SNORM` -- the 16-bit
analogue of H8o's own R8/R8G8 fix -- closed the same way, with a
dedicated case per format anchored at logical red. A real `deqp-vk` run
confirms the mandatory `dEQP-VK.api.info.format_properties.
compressed_formats` format-table check now `Pass`es (previously a
`QualityWarning`), so `PhysicalDeviceInfo.cpp`'s `textureCompressionETC2`
flips to `VK_TRUE` for real; all 10 real
`dEQP-VK.texture.compressed.{etc2,eac}*_pot` cases `Pass` end to end.
This closes the entire ETC2/EAC wiring row; BC1-7's own equivalent
wiring stays open as roadmap H8n.

**Update (roadmap E22, closed):** `vkCreateImage` no longer rejects a
block-compressed `VkFormat`. `Image::blockPointer` addresses one a whole
block at a time (`texelPointer`, meaningless for one, still asserts
against it), and `CommandBuffer.cpp`'s `vkCmdCopyImage`/
`vkCmdCopyBufferToImage`/`vkCmdCopyImageToBuffer` use it -- `bytesPerBlock`/
`blockWidth`/`blockHeight` (Format.h) replace `formatElementSize`
throughout those paths, a no-op change for a non-block-compressed format,
so one implementation now covers both families. `ImageOps.cpp`'s
`runResolveImage` rejects a block-compressed format outright (never
multisampled in real Vulkan); `runBlitImage` rejects a block-compressed
*destination* (no ASTC encoder exists) and an HDR ASTC *source*
(`decodeASTCBlock` is LDR-only), but decodes an LDR ASTC source through
`decodeASTCBlock` before resampling it -- this milestone's only caller of
that decoder. `textureCompressionASTC_LDR` (PhysicalDeviceInfo.cpp) now
reads `VK_TRUE`. Left open, and split off as new roadmap row E23: a
shader's own *sampling* of a block-compressed image is a wholly separate
path from the copy/blit/resolve operations above -- `CommandBuffer.cpp`'s
`materializeImageDescriptor` hands the CPU runtime
(`feme/runtime/CPU/FeMeRuntimeCPU.c`, a separate C module with no
dependency on this C++ decoder) a raw per-texel data pointer, and that
runtime has no block-compressed decode of its own (a sample safely reads
as all-zero, not real data, rather than crashing or misreading bytes).

**Update (roadmap E23, closed):** rather than porting a second ASTC
decoder into the CPU runtime, `materializeImageDescriptor`
(`CommandBuffer.cpp`) now bridges back into this C++ decoder itself: when
a bound image's format is one of the 28 ASTC LDR footprints
(`feme::cpu::isASTCLdrFormat`), it decodes every sampled mip level (via a
new file-local `decodeASTCImageForSampling` helper, one `blockPointer`
plus `feme::vulkan::decodeASTCBlock` call per block) into a per-texel
RGBA8 buffer owned by the dispatch's `MaterializedBoundResources`, and
hands the CPU runtime a descriptor pointing at *that* instead of the
image's raw compressed bytes -- reporting it as `R8G8B8A8_UNORM` (or
`_UNORM_SRGB` for a `_SRGB` format, so the runtime's existing sRGB decode
still applies at sample time) rather than an ASTC `ResourceFormat`. The
CPU runtime (`feme/runtime/CPU/FeMeRuntimeCPU.c`) needed no changes at
all: its `R8G8B8A8_UNORM`/`_UNORM_SRGB` unpack path already reads exactly
this shape of data. An HDR ASTC format is unaffected by this change and
still samples as all-zero -- `decodeASTCBlockHDR`'s float-producing
interface does not fit this UNORM8 bridge, and stays outside this row's
LDR-only scope, same as `runBlitImage`'s own HDR-source restriction (E22).

**Update (roadmap H7b, open):** `materializeImageDescriptor` widens beyond
`Texture2D`, `baseArrayLayer == 0` only: it now also accepts
`Texture2DArray`/`TextureCube`/`TextureCubeArray` views and any
`baseArrayLayer`, building a per-mip adjusted `FemeImageSubresourceLayout`
table (each entry's `Offset` shifted by `BaseArrayLayer * SlicePitch`) when
the base layer is nonzero, since `Image::mipLayouts()`'s own shared table
always describes layer 0. This reuses the addressing insight
`RenderPass.cpp`'s `resolveAttachmentView` already relies on for
render-target attachments: cube(array) is purely a view-level convention
over an ordinary 2D-array-shaped physical `Image`, never a distinct
physical layout of its own. The ASTC LDR decode bridge above stays
explicitly layer-0-only (`decodeASTCImageForSampling` has no per-layer
loop), so a nonzero base layer or multi-layer range on an ASTC-format
image now reads as all-zero the same explicit way an unsupported
dimension already did, rather than silently decoding the wrong layer.

**This widening alone does not make `imageCubeArray` honestly `VK_TRUE`.**
A real code survey while implementing it found `SPIRVResourceLowering.cpp`'s
`classifySampledImage2DHandle` and `ResourceLowering.cpp`'s
`classifyImageHandle` both still hard-restrict shader-visible sampled-image
*handle classification* -- an earlier pipeline stage than descriptor
materialization -- to SPIR-V `Dim=2D`/DXIL `Texture2D`, non-arrayed only.
No real `samplerCubeArray`-typed shader binding can reach a descriptor
today regardless of this update, since pipeline creation rejects the
handle first (gracefully, per this project's own "unsupported ops fail
pipeline creation" policy). The CPU runtime's own texel-fetch primitive
(`femeRTFetchTexel2D`, `feme/runtime/CPU/FeMeRuntimeCPU.c`) also has no
array-layer/face parameter, and no cube-face-selection (direction-vector-
to-face-plus-UV) coordinate math exists anywhere in the codebase yet.
Tracked as roadmap H7b-a; `imageCubeArray` stays `VK_FALSE` until it lands.



The first milestone that advertises `VK_QUEUE_GRAPHICS_BIT`, and therefore the
first that may not be partial. It depends on FeMeGraphicsDesign.md's G3 *and*
G4 completing, because the bit commits the driver to every core graphics
command and to the depth/stencil, blend, and multisample state a core version
requires.

- Add the graphics stage compilation path: vertex and fragment
  `CompiledStage`s, cross-stage interface validation against core reflection,
  and pipeline-creation failure for any unimplemented state combination.
- Implement `VkRenderPass`/`VkFramebuffer` and `vkCmdBeginRendering`,
  normalized into the single internal render-target binding, with subpass
  boundaries as joins.
- Implement graphics pipeline state translation, including the dynamic-state
  subset, into `FeMeGraphics`' normalized pipeline and prepared-draw
  descriptions.
- Implement vertex/index buffer binding, draw, indexed draw, and both indirect
  forms with validated arguments.
- Implement attachment clears, blits, resolves, and image copies.
- Add `VK_QUEUE_GRAPHICS_BIT` to the existing queue family, and make every
  viewport, attachment, sample-count, and vertex-input limit a checked
  contract.
- Run the graphics subset of the CTS for the advertised version, plus an
  off-screen differential against lavapipe.

Completion test: render off-screen through a `VkRenderPass` and through
dynamic rendering, with depth, stencil, blending, MRT, and multisample
resolves, and match lavapipe for every format and state combination the driver
reports.

**Status (done, scoped).** Every bullet above is implemented; what follows is
the deviation list this milestone's own capability rule requires, since a
queue advertising graphics must be truthful about what it accepts.

*Graphics stage compilation.* `feme::vulkan::compileGraphicsStage`
(lib/Vulkan/GraphicsPipeline.cpp) runs a `VkShaderModule`'s SPIR-V through
the same import/translate flow the compute path uses --
`importShaderModule`, factored out of `compileComputePipeline` -- then
`feme::graphics::CanonicalizeStagePass` and `feme::cpu::CompiledStage::
create` with `StageCompileOptions::Stage`. Two compiler-side changes were
prerequisites, both outside this ICD: a SPIR-V *graphics* builtin
(`Position`, `VertexIndex`, `FragCoord`, `FragDepth`, ...) now keeps its
`BuiltIn` decoration through `SPIRVToLLVMPatterns.cpp`'s stage-IO conversion
and is mapped onto `feme::SignatureSystemValue` by `CanonicalizeStagePass`
(`getSystemValueForBuiltIn`) -- without which no real vertex shader's
`gl_Position` write was visible to the rasterizer at all -- and a
vector-typed interface variable access is decomposed into per-component
`feme.stage.*` operations, matching DXIL's own scalar shape, because
`feme::cpu::SIMDizePass` has no widened form for a whole divergent vector
value.

*Render passes and dynamic rendering.* Both normalize into
`feme::vulkan::RenderTargetBinding` (lib/Vulkan/RenderPass.h) exactly as this
document's "Render passes and dynamic rendering" section specifies, and the
draw path cannot tell which produced it. A subpass boundary is a full join,
already satisfied by this ICD's strictly sequential execution. Dynamic
rendering is exposed as `VK_KHR_dynamic_rendering` rather than as 1.3 core,
since the advertised `apiVersion` is 1.2; `feme/utils/vk_gen_entrypoints.py`
grew a `SUPPORTED_EXTENSIONS` list for it, and an extension may only appear
there once every command it declares is implemented.

*Deviations, all failing at creation rather than at draw time* (the rule
"a draw is not permitted to be the place a state combination is discovered
to be unsupported"): subpass-local merging is not implemented, so an input
attachment still goes through memory rather than a tile-local path -- a
shader-side `subpassInput` read is now lowered (roadmap F8a closed the gap
F8's own dynamic-rendering-local-read *commands* had built atop without
closing -- see that section's own status note above), but always reads
back through ordinary attachment memory rather than genuine tile-local
storage, which this software rasterizer has no equivalent of regardless;
subpass dependencies are
validated and accepted but still collapse to the same full-join semantics this
ICD already applies at every subpass boundary; attachment formats are the
executor's own supported set (the 32-bit float family
family, `R8G8B8A8_UNORM`/`_SRGB`, `B8G8R8A8_UNORM`, `R10G10B10A2_UNORM`,
`R16G16B16A16_{
  FLOAT, UNORM, SNORM}` for color -- the Vulkan 1.2 mandatory
`COLOR_ATTACHMENT_BIT`/`_BLEND_BIT` set, roadmap C1 -- `D16_UNORM`/
`D32_FLOAT` for depth, `S8_UINT` for stencil, and `D24_UNORM_S8_UINT` as a
combined depth+stencil format, also roadmap C1: the two halves share one
word of storage, and a subpass may bind either or both); other packed
depth/stencil formats (`D32_FLOAT_S8X24_UINT`) remain rejected, a
mechanical, on-demand addition to the same shape; sample counts
are 1, 2 and 4; only the two triangle topologies rasterize;
rasterizer discard, depth clamp,
depth bias, non-fill polygon modes, `VK_CULL_MODE_FRONT_AND_BACK`, the depth
bounds test, sample shading, alpha-to-coverage/one, a partial sample mask,
dual-source blend factors, multiple viewports/scissors, layered framebuffers,
tessellation/geometry/mesh stages, and specialization constants on a
graphics stage are each rejected at pipeline (or render pass, or framebuffer)
creation. The implemented dynamic state is viewport, scissor, blend
constants, and the three stencil ones; any other `VkDynamicState` fails
creation rather than being silently treated as static.

*Narrower gaps closed in follow-up passes.* Per-instance vertex input rate
(`VK_VERTEX_INPUT_RATE_INSTANCE`) is implemented:
`feme::vulkan::translateVertexInput` (GraphicsPipeline.cpp) records each
binding's rate instead of rejecting anything but
`VK_VERTEX_INPUT_RATE_VERTEX`, `CommandBuffer.cpp`'s vertex-fetch bounds
check reaches into the instance range rather than the vertex range for such
a binding, and the executor (`Executor.cpp`) indexes a per-instance
binding's data by the invocation's instance index (`FirstInstance +`
instance) rather than its vertex index. Primitive restart
(`primitiveRestartEnable`) is also implemented, for every strip/fan
topology (`VK_PRIMITIVE_TOPOLOGY_LINE_STRIP`/`TRIANGLE_STRIP`/
`TRIANGLE_FAN`, and, since roadmap H5d's geometry-stage chaining, the two
`*_STRIP_WITH_ADJACENCY` topologies too -- `feme::graphics::
topologySupportsPrimitiveRestart` is the single source of truth
`Executor.cpp`'s own `RestartEnabled` condition consults, roadmap H5e-b)
-- a list topology combined with restart is accepted at creation (roadmap
L241: the corresponding VUID is a validation-layer-only concern, not an
ICD's to reject, and real conformant drivers accept it since the
combination invokes undefined, not forbidden, behavior absent
`VK_EXT_primitive_topology_list_restart`) and simply never restarts at
draw time, matching real Vulkan's own requirement of an unadvertised
extension for that combination: the
executor's index fetch recognizes the index type's all-1-bits value,
excludes that lane from the vertex-attribute fetch (it is not a real
vertex, and its raw index is not a valid array offset), and splits
triangle assembly into independent strip segments at each restart marker,
each starting its own front/back winding parity exactly as an unindexed
strip would. `vkCmdBlitImage`
(`ImageOps.cpp`'s `runBlitImage`) also converts between differing formats
and mirrors a region along either axis (or both) now: the same
`unpackColor`/`packClearColor` central pack table the bilinear filter
already used for its four-neighbor weighting is now used for the nearest
filter too whenever the two images' formats differ (a same-format nearest
blit keeps its raw-byte-copy fast path), and every blit region's corners
are read as signed, independently-orderable extents -- a destination
texel's fractional position within its own rectangle names the
correspondingly-interpolated position between the source rectangle's own
two corners, so a reversed source or destination corner order mirrors that
axis without a separate code path.

*A narrower gap closed in a follow-up pass.* The pipeline cache now carries
a graphics entry. The blocker this milestone originally recorded was real:
a cache key computed only after `compileGraphicsPipeline` had already run
stage compilation would buy artifact sharing but never a skipped
recompile, since nothing before compilation had yet computed the vertex
bindings/attributes or attachment formats a correct key also needs. The fix
was the refactor that blocker implied rather than glue code alone:
`translateFixedFunctionState` now runs every fixed-function translation
(vertex input, raster/viewport/depth-stencil/blend/dynamic state,
multisample checks, and attachment formats) before either stage is
compiled, since none of it reads the compiled stages at all --
`compileGraphicsPipeline` computes `computeGraphicsPipelineCacheKey`
(PipelineCache.h) from that result plus both stages' SPIR-V/entry points
and the pipeline layout's binding/push-constant shape, checks
`PipelineCache::lookupGraphics` *before* calling `compileAndValidateStages`,
and only that miss path pays for compilation, `validateStageInterfaces`,
and the push-constant/bound-range checks -- a hit reuses the artifact those
checks already passed for an identical key. `PipelineCache` gained a
second, separately-typed table (`GraphicsEntries`) alongside compute's own,
since the two pipeline kinds share no artifact type; `vkGetPipelineCacheData`
serializes both tables' keys, and a key loaded from a persisted blob is
recorded as a placeholder in both (a placeholder never satisfies a lookup
in either, so this cannot manufacture a false hit across kinds). Every
fixed-function field is hashed individually rather than as a raw struct
copy (`serializeFixedFunctionState`'s own comment explains why): an
aggregate's inter-member padding is indeterminate for a plain,
non-value-initialized local, and hashing it would make an identical
logical pipeline state hash differently from one process run to the next.

*Also deferred.* A blit still cannot blit a multisample image, but that is
not a narrower deviation -- real Vulkan itself requires
`VK_SAMPLE_COUNT_1_BIT` on both images for `vkCmdBlitImage` and provides
`vkCmdResolveImage` for the multisample case instead. No CTS run happened
in this pass: `deqp-vk` was not available in this environment, exactly as V4
recorded for its own CTS bullet -- so this milestone did not carry Vulkan
CTS coverage yet. A later pass closed that gap once a VK-GL-CTS checkout
became available -- see `feme/docs/VulkanCTSReport.md`, which also found
(and fixed) four core commands this ICD had never implemented at all
(`vkTrimCommandPool`, `vkCreateRenderPass2`'s family,
`vkCreateDescriptorUpdateTemplate`'s family, and four dynamic-state
setters), each crashing the process rather than merely rejecting. Every
crash class that report once tracked -- including the upstream MLIR SPIR-V
deserializer bug on spec-constant composites over non-spec-constant
constituents (e.g. a `mat2` spec constant's columns) -- is now closed:
`VulkanCTSReport.md` records a complete, crash-free 54-group run, and
`feme/docs/Roadmap.md` §1.9.1 owns the plan for the failures that remain.
The lavapipe
half of "match lavapipe for every format
and state combination" is closed, in a follow-up pass: this environment does
have Mesa lavapipe installed, and `feme-vulkan-graphics-smoke`
(`test/Vulkan/graphics-lavapipe-diff.test`) now runs seven scenarios --
a `VkRenderPass`, dynamic rendering, depth, stencil, blending, MRT, and a
multisample resolve, one per completion-test bullet -- against both FeMe and
lavapipe with `VK_DRIVER_FILES` restricted to one manifest at a time, and
diffs the printed texels; all seven match byte-for-byte. That generalization
also surfaced two real portability bugs invisible against this ICD alone:
dynamic rendering's entry points must be resolved through
`vkGetDeviceProcAddr` rather than linked statically (the loader has no
static trampoline for a KHR extension) and enabled by name plus
`VkPhysicalDeviceDynamicRenderingFeatures` at device creation (this ICD
accepts the calls regardless of either); and a real driver's host-visible
memory type is not reliably index 0, so it must be found through
`vkGetPhysicalDeviceMemoryProperties`. The blend scenario deliberately uses
a 0.75 source alpha rather than 0.5, since an exact half-alpha blend lands
every channel on an 8-bit unorm quantization tie (127.5) where two
independent renderers may round either way without either being wrong. Only
the seven scenarios above are covered -- not "every format and state
combination the driver reports" in full, which would need the same
treatment for every attachment format, sample count, and topology this
milestone accepts, left for whoever next needs a specific one of them to
matter. `unittests/Vulkan/DrawTest.cpp` covers the same scenarios (plus
indexed and indirect draws, dynamic scissor, and attachment clears) against
`feme::vulkan`'s own entry points, and
`test/Vulkan/graphics-loader-smoke.test` renders the original fixed scene
through the real Khronos loader.

### V7: Tessellation, geometry, and graphics completeness

Depends on G5.

- Add tessellation control/evaluation and geometry stages, their pipeline
  state, and their signature and patch-constant reflection. **Tessellation
  is done** (roadmap H4/H4a/H4b): `feme::graphics::Executor::executeDraws`
  runs the hull, patch-constant, fixed-function tessellator and domain
  stages for a `PatchList` draw and rasterizes the domain stage's output
  (H4); `CanonicalizeStage.cpp` reflects `TessellationControl`/
  `TessellationEvaluation` entry points, splitting one SPIR-V
  tessellation-control entry into FeMe's two D3D-shaped hull phases at its
  one required barrier (H4a); and `vkCreateGraphicsPipelines` accepts the
  two stage bits, translates `VkPipelineTessellationStateCreateInfo`, and
  advertises `tessellationShader`/`maxTessellation*` (H4b). Geometry
  (roadmap H5) remains open. See "Graphics pipeline state"'s own H4a/H4b
  status note and roadmap H4c/H4d for the two splitting-logic gaps a real
  CTS run found still open.
- Implement transform feedback only if it is advertised; otherwise report it
  unsupported truthfully (roadmap H21 tracks bringing this into scope).
  **Single-stream, vertex-shader-only capture is done** (roadmap H21c):
  `feme::graphics::Executor::executeDraws` writes each `Output`-direction,
  `XfbBuffer`-tagged vertex-shader output element's raw bytes to its bound
  transform-feedback buffer right after vertex invocation (gated off when a
  tessellation or geometry stage is present), `CommandBuffer.cpp`'s
  `GraphicsState::XfbCapturedBytes` tracks a real running byte count per
  bound buffer (reset at `vkCmdBeginTransformFeedbackEXT`, written back at
  `vkCmdEndTransformFeedbackEXT`), and `transformFeedback`/
  `transformFeedbackDraw` are advertised. **`primitives_generated_query`
  counting is also done** (roadmap H21d): the query type reuses the
  existing pipeline-statistics `QueryPool` infrastructure (query-list
  reuse), advertising `primitivesGeneratedQuery`
  (`primitivesGeneratedQueryWithRasterizerDiscard`/`WithNonZeroStreams`
  stay unadvertised, blocked on H21g/H21e respectively). Landing this
  counting also surfaced and fixed a pre-existing bug in `executeDraws`'s
  geometry no-op fast path (roadmap H5e-b): an empty geometry-shader
  `EntrySignature` does *not* by itself mean a geometry stage never emits
  a vertex, since SPIR-V only reflects an entry point's *used* interface
  variables -- a shader that calls `EmitVertex`/`EndPrimitive` a real,
  nonzero number of times but writes no per-vertex attribute (exactly
  `primitives_generated_query`'s own CTS geometry shaders for every input
  topology but `point_list`) reflects identically to a genuine
  `void main(void) {}` no-op. `GeometryState::MaxOutputVertices` (the
  entry point's own declared `max_vertices`) is the correct discriminator
  -- zero only when a body provably never emits -- and the fast path now
  requires both conditions before treating a draw as a no-op; a stage that
  emits without attributes still has every primitive counted (via the
  shared `RasterizePrimitives` lambda's unconditional `ClippingInvocations`
  increment) but is safely skipped before rasterization, since it has no
  meaningful clip-space position. **Real N-stream support (ABI/wrapper/
  host-replay/rasterization-stream-selection) is also done** (roadmap
  H21e): `FemeGeometryArgs::StreamCount` (a repurposed reserved scalar
  slot, no ABI version bump), `GeometryWrapper.cpp`'s `lowerGeometry
  StreamEmit`/`Cut` (per-lane constant stream, `StreamSlot` addressing),
  `GeometryStreamCollection.cpp`'s host-side replay, and `Executor.cpp`'s
  geometry-stage draw path (a real per-shader `StreamCount`, rasterizing
  from `Pipeline.getRasterState().RasterizationStream` instead of always
  stream 0, and transform-feedback capture extended to a geometry stage's
  own stream-selected output) all now genuinely support more than one
  output stream. The MLIR SPIR-V dialect's own inability to deserialize
  `OpEmitStreamVertex`/`OpEndStreamPrimitive` (once a hard blocker,
  roadmap H21l) was fixed upstream (roadmap H173(a)), and `Executor.cpp`'s
  transform-feedback capture now independently flattens and captures
  *every* stream carrying an `XfbBuffer`-tagged element, not only the
  `RasterizationStream`-selected one (roadmap H173(b)) -- so
  `geometryStreams`/`transformFeedbackRasterizationStreamSelect`/
  `primitivesGeneratedQueryWithNonZeroStreams` are now all advertised
  `VK_TRUE`, and `maxTransformFeedbackStreams` raised to 16. Real CTS
  confirms the actual simultaneous-multi-stream-capture cases
  (`dEQP-VK.transform_feedback.simple.multistreams_{1,3,6,14}`) now pass;
  a handful of other, distinct, previously-`NotSupported` gaps this same
  flip newly exposed (point-input geometry + non-zero-stream
  rasterization image mismatches, and an unrelated `Component`-decoration
  SPIR-V import gap) remain open, tracked as roadmap H173(c)/H173(d). A
  real content-mismatch gap in the byte-counter
  design's "backward dependency" scenario remains open (roadmap H21i); a
  multiview draw combined with active transform feedback also currently
  captures every view's vertices into the same running counter with no
  per-view separation, an undocumented-until-now interaction nothing in
  the CTS-dominant shape H21a scoped exercises yet.
- Add pipeline-statistics queries and any remaining occlusion-query state
  breadth not already closed by roadmap C5's exact passed-sample counting
  over ordinary draws (for example inherited-render-pass secondary-command-
  buffer coverage, if this ICD ever advertises that path), plus conditional
  rendering if advertised (roadmap H26).
- Add layered rendering, viewport/layer array indexing, and multiple viewports
  and scissors (roadmap H2 closes layered rendering/`multiview`'s own
  object-model and executor half; roadmap H3 closes multiple viewports and
  scissors, including per-primitive `ViewportArrayIndex` routing; the
  general, arbitrary-value per-primitive `RenderTargetArrayIndex`/`gl_Layer`
  case -- as opposed to H2's own automatic "view index == layer index"
  default -- remains unimplemented pending a real producer, roadmap H5).
- Complete the format matrix for the advertised graphics profile, including
  render-target, blend, depth/stencil, and multisample capability bits.
- Add secondary command buffers recorded inside a render pass.

Completion test: the CTS's tessellation, geometry, multi-viewport, and query
coverage for the advertised version, plus a lavapipe differential over the
same scenes rendered with and without the optional stages present.

### V8: Mesh shading, ray tracing, and presentation

Depends on G6, G7, and G8. These are grouped because each is an independently
advertisable capability rather than a step toward core completeness, and none
of them blocks another.

- Expose `VK_EXT_mesh_shader`: task/mesh stage compilation, bounded payload
  and mesh-output limits reported truthfully, and mesh draws through the same
  prepared-draw path.
- Expose `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, and
  `VK_KHR_ray_tracing_pipeline`: validated build inputs, shader binding table
  translation with checked strides, recursion limits enforced at pipeline
  creation, and `VK_KHR_buffer_device_address` with its own bounds model.
- Implement WSI in the order decided above: `VK_EXT_headless_surface` plus the
  full swapchain state machine first, then exactly one CI-exercisable platform
  surface.
- Add fuzzers for acceleration-structure build inputs and shader binding
  tables, per this document's own rule that every attacker-controlled parser
  ships with one.

Completion test: the CTS's mesh-shader, ray-query, ray-tracing-pipeline, and
WSI coverage for exactly the extensions advertised, with the headless surface
exercised in `lit` and the platform surface exercised wherever CI has a
display.

Video queues, external memory, and cross-driver image sharing remain out of
scope; see "Initial Non-Goals". Sparse residency left this list per roadmap
H12's own decision (§1.9.7) -- see Roadmap.md's H27.

### V9: Conformance submission readiness

Depends on V6–V8 and on [Roadmap.md](Roadmap.md) §1.9's E/F/H/J series
being closed. This milestone implements nothing new: it is the step that
turns "every capability we advertise passes its own tests" into a
submittable Vulkan 1.4 conformance result, and it exists as a milestone
because each of its parts has been discovered, the hard way, to be
someone's job rather than a by-product of the previous one.

- Run the mandatory `deqp-vk` list for `VK_API_VERSION_1_4` against a
  **stock** VK-GL-CTS checkout, with every local patch this project
  currently relies on either upstreamed or proven unnecessary (roadmap C9).
- Reconcile the three inventories with the device one last time:
  every `VkPhysicalDeviceVulkan1xFeatures` member, every limit field, and
  every advertised extension name re-derived from the registry rather than
  from this tree's own notes.
- Obtain a Khronos-assigned `VkDriverId`, and only then replace the
  deliberate `VK_DRIVER_ID_MAX_ENUM`/zero `VkConformanceVersion` this ICD
  reports today.
- Record the submission package (CTS revision, build configuration, result
  logs) alongside [VulkanCTSReport.md](VulkanCTSReport.md), which stays the
  measurement of record.

Completion test: a zero-`Fail` mandatory-list run on a stock CTS, plus
zero-`Fail` `dEQP-VK.ray_query`/`ray_tracing_pipeline` runs for the
advertised ray-tracing extension set, reproduced by the continuous job
roadmap C10/D4 owns rather than by hand.

## Testing Strategy

Each milestone has four layers:

1. Unit tests for handles, allocation callbacks, object lifetimes, descriptor
   translation, command streams, cache keys, and synchronization transitions.
2. Lit tests invoking tiny Vulkan clients with `VK_DRIVER_FILES` set to the
   build-tree manifest.
3. End-to-end compute tests comparing buffer results against a scalar reference
   and, where available, lavapipe.
4. Vulkan CTS runs filtered to the API version, queue capabilities, features,
   and extensions actually advertised.

Additional required configurations include ASan/UBSan, TSan for queue and
pipeline concurrency, 32-bit handle-layout compilation where supported,
different host SIMD widths, forced allocation failures, runs with the Khronos
validation layers enabled, and runs with a second installed ICD visible to the
loader. The SPIR-V importer fuzzer remains relevant, and new fuzzers should
target descriptor updates, pipeline cache blob parsing, and command-stream
decoding because all three consume attacker-controlled counts and offsets.

From V6 onward, three more layers apply, and each belongs to the milestone
that makes it meaningful rather than to a late sweep:

5. Off-screen rendering differentials against lavapipe over the same scene,
   for exactly the formats and state combinations advertised. Presentation is
   never required to compare two images.
6. Metamorphic checks the graphics design already enumerates, restated at the
   API level: identical results across worker counts and tile traversal
   orders, across wave sizes, and between a `VkRenderPass` and the equivalent
   dynamic-rendering sequence.
7. Fuzzers for the new attacker-controlled parsers: indirect draw arguments,
   acceleration-structure build inputs, and shader binding tables.

The first acceptance test should be deliberately small:

```text
create instance
enumerate FeMe physical device
create compute-only device and queue
allocate/map two buffers
create descriptor set and compute pipeline
record bind + dispatch
submit with a fence
wait and verify output bytes
destroy every object with allocation accounting balanced
```

## Alternatives Considered

### Fork or embed lavapipe

Replacing only lavapipe's shader backend inside Mesa would provide mature
Vulkan object and WSI machinery sooner. It would also make FeMe a Mesa backend,
require NIR/Gallium integration or invasive lavapipe changes, and prevent the
runtime from being an in-tree LLVM component. This remains useful as an
experiment or differential oracle, not the proposed architecture.

### Depend on Mesa's common Vulkan runtime

This removes substantial boilerplate, but that runtime is not a stable external
API and carries Mesa build, utility, and generated-code assumptions. Revisit
only if the standalone implementation cost proves materially larger than
expected and Mesa is willing to support an external consumer boundary.

### Implement a Vulkan layer over another driver

A layer cannot replace a physical device's shader execution backend. It can
intercept calls, but it still needs an underlying ICD and therefore does not
satisfy the goal.

### Start with graphics for application compatibility

Graphics would make the driver visible to more applications, but it introduces
a software rasterizer and broad image/WSI semantics before validating the
FeMe-specific Vulkan-to-CPU path. A compute-only queue is a valid and sharply
testable first device.

### Expose a separate graphics queue family

A second family advertising `VK_QUEUE_GRAPHICS_BIT` alone would let graphics
land without touching the compute family's advertised capabilities. It would
also describe hardware that does not exist: one worker pool, one scheduler, no
independent engine. Applications make real scheduling decisions from family
counts and flags, so an invented family is an untruthful limit in the same
sense as an aspirational `maxComputeSharedMemorySize`. Graphics therefore adds
the bit to the existing universal family.

### Implement dynamic rendering only, and emulate `VkRenderPass` on top

Tempting, because `VkRenderPass` is the more complex object and dynamic
rendering is the direction the ecosystem moved. Rejected as a *stated*
architecture: `VkRenderPass` is core in every version this driver can
advertise, so it must work regardless, and its subpass dependency graph
carries information dynamic rendering does not express. Both are instead
normalized into one internal render-target binding, which is the same
"normalize at the edge, implement once" pattern the descriptor model uses.

### Implement a platform surface before a headless one

A real surface would demo better. It also makes the first swapchain
implementation depend on a display server that CI may not have, and mixes
presentation bugs with swapchain state-machine bugs. `VK_EXT_headless_surface`
exercises the entire state machine — acquire, present, out-of-date,
retirement — under `lit`, so the platform surface that follows only has to add
a blit.

## Open Questions

1. Should `CompiledKernel` be a CPU-target API independent of JIT/AOT, or should
   the ICD own a thinner wrapper around a generalized `JITEngine`? Either way it
   must own its `feme::Context`.
2. Should SPIR-V import be fixed by completing MLIR's structurized
   deserialization, or by adding an unstructured SPIR-V-to-LLVM path that reuses
   `feme::cpu::PreparePass`'s structurizer as the DXIL path already does? This
   is the highest-risk open question and V0.5 exists to answer it.
3. Answered by roadmap R26 (see below): `feme::cpu::SPIRVResourceLoweringPass`
   stays a separate, SPIR-V-specific pass rather than reusing
   `BoundResourceNormalizationPass` by first raising `SPV_EXT_descriptor_heap`.
4. Which Vulkan core version is the smallest practical target for the loader,
   ecosystem, and CTS in use when implementation begins?
5. Should queue submissions execute synchronously for V1 simplicity, or should
   the dedicated queue executor be present from the first dispatch?
6. What host CPU feature policy makes the physical-device and pipeline-cache
   identities stable across heterogeneous cores and process migration, and which
   single wave size should be pinned as the device `subgroupSize`?
7. Answered by roadmap R26 (see below): yes, the existing `BoundResourceRange`/
   `ResourceInfo` metadata already carries a Vulkan descriptor array as a
   contiguous heap range without losing set/binding identity, with no
   Vulkan-specific reflection record needed before `ResourceLoweringPass`.
8. Which robust-buffer-access guarantees can the current scalar runtime helpers
   prove for vector, atomic, and partially out-of-range accesses?
9. How large is the divergent-groupshared change in `feme::cpu`, and does it
   belong to the CPU target's own roadmap rather than the Vulkan milestones?
10. Can a registered `VkDriverId` and vendor ID be obtained, and what should the
    driver report until one exists?
11. Which core version's graphics profile does V6 target, and does the answer to
    question 4 survive the graphics limits it makes contractual?
12. Should subpass boundaries stay full joins, or does the tile scheduler
    FeMeGraphicsDesign.md describes make tile-local subpass merging cheap
    enough to be the initial semantics rather than a later optimization?
13. Which platform surface does this tree's CI make exercisable — xcb,
    Wayland, or neither — and does that answer change if presentation is only
    ever tested through `VK_EXT_headless_surface`?

Question 2 is answered first, by prototype, because it gates every later
milestone. Question 1 is answered next with a resource-free prototype
followed by one storage-buffer shader (questions 3 and 7 no longer need that
prototype to answer, since R26 settled both against the CPU-execution-track
implementation directly). Those exercise the
architectural boundary without prematurely committing to images, graphics, or
WSI. Questions 11–13 are not answered until V5 is close, because answering
them earlier commits to a graphics profile before there is a rasterizer to
measure it against.

Answered during this design and recorded here so they are not reopened:
The Vulkan SDK would be FeMe's first optional external dependency, and that
cost is accepted; Mesa's common Vulkan runtime is not a link-time
dependency; graphics adds `VK_QUEUE_GRAPHICS_BIT` to the existing queue family
rather than a second family; `VkRenderPass` and dynamic rendering are both
implemented, normalized into one internal render-target binding; and WSI
starts headless. Roadmap R26 answered questions 3 and 7 above: the SPIR-V
binding-to-heap normalization is a separate pass
(`feme::cpu::SPIRVResourceLoweringPass`), not a reuse of
`BoundResourceNormalizationPass` over a raised `SPV_EXT_descriptor_heap`, and
the existing `BoundResourceRange`/`ResourceInfo` metadata already carries an
arrayed binding as a contiguous heap range without a Vulkan-specific
reflection record.