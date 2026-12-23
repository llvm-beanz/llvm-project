//===- WarpShaderCompilerABI.h - Owned compiler bridge ------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPSHADERCOMPILERABI_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPSHADERCOMPILERABI_H

#include <cmath>
#include <cstdint>

inline constexpr std::uint32_t FeMeWarpCompilerBridgeVersion = 47;
constexpr std::uint32_t FeMeWarpDispatchCooperativeExecution = 1;
/// Workgroups may run concurrently and in any order. Every callback must be
/// thread-safe, and execution-state and access failures may be observed after
/// other groups have started.
constexpr std::uint32_t FeMeWarpDispatchConcurrentGroups = 2;
/// For an in-bounds data access (Flags zero), ValidateBufferAccess's result
/// depends only on the binding, not on the offset. The runtime may then
/// validate each binding's whole extent once per dispatch instead of every
/// access, polling ValidateExecutionState (when set) for the rest.
constexpr std::uint32_t FeMeWarpDispatchBindingScopedBufferValidation = 4;
/// Pipeline creation flag: inline ray queries of shaders below SM 6.9 honor
/// opacity micromaps (D3D12 pipeline-state and state-object
/// RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS).
constexpr std::uint32_t FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps = 0x2;
constexpr std::uint32_t FeMeWarpPipelineKnownFlags =
    FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps;
constexpr std::uint32_t FeMeWarpDispatchKnownFlags =
    FeMeWarpDispatchCooperativeExecution | FeMeWarpDispatchConcurrentGroups |
    FeMeWarpDispatchBindingScopedBufferValidation;
inline constexpr std::uint32_t FeMeWarpMaxImageMipLevels = 15;
/// D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, 3), without SDK headers.
inline constexpr std::uint32_t FeMeWarpDefaultComponentMapping = 0x1688;

constexpr bool FeMeWarpValidComponentMapping(std::uint32_t Mapping) {
  if (!(Mapping & 0x1000) || (Mapping & ~0x1fffu))
    return false;
  for (unsigned I = 0; I != 4; ++I)
    if (((Mapping >> (I * 3)) & 7) > 5)
      return false;
  return true;
}

#if defined(FEME_WARP_COMPILER_STATIC)
#define FEME_WARP_COMPILER_API
#elif defined(FEME_WARP_COMPILER_EXPORTS)
#define FEME_WARP_COMPILER_API __declspec(dllexport)
#else
#define FEME_WARP_COMPILER_API __declspec(dllimport)
#endif

/// Borrowed callbacks must outlive all derived shader/pipeline/workspace refs.
/// Opting in pre-admits per-pipeline groupshared workspace. Concurrent uses of
/// that pipeline serialize group invocation; validation callbacks must not
/// recursively dispatch the same pipeline.
struct FeMeWarpMemoryCallbacks {
  std::uint32_t Size = sizeof(FeMeWarpMemoryCallbacks);
  void *Context = nullptr;
  std::int32_t (*Reserve)(void *Context, std::uint64_t Bytes,
                          void **Lease) = nullptr;
  void (*Release)(void *Context, void *Lease) = nullptr;
};

/// POD boundary between the standalone DDI prototype and the shared compiler.
/// The compiler owns and releases its opaque CompiledStage, including its JIT.
struct FeMeWarpCompiledShaderInfo {
  std::uint32_t Size = sizeof(FeMeWarpCompiledShaderInfo);
  std::uint32_t BridgeVersion = FeMeWarpCompilerBridgeVersion;
  std::uint32_t ArtifactVersion = 0;
  std::uint32_t Stage = 0;
  std::uint32_t WaveSize = 0;
  std::uint32_t HasNativeEntry = 0;
  /// Logical compute dimensions, without SIMD padding; zero for other stages.
  std::uint32_t GroupSize[3] = {};
  /// Optional input-only callbacks for retained compiler storage admission.
  const FeMeWarpMemoryCallbacks *Memory = nullptr;
  /// Input-only hull phase selector: 0 the control-point phase, 1 the
  /// patch-constant function. For a DXIL library (experimental ray tracing)
  /// the ray-tracing export ordinal, in module order. Must be zero for other
  /// stages; reset on output.
  std::uint32_t Phase = 0;
  /// Output for DXIL libraries: the number of ray-tracing shader exports and
  /// the selected export's NUL-terminated unmangled name.
  std::uint32_t ExportCount = 0;
  char ExportName[256] = {};
};

/// Owned shader requirements, enumerated without borrowing compiler storage.
struct FeMeWarpBindingRequirement {
  std::uint32_t Size = sizeof(FeMeWarpBindingRequirement);
  std::uint32_t Namespace = 0;
  std::uint32_t Space = 0;
  std::uint32_t Register = 0;
  /// UINT32_MAX for an unbounded range; 0 for an SM 6.6 heap-direct-indexing
  /// requirement (ResourceDescriptorHeap/SamplerDescriptorHeap), which names no
  /// register range.
  std::uint32_t Count = 0;
  /// Physical heap: 0 buffer, 1 image, 2 sampler.
  std::uint32_t Class = 0;
  /// Buffer view kind: 0 raw/CBV, 1 structured, 2 typed, 3 ray tracing
  /// acceleration structure (an SRV bound as one 8-byte structured element
  /// holding its GPU address); otherwise UINT32_MAX.
  std::uint32_t Kind = UINT32_MAX;
  std::uint32_t StructuredStride = 0;
  /// Original DXIL texture resource kind; zero for other resources.
  std::uint32_t ImageKind = 0;
  /// Shader sampler mode: 0 ordinary, 1 comparison; UINT32_MAX otherwise.
  std::uint32_t SamplerMode = UINT32_MAX;
  /// Typed components: 0 unspecified, 1 float/normalized, 2 uint, 3 sint.
  std::uint32_t ComponentType = 0;
};

/// Borrowed normalized root records. Kind uses serialized root kinds:
/// 0 table, 1 constants, 2 CBV, 3 SRV, 4 UAV. Namespace is 1/2/3/4.
struct FeMeWarpRootBinding {
  std::uint32_t Size = sizeof(FeMeWarpRootBinding);
  std::uint32_t Namespace = 0;
  std::uint32_t Space = 0;
  std::uint32_t Register = 0;
  std::uint32_t Count = 0;
  std::uint32_t Kind = 0;
  std::uint32_t Visibility = 0;
};

struct FeMeWarpRootStaticSampler {
  std::uint32_t Size = sizeof(FeMeWarpRootStaticSampler);
  std::uint32_t Space = 0;
  std::uint32_t Register = 0;
  std::uint32_t Filter = 0;
  std::uint32_t Visibility = 0;
};

/// Projects an already validated root owner without constructing containers.
/// Readers must be allocation-free, return S_OK for every declared record and
/// keep all input records unchanged through validation. Other results propagate
/// as failures; S_FALSE within a declared count is invalid input, not EOF.
struct FeMeWarpRootSignatureView {
  std::uint32_t Size = sizeof(FeMeWarpRootSignatureView);
  std::uint32_t Flags = 0;
  std::uint32_t BindingCount = 0;
  std::uint32_t StaticSamplerCount = 0;
  const void *Context = nullptr;
  std::int32_t (*GetBinding)(const void *, std::uint32_t,
                             FeMeWarpRootBinding *) = nullptr;
  std::int32_t (*GetStaticSampler)(const void *, std::uint32_t,
                                   FeMeWarpRootStaticSampler *) = nullptr;
};

/// Actual dense extent of one unbounded shader declaration, not a heap size
/// inferred from individual bindings. Class 0/1/2 selects buffer/image/sampler;
/// Namespace 1/2/3/4 selects SRV/UAV/CBV/sampler. Zero Count is an empty range.
struct FeMeWarpRuntimeBindingExtent {
  std::uint32_t Size = sizeof(FeMeWarpRuntimeBindingExtent);
  std::uint32_t Class = 0;
  std::uint32_t Namespace = 0;
  std::uint32_t Space = 0;
  std::uint32_t Register = 0;
  std::uint32_t Count = 0;
};

/// Normalized vertex-only pipeline with no attachment or fragment stage.
struct FeMeWarpVertexPipelineDesc {
  std::uint32_t Size = sizeof(FeMeWarpVertexPipelineDesc);
  std::uint32_t Topology = 2; // Point, line, triangle lists.
  std::uint32_t Cull = 0;     // None, front, back.
  std::uint32_t FrontCounterClockwise = 0;
  std::uint32_t Wireframe = 0;
  std::uint32_t DepthClamp = 0;
  std::uint32_t SampleMask = 0xffffffffu;
  /// Line and wireframe rasterization: 0 aliased, 1 alpha-antialiased,
  /// 2 wide and 3 narrow quadrilateral.
  std::uint32_t LineMode = 0;
  /// Render-target sample count: 1, 2, 4, 8 or 16. CenterPattern places
  /// every sample at the pixel center (D3D12_CENTER_MULTISAMPLE_PATTERN).
  /// A nonzero ForcedSampleCount rasterizes at that many samples
  /// independently of the targets, ignoring SampleMask.
  std::uint32_t SampleCount = 1;
  std::uint32_t CenterPattern = 0;
  std::uint32_t ForcedSampleCount = 0;
  /// Conservative rasterization (D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON).
  std::uint32_t Conservative = 0;
};

/// One D3D12 DDI input-layout element. InputRegister names the vertex shader
/// input register the runtime matched by semantic; AlignedByteOffset is
/// already resolved (no D3D12_APPEND_ALIGNED_ELEMENT); Format is a DXGI
/// format.
struct FeMeWarpInputElement {
  std::uint32_t InputRegister = 0;
  std::uint32_t Format = 0;
  std::uint32_t InputSlot = 0;
  std::uint32_t AlignedByteOffset = 0;
  std::uint32_t PerInstance = 0;
  std::uint32_t InstanceDataStepRate = 0;
};

inline constexpr std::uint32_t FeMeWarpMaxInputElements = 32;
inline constexpr std::uint32_t FeMeWarpMaxVertexBuffers = 32;

/// One stencil face; operations and the function are D3D12 enum values.
struct FeMeWarpStencilFace {
  std::uint32_t FailOp = 1;
  std::uint32_t DepthFailOp = 1;
  std::uint32_t PassOp = 1;
  std::uint32_t Func = 8;
};

inline constexpr std::uint32_t FeMeWarpMaxRenderTargets = 8;

/// One render target's output-merger state. Blends, operations and the logic
/// operation are D3D12 enum values; WriteMask holds D3D12 color write bits.
struct FeMeWarpRenderTargetBlend {
  std::uint32_t BlendEnable = 0;
  std::uint32_t SrcBlend = 2;
  std::uint32_t DestBlend = 1;
  std::uint32_t BlendOp = 1;
  std::uint32_t SrcBlendAlpha = 2;
  std::uint32_t DestBlendAlpha = 1;
  std::uint32_t BlendOpAlpha = 1;
  std::uint32_t LogicOpEnable = 0;
  std::uint32_t LogicOp = 4;
  std::uint32_t WriteMask = 0xf;
};

/// Vertex plus optional geometry and pixel pipeline writing up to eight render
/// targets, an optional depth-stencil target and optional stream output.
/// Raster.Topology is ignored: draws supply the D3D primitive topology. A zero
/// RenderTargetFormats entry or DepthStencilFormat binds no such target; a
/// pipeline without a pixel shader must write depth or stencil only, or stream
/// output. Blend holds one resolved entry per target. DepthFunc is a D3D12
/// comparison function; the bias fields follow D3D12_RASTERIZER_DESC2. The
/// Stencil masks apply to front faces and the BackStencil masks to back
/// faces.
struct FeMeWarpGraphicsPipelineDesc {
  std::uint32_t Size = sizeof(FeMeWarpGraphicsPipelineDesc);
  FeMeWarpVertexPipelineDesc Raster;
  std::uint32_t RenderTargetFormats[FeMeWarpMaxRenderTargets] = {};
  FeMeWarpRenderTargetBlend Blend[FeMeWarpMaxRenderTargets];
  std::uint32_t AlphaToCoverage = 0;
  std::uint32_t StripCut = 0; // D3D12_INDEX_BUFFER_STRIP_CUT_VALUE.
  std::uint32_t ElementCount = 0;
  const FeMeWarpInputElement *Elements = nullptr;
  std::uint32_t DepthStencilFormat = 0;
  std::uint32_t DepthEnable = 0;
  std::uint32_t DepthWrite = 0;
  std::uint32_t DepthFunc = 2;
  std::uint32_t StencilEnable = 0;
  std::uint32_t StencilReadMask = 0xff;
  std::uint32_t StencilWriteMask = 0xff;
  FeMeWarpStencilFace FrontFace;
  FeMeWarpStencilFace BackFace;
  float DepthBias = 0.0f;
  float DepthBiasClamp = 0.0f;
  float SlopeScaledDepthBias = 0.0f;
  /// Optional borrowed geometry shader, retained by the pipeline.
  void *GeometryShader = nullptr;
  /// Optional borrowed hull shader phases (control-point phase and
  /// patch-constant function, compiled with Phase 0 and 1) and domain
  /// shader, retained by the pipeline. All three or none; with them, draws
  /// use a D3D_PRIMITIVE_TOPOLOGY_*_CONTROL_POINT_PATCHLIST topology.
  void *HullShader = nullptr;
  void *HullPatchConstantShader = nullptr;
  void *DomainShader = nullptr;
  /// Stream output from the last pre-rasterization stage. RasterizedStream
  /// is D3D12's, with FeMeWarpNoRasterizedStream rasterizing nothing.
  std::uint32_t StreamOutputEntryCount = 0;
  const struct FeMeWarpStreamOutputEntry *StreamOutputEntries = nullptr;
  std::uint32_t StreamOutputStrides[4] = {};
  std::uint32_t RasterizedStream = 0;
  /// With a depth-stencil target, samples whose stored depth lies outside
  /// the draw's DepthBounds write neither color nor depth, like stock WARP.
  std::uint32_t DepthBoundsTestEnable = 0;
  /// View instancing: a nonzero count of at most four replays each draw once
  /// per view, with SV_ViewID set to the view and that view's viewport and
  /// render-target array index offsets (D3D12_VIEW_INSTANCE_LOCATION order)
  /// added to the indices the pre-raster stages write. With
  /// ViewInstanceMasking, views whose FeMeWarpDrawDesc::ViewInstanceMask bit
  /// is clear are skipped.
  std::uint32_t ViewInstanceCount = 0;
  std::uint32_t ViewInstanceLocations[4][2] = {};
  std::uint32_t ViewInstanceMasking = 0;
  /// Optional borrowed mesh shader and amplification shader, retained by the
  /// pipeline. A mesh pipeline passes no vertex shader, input layout,
  /// geometry, hull, domain or stream output; the amplification shader
  /// needs a mesh shader.
  void *MeshShader = nullptr;
  void *AmplificationShader = nullptr;
  std::uint32_t BackStencilReadMask = 0xff;
  std::uint32_t BackStencilWriteMask = 0xff;
  /// FeMeWarpPipeline* bits.
  std::uint32_t Flags = 0;
};

/// One stream-output declaration entry, writing ComponentCount dwords of
/// output register Register from component StartComponent, as the DDI
/// declares it. Register FeMeWarpStreamOutputGap is a gap of ComponentCount
/// dwords. SystemValue is the D3D10_SB_NAME the output signature gives that
/// register (0 for an ordinary varying, which is matched by its packed
/// register); a system value is matched by name instead, with
/// SystemValueRow selecting among the registers that carry it.
/// SystemValue FeMeWarpStreamOutputSystemValueUnknown (declarations without
/// an output signature, as in generic programs) matches an ordinary varying
/// by register, and otherwise the n-th such unmatched register of the
/// stream names the n-th system-value row of its outputs.
struct FeMeWarpStreamOutputEntry {
  std::uint32_t Stream = 0;
  std::uint32_t OutputSlot = 0;
  std::uint32_t Register = 0;
  std::uint32_t StartComponent = 0;
  std::uint32_t ComponentCount = 0;
  std::uint32_t SystemValue = 0;
  std::uint32_t SystemValueRow = 0;
};

inline constexpr std::uint32_t FeMeWarpMaxStreamOutputEntries = 512;
inline constexpr std::uint32_t FeMeWarpStreamOutputGap = 0xffffffffu;
inline constexpr std::uint32_t FeMeWarpStreamOutputSystemValueUnknown =
    0xffffffffu;
inline constexpr std::uint32_t FeMeWarpNoRasterizedStream = 0xffffffffu;

/// One borrowed stream-output target. FilledSize is the BufferFilledSize
/// counter: the draw starts writing at that offset and stores the new one.
struct FeMeWarpStreamOutputTarget {
  void *Data = nullptr;
  std::uint64_t SizeInBytes = 0;
  std::uint32_t *FilledSize = nullptr;
};

/// Per-stream counters a draw adds its stream-output primitives into.
struct FeMeWarpStreamOutputStatistics {
  std::uint64_t PrimitivesWritten = 0;
  std::uint64_t PrimitivesStorageNeeded = 0;
};

/// Graphics query counters a draw adds into: the pipeline statistics in
/// D3D12_QUERY_DATA_PIPELINE_STATISTICS order without CSInvocations, then
/// the samples that passed every per-sample test, for occlusion queries.
struct FeMeWarpGraphicsStatistics {
  std::uint64_t IAVertices = 0;
  std::uint64_t IAPrimitives = 0;
  std::uint64_t VSInvocations = 0;
  std::uint64_t GSInvocations = 0;
  std::uint64_t GSPrimitives = 0;
  std::uint64_t CInvocations = 0;
  std::uint64_t CPrimitives = 0;
  std::uint64_t PSInvocations = 0;
  std::uint64_t HSInvocations = 0;
  std::uint64_t DSInvocations = 0;
  std::uint64_t PassedSamples = 0;
  /// D3D12_QUERY_DATA_PIPELINE_STATISTICS1's mesh fields.
  std::uint64_t ASInvocations = 0;
  std::uint64_t MSInvocations = 0;
  std::uint64_t MSPrimitives = 0;
};

/// Borrowed vertex buffer storage, already clipped to the bound view size.
struct FeMeWarpVertexBufferView {
  const void *Data = nullptr;
  std::uint64_t SizeInBytes = 0;
  std::uint32_t Stride = 0;
};

/// One borrowed, tightly pitched render-target subresource.
struct FeMeWarpRenderTargetView {
  void *Data = nullptr;
  std::uint64_t SizeInBytes = 0;
  std::uint32_t Format = 0;
  std::uint32_t Width = 0;
  std::uint32_t Height = 0;
  std::uint32_t RowPitch = 0;
  /// Consecutive array slices of RowPitch * Height bytes each.
  std::uint32_t ArraySize = 1;
  /// Samples interleave within each texel; RowPitch covers all of them.
  std::uint32_t SampleCount = 1;
};

inline constexpr std::uint32_t FeMeWarpMaxSamplePositions = 16;

inline constexpr std::uint32_t FeMeWarpMaxViewports = 16;

/// One conventional draw into borrowed render target subresources and/or a
/// borrowed depth-stencil subresource. Depth-stencil texels use the pipeline
/// format's interleaved layout: D24S8 keeps stencil in the high byte and
/// D32S8X24 keeps it in the low byte of the second word.
/// DepthStencilReadOnly holds D3D12 DSV read-only flags (1 depth,
/// 2 stencil).
/// Topology is a D3D_PRIMITIVE_TOPOLOGY. Each scissor is left, top, right,
/// bottom and each viewport TopLeftX, TopLeftY, Width, Height, MinDepth,
/// MaxDepth; SV_ViewportArrayIndex selects among the first ViewportCount
/// and ScissorCount entries. Without render targets or a depth-stencil
/// target, the draw still runs its pixel shader for its UAV writes.
struct FeMeWarpDrawDesc {
  std::uint32_t Size = sizeof(FeMeWarpDrawDesc);
  std::uint32_t Version = FeMeWarpCompilerBridgeVersion;
  std::uint32_t Topology = 0;
  std::uint32_t VertexBufferCount = 0;
  const FeMeWarpVertexBufferView *VertexBuffers = nullptr;
  const void *IndexData = nullptr;
  std::uint64_t IndexSizeInBytes = 0;
  std::uint32_t IndexFormat = 0;
  std::uint32_t ViewportCount = 0;
  float Viewports[FeMeWarpMaxViewports][6] = {};
  std::uint32_t ScissorCount = 0;
  std::int32_t Scissors[FeMeWarpMaxViewports][4] = {};
  /// Null Data leaves that target unwritten.
  FeMeWarpRenderTargetView RenderTargets[FeMeWarpMaxRenderTargets] = {};
  float BlendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  std::uint32_t Indexed = 0;
  std::uint32_t CountPerInstance = 0;
  std::uint32_t InstanceCount = 0;
  std::uint32_t StartVertexOrIndex = 0;
  std::int32_t BaseVertex = 0;
  std::uint32_t StartInstance = 0;
  /// Optional borrowed per-stage bindings shaped like a compute dispatch.
  /// GroupCount is ignored; ExecutionFlags must be zero and the descriptor
  /// callback null. Execution state is polled before and after the draw.
  const struct FeMeWarpDispatchDesc *VertexBindings = nullptr;
  const struct FeMeWarpDispatchDesc *PixelBindings = nullptr;
  const struct FeMeWarpDispatchDesc *GeometryBindings = nullptr;
  /// The hull shader's two phases share HULL visibility but each has its
  /// own resource layout.
  const struct FeMeWarpDispatchDesc *HullBindings = nullptr;
  const struct FeMeWarpDispatchDesc *HullPatchConstantBindings = nullptr;
  const struct FeMeWarpDispatchDesc *DomainBindings = nullptr;
  /// Stream-output targets of a pipeline with a stream-output declaration,
  /// and optional per-stream counters (four entries) added into.
  FeMeWarpStreamOutputTarget StreamOutputTargets[4] = {};
  FeMeWarpStreamOutputStatistics *StreamOutputStatistics = nullptr;
  void *DepthStencil = nullptr;
  std::uint64_t DepthStencilSizeInBytes = 0;
  std::uint32_t DepthStencilFormat = 0;
  std::uint32_t DepthStencilWidth = 0;
  std::uint32_t DepthStencilHeight = 0;
  std::uint32_t DepthStencilRowPitch = 0;
  std::uint32_t DepthStencilReadOnly = 0;
  std::uint32_t StencilRef = 0;
  std::uint32_t DepthStencilSampleCount = 1;
  /// Programmable sample positions (SetSamplePositions): zero keeps the
  /// pipeline's pattern. Otherwise SamplePositionPixels is 1 or 4, and
  /// pixel (x & 1) + (y & 1) * 2 of a four-pixel grid uses entries
  /// [Pixel * SamplePositionCount, +SamplePositionCount). Positions are
  /// signed 1/16-pixel offsets from the pixel center, x then y.
  std::uint32_t SamplePositionCount = 0;
  std::uint32_t SamplePositionPixels = 0;
  std::int8_t SamplePositions[4 * FeMeWarpMaxSamplePositions][2] = {};
  /// Optional counters the draw adds its query statistics into.
  FeMeWarpGraphicsStatistics *Statistics = nullptr;
  /// OMSetDepthBounds' minimum and maximum, unvalidated.
  float DepthBounds[2] = {0.0f, 1.0f};
  /// The queue's SetViewInstanceMask value for masking pipelines.
  std::uint32_t ViewInstanceMask = 0;
  /// The list's RSSetShadingRate base rate (D3D12_SHADING_RATE).
  std::uint32_t ShadingRate = 0;
  /// A mesh pipeline's DispatchMesh thread-group counts, dispatching the
  /// amplification shader when the pipeline has one and the mesh shader
  /// otherwise; the vertex, index and topology fields are ignored. Any zero
  /// count draws nothing.
  std::uint32_t MeshGroupCount[3] = {};
  const struct FeMeWarpDispatchDesc *MeshBindings = nullptr;
  const struct FeMeWarpDispatchDesc *AmplificationBindings = nullptr;
  /// StencilRef is the front faces' reference and BackStencilRef the back
  /// faces'.
  std::uint32_t BackStencilRef = 0;
  /// A nonzero OverrideDepthBias replaces the pipeline's bias with
  /// DepthBias (constant, clamp and slope-scaled, as RSSetDepthBias takes
  /// them). A StripCut other than FeMeWarpPipelineStripCut replaces the
  /// pipeline's D3D12_INDEX_BUFFER_STRIP_CUT_VALUE.
  std::uint32_t OverrideDepthBias = 0;
  float DepthBias[3] = {};
  std::uint32_t StripCut = 0xffffffffu;
};

inline constexpr std::uint32_t FeMeWarpPipelineStripCut = 0xffffffffu;
/// Live tile residency of a reserved resource view, read only by shader
/// accesses that return a residency status. Null Tiles means the view is not
/// reserved and every access is fully mapped. A tile is mapped when the
/// pointer-sized value at Tiles + Tile * TileStride is non-null. Images index
/// Subresources by (FirstLayer + Layer) * MipStride + FirstMip + Level; each
/// entry holds a uint64 first tile at offset 0 and uint32 tile counts across
/// X and Y at offsets 8 and 12. Tile extents are in view texels. Buffers use
/// tile (FirstByte >> 16) + (Offset >> 16). Both arrays must outlive dispatch.
struct FeMeWarpTileResidency {
  const void *Tiles = nullptr;
  const void *Subresources = nullptr;
  std::uint64_t TileCount = 0;
  std::uint64_t FirstByte = 0;
  std::uint32_t TileStride = 0;
  std::uint32_t SubresourceStride = 0;
  std::uint32_t SubresourceCount = 0;
  std::uint32_t MipStride = 0;
  std::uint32_t FirstMip = 0;
  std::uint32_t FirstLayer = 0;
  std::uint32_t TileWidth = 0;
  std::uint32_t TileHeight = 0;
  std::uint32_t TileDepth = 0;
};

/// Borrowed buffer storage; namespaces 1/2/3 are SRV/UAV/CBV.
/// Kind 0 is raw, kind 1 is structured and kind 2 is typed.
/// Storage must outlive dispatch. Format is a DXGI format for typed buffers,
/// not a FeMe runtime format, and must be zero for other kinds.
/// Register identifies an individual descriptor, including array elements.
/// Counter storage is an optional aligned four-byte extent for structured UAVs.
/// Non-default D3D component mappings are supported only for typed SRVs.
struct FeMeWarpBufferBinding {
  void *Data = nullptr;
  std::uint64_t SizeInBytes = 0;
  std::uint32_t Space = 0;
  std::uint32_t Register = 0;
  std::uint32_t Namespace = 2;
  std::uint32_t Kind = 0;
  std::uint32_t Stride = 0;
  std::uint32_t Format = 0;
  void *CounterData = nullptr;
  std::uint64_t CounterSizeInBytes = 0;
  std::uint32_t Shader4ComponentMapping = FeMeWarpDefaultComponentMapping;
  FeMeWarpTileResidency Residency{};
  /// See FeMeWarpDescriptorHeapSpace.
  bool DescriptorHeapEntry = false;
  /// Explicit padding, so descriptor copies carry no indeterminate bytes.
  std::uint8_t Reserved[7] = {};
};

/// Values match the corresponding D3D12 SRV dimensions without SDK types.
enum class FeMeWarpImageDimension : std::uint32_t {
  Texture1D = 2,
  Texture1DArray = 3,
  Texture2D = 4,
  Texture2DArray = 5,
  Texture2DMS = 6,
  Texture2DMSArray = 7,
  Texture3D = 8,
  TextureCube = 9,
  TextureCubeArray = 10,
};

/// Checked byte geometry within the image binding's borrowed storage.
struct FeMeWarpImageMipLayout {
  std::uint64_t Offset = 0;
  std::uint64_t RowPitch = 0;
  std::uint64_t SlicePitch = 0;
};

/// Borrowed single-plane image view, dense by mip level.
/// Namespace 1/2 is SRV/UAV; Format and mapping use Direct3D values.
/// Register identifies an individual array descriptor. Storage and layouts
/// must outlive dispatch. Null images have zero extents/mips and no layouts.
/// Multisample SRVs have one mip and tightly interleaved samples per texel.
struct FeMeWarpImageBinding {
  void *Data = nullptr;
  std::uint64_t SizeInBytes = 0;
  std::uint32_t Space = 0;
  std::uint32_t Register = 0;
  std::uint32_t Namespace = 1;
  FeMeWarpImageDimension Dimension = FeMeWarpImageDimension::Texture2D;
  std::uint32_t Format = 0;
  std::uint32_t Width = 0;
  std::uint32_t Height = 0;
  std::uint32_t Depth = 0;
  std::uint32_t MipLevels = 0;
  std::uint32_t ArrayLayers = 1;
  std::uint32_t PlaneCount = 1;
  std::uint32_t SampleCount = 1;
  std::uint32_t MipLayoutCount = 0;
  const FeMeWarpImageMipLayout *MipLayouts = nullptr;
  std::uint32_t Shader4ComponentMapping = FeMeWarpDefaultComponentMapping;
  std::uint32_t FirstDepthSlice = 0;
  /// A multisampled resource created with D3D12_CENTER_MULTISAMPLE_PATTERN.
  bool CenterSamples = false;
  /// The SRV's ResourceMinLODClamp: sampling never selects a more detailed
  /// mip. Zero leaves sampling unclamped.
  float MinLODClamp = 0;
  FeMeWarpTileResidency Residency{};
  /// See FeMeWarpDescriptorHeapSpace.
  bool DescriptorHeapEntry = false;
  /// Explicit padding, so descriptor copies carry no indeterminate bytes.
  std::uint8_t Reserved[7] = {};
};

/// Direct3D sampler state without SDK types, identified by space/register.
/// Filter, addressing and comparison values use their D3D12 encodings.
struct FeMeWarpSamplerBinding {
  std::uint32_t Space = 0;
  std::uint32_t Register = 0;
  std::uint32_t Filter = 0;
  std::uint32_t AddressU = 1;
  std::uint32_t AddressV = 1;
  std::uint32_t AddressW = 1;
  float MipLODBias = 0;
  std::uint32_t MaxAnisotropy = 1;
  std::uint32_t ComparisonFunc = 8;
  float BorderColor[4] = {};
  float MinLOD = 0;
  float MaxLOD = 3.402823466e38f;
  /// FeMeWarpSamplerFlags.
  std::uint32_t Flags = 0;
  /// The border color when Flags has FeMeWarpSamplerUintBorderColor;
  /// BorderColor is then unused.
  std::uint32_t UintBorderColor[4] = {};
  /// See FeMeWarpDescriptorHeapSpace.
  bool DescriptorHeapEntry = false;
  /// Explicit padding, so descriptor copies carry no indeterminate bytes.
  std::uint8_t Reserved[7] = {};
};

/// The D3D12_SAMPLER_FLAGS encodings.
enum FeMeWarpSamplerFlags : std::uint32_t {
  FeMeWarpSamplerUintBorderColor = 1,
  FeMeWarpSamplerNonNormalizedCoordinates = 2,
};

/// Validate canonical sampler state shared by the native DDI and private
/// bridge.
inline bool FeMeWarpValidSampler(const FeMeWarpSamplerBinding &Sampler) {
  if ((Sampler.Filter & ~0x1d5u) ||
      ((Sampler.Filter & 0x40) && (Sampler.Filter & 0x14) != 0x14) ||
      Sampler.AddressU < 1 || Sampler.AddressU > 5 || Sampler.AddressV < 1 ||
      Sampler.AddressV > 5 || Sampler.AddressW < 1 || Sampler.AddressW > 5 ||
      Sampler.ComparisonFunc < 1 || Sampler.ComparisonFunc > 8 ||
      !Sampler.MaxAnisotropy || Sampler.MaxAnisotropy > 16 ||
      !std::isfinite(Sampler.MipLODBias) || Sampler.MipLODBias < -16 ||
      Sampler.MipLODBias > 15.99f || !std::isfinite(Sampler.MinLOD) ||
      !std::isfinite(Sampler.MaxLOD) || Sampler.MinLOD > Sampler.MaxLOD ||
      (Sampler.Flags & ~3u))
    return false;
  if (Sampler.Flags & FeMeWarpSamplerUintBorderColor)
    return true;
  for (float Channel : Sampler.BorderColor)
    if (!std::isfinite(Channel))
      return false;
  return true;
}

/// Register space of the descriptor heap seen by SM 6.6 heap-direct indexing
/// (ResourceDescriptorHeap/SamplerDescriptorHeap). A dispatch supplies one
/// binding per heap slot for each indexed class: buffers and images for the
/// CBV/SRV/UAV heap, samplers for the sampler heap. Such bindings set
/// DescriptorHeapEntry; the space alone does not identify them, since
/// shaders may also declare ordinary bindings in space 0xFFFFFFFF (e.g. GPU
/// based validation's instrumentation). Register is the slot, and each
/// class's slots must be exactly 0 through its entry count minus one. Slots
/// without a view of the binding's class are null descriptors.
constexpr std::uint32_t FeMeWarpDescriptorHeapSpace = UINT32_MAX;

struct FeMeWarpDispatchDesc {
  std::uint32_t Size = sizeof(FeMeWarpDispatchDesc);
  std::uint32_t Version = FeMeWarpCompilerBridgeVersion;
  std::uint32_t GroupCount[3] = {1, 1, 1};
  std::uint32_t BufferCount = 0;
  const FeMeWarpBufferBinding *Buffers = nullptr;
  std::uint32_t ImageCount = 0;
  const FeMeWarpImageBinding *Images = nullptr;
  std::uint32_t SamplerCount = 0;
  const FeMeWarpSamplerBinding *Samplers = nullptr;
  /// Validate an executed buffer byte span; Flags bit 0 selects its counter.
  /// Return S_OK or a failure HRESULT. Context is borrowed through dispatch.
  std::int32_t (*ValidateBufferAccess)(void *Context, std::uint32_t BufferIndex,
                                       std::uint64_t Offset, std::uint64_t Size,
                                       std::uint32_t Flags) = nullptr;
  void *BufferAccessContext = nullptr;
  /// Validate an executed original-storage image byte span (Flags is zero).
  /// Compressed texels validate their original block before lazy decoding.
  std::int32_t (*ValidateImageAccess)(void *Context, std::uint32_t ImageIndex,
                                      std::uint64_t Offset, std::uint64_t Size,
                                      std::uint32_t Flags) = nullptr;
  void *ImageAccessContext = nullptr;
  /// Poll borrowed execution status before/after each workgroup.
  /// Return S_OK or a failure HRESULT; zero-group dispatches do not poll.
  std::int32_t (*ValidateExecutionState)(void *Context) = nullptr;
  void *ExecutionStateContext = nullptr;
  /// FeMeWarpDispatchCooperativeExecution enables wave and loop polls; see
  /// FeMeWarpDispatchKnownFlags for the others.
  std::uint32_t ExecutionFlags = 0;
  /// Exactly one extent per unbounded declaration; finite declarations must
  /// not appear. Every descriptor in a nonempty extent must be supplied.
  /// Borrowed metadata/storage must remain valid through synchronous dispatch.
  std::uint32_t RuntimeExtentCount = 0;
  const FeMeWarpRuntimeBindingExtent *RuntimeExtents = nullptr;
  /// Validate an executed descriptor using its original class-specific input
  /// array index. Requires cooperative execution; failures suppress the access.
  std::int32_t (*ValidateDescriptorBinding)(void *Context, std::uint32_t Class,
                                            std::uint32_t Index) = nullptr;
  void *DescriptorBindingContext = nullptr;
  /// Resolves the GPU addresses that acceleration-structure bindings (kind 3
  /// requirements, supplied as one 8-byte structured element holding the
  /// address) and inline ray queries read. Borrowed through dispatch; null
  /// makes every acceleration structure resolve as empty (W5).
  const struct FeMeWarpRTResolver *RayResolver = nullptr;
  /// Ray tracing pipelines only (FeMeWarpCreateRayPipeline): the
  /// DispatchRays shader tables and launch size. GroupCount is ignored.
  const struct FeMeWarpDispatchRaysDesc *Rays = nullptr;
  /// Work graphs only (FeMeWarpCreateWorkGraph): the DispatchGraph inputs and
  /// backing memory. GroupCount is ignored.
  const struct FeMeWarpDispatchGraphDesc *Graph = nullptr;
};

/// The first FeMeWarpRayIdentifierSize bytes of every shader record are a
/// shader identifier; its first eight bytes are the identifier key of a
/// FeMeWarpRayGroupDesc. An all-zero identifier names no shader.
inline constexpr std::uint32_t FeMeWarpRayIdentifierSize = 32;

/// One ray tracing pipeline shader group. General is a ray generation, miss
/// or callable library export; a hit group sets any of the other three.
/// Shaders are compiled DXIL library exports, retained by the pipeline.
struct FeMeWarpRayGroupDesc {
  std::uint64_t Identifier = 0;
  void *General = nullptr;
  void *ClosestHit = nullptr;
  void *AnyHit = nullptr;
  void *Intersection = nullptr;
  /// Nonzero when the group's shaders take local root arguments: its records
  /// run only with FeMeWarpDispatchRaysDesc::RecordBindings.
  std::uint32_t LocalArguments = 0;
};

struct FeMeWarpRayPipelineDesc {
  std::uint32_t Size = sizeof(FeMeWarpRayPipelineDesc);
  std::uint32_t Version = FeMeWarpCompilerBridgeVersion;
  std::uint32_t GroupCount = 0;
  const FeMeWarpRayGroupDesc *Groups = nullptr;
  std::uint32_t MaxRecursionDepth = 1;
  std::uint32_t MaxAttributeSize = 32;
  /// Ray flags added to every TraceRay: the pipeline config1 skip flags.
  std::uint32_t RayFlags = 0;
  /// FeMeWarpRayPipeline* bits.
  std::uint32_t Flags = 0;
};

/// TraceRay honors opacity micromaps (pipeline config1
/// ALLOW_OPACITY_MICROMAPS).
constexpr std::uint32_t FeMeWarpRayPipelineAllowOpacityMicromaps = 0x1;
/// Inline ray queries of shaders below SM 6.9 honor opacity micromaps (state
/// object RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS); the same bit
/// as FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps.
constexpr std::uint32_t FeMeWarpRayPipelineRayQueryPreSM69OpacityMicromaps =
    0x2;

/// A host view of one shader table: records of Stride bytes from Base, Size
/// bytes in total. Ray generation uses its first record.
struct FeMeWarpRayTable {
  const std::uint8_t *Base = nullptr;
  std::uint64_t Stride = 0;
  std::uint64_t Size = 0;
};

/// The bindings of one shader record whose shaders take local root arguments:
/// Dispatch supplies the global and the record's local bindings together, and
/// replaces the outer dispatch's bindings for every shader the record runs.
/// Record is the record's address within one of the host table views.
struct FeMeWarpRayRecordBindings {
  const std::uint8_t *Record = nullptr;
  const FeMeWarpDispatchDesc *Dispatch = nullptr;
};

struct FeMeWarpDispatchRaysDesc {
  std::uint32_t Size = sizeof(FeMeWarpDispatchRaysDesc);
  std::uint32_t Version = FeMeWarpCompilerBridgeVersion;
  FeMeWarpRayTable RayGeneration, Miss, HitGroup, Callable;
  std::uint32_t Width = 0, Height = 0, Depth = 0;
  std::uint32_t RecordBindingCount = 0;
  const FeMeWarpRayRecordBindings *RecordBindings = nullptr;
};

/// Work-graph node launch types (D3D12DDI_NODE_PROPERTIES_TYPE_0108).
enum class FeMeWarpNodeLaunch : std::uint32_t {
  Broadcasting = 1,
  Coalescing = 2,
  Thread = 3,
  /// A tier 1.1 mesh node (D3D12DDI_NODE_PROPERTIES_TYPE_MESH_LAUNCH_0110 is
  /// 3 in PROGRAM nodes; the bridge numbers it apart from Thread).
  Mesh = 4,
};

/// One output of a work-graph node, in the node shader's output order.
/// Targets names the node index of each array slot (UINT32_MAX for an unbound
/// sparse slot). RecordSize 0 is an empty output. SharedWith is the output
/// whose MaxRecords budget this output shares, or UINT32_MAX.
struct FeMeWarpWorkGraphOutputDesc {
  std::uint32_t RecordSize = 0;
  std::uint32_t MaxRecords = 0;
  std::uint32_t SharedWith = UINT32_MAX;
  std::uint32_t ArraySize = 1;
  const std::uint32_t *Targets = nullptr;
};

/// One node of a work graph. Shader is a compiled node export of a DXIL
/// library (retained by the graph). A broadcasting node launches the fixed
/// DispatchGrid, or reads GridComponents components of GridBits bits at
/// GridOffset in its record (SV_DispatchGrid), each clamped to
/// MaxDispatchGrid. InputMaxRecords bounds a coalescing launch's records.
/// ShareInputOf is the node whose input records this node also receives.
/// A mesh node launches its grid like a broadcasting node, but as one
/// DispatchMesh of GraphicsPipeline (retained by the graph), a mesh pipeline
/// whose mesh stage is Shader; it has no outputs and no recursion.
struct FeMeWarpWorkGraphNodeDesc {
  void *Shader = nullptr;
  FeMeWarpNodeLaunch Launch = FeMeWarpNodeLaunch::Broadcasting;
  std::uint32_t InputRecordSize = 0;
  std::uint32_t InputMaxRecords = 1;
  std::uint32_t DispatchGrid[3] = {};
  std::uint32_t MaxDispatchGrid[3] = {};
  std::uint32_t GridOffset = 0;
  std::uint32_t GridComponents = 0;
  std::uint32_t GridBits = 32;
  std::uint32_t MaxRecursionDepth = 0;
  std::uint32_t ShareInputOf = UINT32_MAX;
  std::uint32_t OutputCount = 0;
  const FeMeWarpWorkGraphOutputDesc *Outputs = nullptr;
  void *GraphicsPipeline = nullptr;
};

struct FeMeWarpWorkGraphDesc {
  std::uint32_t Size = sizeof(FeMeWarpWorkGraphDesc);
  std::uint32_t Version = FeMeWarpCompilerBridgeVersion;
  std::uint32_t NodeCount = 0;
  const FeMeWarpWorkGraphNodeDesc *Nodes = nullptr;
  /// FeMeWarpPipeline* bits, for the compute nodes (a mesh node takes its
  /// graphics pipeline's).
  std::uint32_t Flags = 0;
};

/// Backing memory a work graph needs (D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS).
struct FeMeWarpWorkGraphMemory {
  std::uint64_t MinSizeInBytes = 0;
  std::uint64_t MaxSizeInBytes = 0;
  std::uint64_t SizeInBytesGranularity = 0;
};

/// RecordCount records of Stride bytes for one node (a CPU or resolved GPU
/// node input); the records are borrowed through the dispatch.
struct FeMeWarpGraphInput {
  std::uint32_t Node = 0;
  std::uint32_t RecordCount = 0;
  std::uint64_t Stride = 0;
  const void *Records = nullptr;
};

struct FeMeWarpDispatchGraphDesc {
  std::uint32_t Size = sizeof(FeMeWarpDispatchGraphDesc);
  std::uint32_t Version = FeMeWarpCompilerBridgeVersion;
  /// The application's backing memory: record queues and launch state.
  void *Backing = nullptr;
  std::uint64_t BackingSize = 0;
  std::uint32_t InputCount = 0;
  const FeMeWarpGraphInput *Inputs = nullptr;
  /// One entry per node or none: a node's non-null bindings (the global and
  /// its local root arguments together) replace the dispatch's.
  std::uint32_t NodeBindingCount = 0;
  const FeMeWarpDispatchDesc *const *NodeBindings = nullptr;
  /// Incremented by the threads every node launch runs (CSInvocations).
  std::uint64_t *Invocations = nullptr;
  /// The render state mesh node launches draw with: targets, viewports,
  /// scissors, depth-stencil and statistics. Its mesh fields and stage
  /// bindings are ignored; each launch binds its node's bindings to the mesh
  /// and pixel stages. Null draws without targets.
  const FeMeWarpDrawDesc *Draw = nullptr;
};

/// Immutable input capacities and range extents for prepared native dispatch.
/// Creation requires retained-memory callbacks on the pipeline. Images must use
/// access validation when dispatched; eager unguarded BC clients use the
/// original dispatch API. No descriptor values or resource storage are
/// captured.
struct FeMeWarpDispatchWorkspaceDesc {
  std::uint32_t Size = sizeof(FeMeWarpDispatchWorkspaceDesc);
  std::uint32_t Version = FeMeWarpCompilerBridgeVersion;
  std::uint32_t BufferCount = 0;
  std::uint32_t ImageCount = 0;
  std::uint32_t SamplerCount = 0;
  std::uint32_t RuntimeExtentCount = 0;
  const FeMeWarpRuntimeBindingExtent *RuntimeExtents = nullptr;
};

/// One multisample resolve rectangle. Mode is a D3D12 resolve mode: 1 MIN,
/// 2 MAX or 3 AVERAGE. Each source pixel stores SampleCount adjacent texels.
struct FeMeWarpResolveDesc {
  std::uint32_t Size = sizeof(FeMeWarpResolveDesc);
  std::uint32_t Format = 0;
  std::uint32_t Mode = 3;
  std::uint32_t SampleCount = 0;
  std::uint32_t Width = 0;
  std::uint32_t Height = 0;
  std::uint32_t SourceRowPitch = 0;
  std::uint32_t DestinationRowPitch = 0;
  const std::uint8_t *Source = nullptr;
  std::uint8_t *Destination = nullptr;
};

extern "C" {
FEME_WARP_COMPILER_API const char *FeMeWarpCompilerRevision();
/// Pack one admitted typed UAV texel into 16 caller-owned bytes.
/// Uint clears copy low channel bits; float clears convert FLOAT/*NORM views.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpPackUAVClear(std::uint32_t Format, std::uint32_t FloatValues,
                     const void *Values, std::uint8_t *Texel,
                     std::uint32_t *TexelSize);
/// Resolve a sample-interleaved multisample rectangle into single-sample
/// storage; S_OK, E_INVALIDARG or E_NOTIMPL for an unsupported format.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpResolveTexels(const FeMeWarpResolveDesc *Desc);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCompileRawDXBC(const std::uint32_t *Tokens, std::uint32_t Count,
                       void **Compiled, FeMeWarpCompiledShaderInfo *Info);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCompileDXILProgram(const std::uint32_t *Program, std::uint32_t Count,
                           void **Compiled, FeMeWarpCompiledShaderInfo *Info);
FEME_WARP_COMPILER_API void FeMeWarpDestroyCompiledShader(void *Compiled);
/// Add a reference to a compiled shader; each reference is released with
/// FeMeWarpDestroyCompiledShader.
FEME_WARP_COMPILER_API void FeMeWarpRetainCompiledShader(void *Compiled);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCreateVertexPipeline(void *CompiledShader,
                             const FeMeWarpVertexPipelineDesc *Desc,
                             void **Pipeline);
FEME_WARP_COMPILER_API void FeMeWarpDestroyVertexPipeline(void *Pipeline);
/// Create a vertex plus pixel pipeline, or with a null vertex shader a mesh
/// pipeline from the descriptor's MeshShader; S_OK, E_INVALIDARG,
/// E_OUTOFMEMORY, or E_NOTIMPL for valid shapes outside the conventional
/// subset.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCreateGraphicsPipeline(void *VertexShader, void *PixelShader,
                               const FeMeWarpGraphicsPipelineDesc *Desc,
                               void **Pipeline);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpRetainGraphicsPipeline(void *Pipeline, void **Retained);
FEME_WARP_COMPILER_API void FeMeWarpDestroyGraphicsPipeline(void *Pipeline);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpDrawGraphics(void *Pipeline, const FeMeWarpDrawDesc *Desc);
/// Stage 0 is the vertex shader, 1 the pixel shader, 2 the geometry shader,
/// 3 the hull control-point phase, 4 the hull patch-constant function and 5
/// the domain shader, 6 the amplification shader and 7 the mesh shader of a
/// graphics pipeline. Return S_FALSE at the end.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpGetGraphicsBindingRequirement(void *Pipeline, std::uint32_t Stage,
                                      std::uint32_t Index,
                                      FeMeWarpBindingRequirement *Requirement);
/// The graphics-stage counterpart of FeMeWarpValidateComputeRootBufferAddress.
FEME_WARP_COMPILER_API std::int32_t FeMeWarpValidateGraphicsRootBufferAddress(
    void *Pipeline, std::uint32_t Stage, std::uint32_t Namespace,
    std::uint32_t Space, std::uint32_t Register, std::uint64_t Address);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCreateComputePipeline(void *CompiledShader, void **Pipeline);
/// FeMeWarpCreateComputePipeline with FeMeWarpPipeline* Flags.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCreateComputePipelineWithFlags(void *CompiledShader,
                                       std::uint32_t Flags, void **Pipeline);
/// Validate a serialized Root Signature 1.0/1.1 against captured declarations.
/// CompiledShader may also be a retained compute pipeline wrapper.
extern "C" FEME_WARP_COMPILER_API std::int32_t
FeMeWarpValidateComputeRootSignature(void *CompiledShader,
                                     const std::uint8_t *Root,
                                     std::uint32_t RootSize);
/// Validate existing normalized owner records against complete captured shader
/// declarations. Additive interface; existing serialized-root API remains.
/// The normalized-root, requirement and root-address entry points also accept
/// compiled vertex and pixel shaders; those honour their own stage visibility
/// and the root flags denying that stage's access.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpValidateNormalizedComputeRoot(void *CompiledShader,
                                      const FeMeWarpRootSignatureView *Root);
/// Return S_FALSE at the end; both shader and retained pipeline are accepted.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpGetComputeBindingRequirement(void *CompiledShader, std::uint32_t Index,
                                     FeMeWarpBindingRequirement *Requirement);
/// Check root GPUVA base alignment (four bytes, 256 for CBVs) and retained
/// shader element strides. Structured addresses need not be stride multiples.
FEME_WARP_COMPILER_API std::int32_t FeMeWarpValidateComputeRootBufferAddress(
    void *CompiledShader, std::uint32_t Namespace, std::uint32_t Space,
    std::uint32_t Register, std::uint64_t Address);
FEME_WARP_COMPILER_API void FeMeWarpDestroyComputePipeline(void *Pipeline);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpRetainComputePipeline(void *Pipeline, void **Retained);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpDispatchCompute(void *Pipeline, const FeMeWarpDispatchDesc *Desc);
/// Reserve and allocate compiler-side dispatch arrays before recording closes.
/// The workspace retains its pipeline; failure leaves a null output.
FEME_WARP_COMPILER_API std::int32_t FeMeWarpCreateComputeDispatchWorkspace(
    void *Pipeline, const FeMeWarpDispatchWorkspaceDesc *Desc,
    void **Workspace);
FEME_WARP_COMPILER_API void
FeMeWarpDestroyComputeDispatchWorkspace(void *Workspace);
/// Serialize workspace reuse while refreshing live inputs and validation.
/// Input counts and per-class total range sizes must match creation. Callers
/// retain the workspace through invocation and must not recursively dispatch
/// it. A null workspace is accepted only when no compiler binding arrays are
/// needed.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpDispatchComputeWithWorkspace(void *Pipeline, void *Workspace,
                                     const FeMeWarpDispatchDesc *Desc);
/// Link compiled DXIL library exports into a ray tracing pipeline (the
/// experimental ray tracing gate). The result acts as a compute pipeline for
/// the root validation, binding requirement (the union of its shaders'),
/// retain/destroy, workspace and dispatch entry points; a dispatch must
/// supply FeMeWarpDispatchDesc::Rays and may pass a null workspace.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCreateRayPipeline(const FeMeWarpRayPipelineDesc *Desc, void **Pipeline);
/// Link compiled node exports into a work graph (the experimental work-graph
/// gate). Like a ray pipeline, the result acts as a compute pipeline whose
/// bindings are the union of its nodes'; a dispatch must supply
/// FeMeWarpDispatchDesc::Graph. See "Work graphs" in FeMeCPUDesign.md.
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpCreateWorkGraph(const FeMeWarpWorkGraphDesc *Desc, void **Pipeline);
FEME_WARP_COMPILER_API std::int32_t
FeMeWarpGetWorkGraphMemory(void *Pipeline, FeMeWarpWorkGraphMemory *Memory);
}

#undef FEME_WARP_COMPILER_API

#endif
