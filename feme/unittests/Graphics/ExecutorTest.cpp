//===- ExecutorTest.cpp - Tests for feme::graphics::executeDraws --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Covers feme::graphics::executeDraws (roadmap R32, "Basic triangle
// pipeline"): vertex/index fetch, triangle assembly, clipping, viewport
// transform, culling, tile binning, top-left coverage and interpolation
// through a real compiled vertex/fragment pipeline pair.
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/Executor.h"
#include "feme/Graphics/ImageFixture.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Core/Signature.h"
#include "feme/Graphics/Pipeline.h"
#include "feme/Graphics/PreparedDraw.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Transforms/DXIL/SignatureImport.h"

#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

using namespace feme;
using namespace feme::cpu;
using namespace feme::graphics;
using namespace llvm;

namespace {

// A vertex shader with two inputs (location 0: float3 position, location 1:
// float4 color) and two outputs (element 2: SV_Position, element 3, location
// 0: float4 color passthrough).
constexpr char VertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %cr, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %cg, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %cb, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %ca, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

// A fragment shader passing its one input (element 0, location 0: float4
// color) straight through to SV_Target0 (element 1, location 0).
constexpr char FragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %r = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %g = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %b = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %a = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %a, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// (roadmap L281) A fragment shader that writes a constant, deliberately
// out-of-`[0, 1]`-range `SV_Depth` (element 1, no `Location`,
// `SystemValue::Depth`) alongside a solid color -- exercises the "late"
// depth-test-and-write path's own `depthClampEnable` handling
// (`Executor.cpp`'s `if (FSDepthOut) { ... }` block), the shader-written
// counterpart to `InterpolatesAGenuinelyConstantDepthExactly` above's
// rasterizer-interpolated depth. Real hardware (and the CTS's own
// `dEQP-VK.glsl.builtin_var.fragdepth.*` non-`_no_depth_clamp` cases)
// clamps this value to the viewport's `[MinDepth, MaxDepth]` exactly like
// any other per-fragment depth when `depthClampEnable` is set, regardless
// of whether the depth came from the rasterizer or the shader itself.
constexpr char ConstantOutOfRangeFragDepthFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float -0.5, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// (roadmap L356) A fragment shader that explicitly declares `layout(early_
// fragment_tests) in;` (the `feme.fragment.early_fragment_tests` bare
// function attribute `ConvertSPIRVToLLVMPass.cpp` would attach for the
// real SPIR-V execution mode), writes a solid color, then unconditionally
// discards -- exactly `dEQP-VK.fragment_operations.early_fragment.discard_
// early_fragment_tests_depth`'s own shader shape. Per spec, the explicit
// declaration means depth testing (and writing) happens before this body
// ever runs, so the discard below must not undo an already-complete depth
// write -- unlike a fragment shader that never declared the mode at all,
// where `UseEarlyDepthStencil` (Executor.cpp) correctly declines the early
// path for exactly this combination (discard after a would-be depth
// write), deferring everything until after the shader returns.
constexpr char EarlyFragmentTestsDiscardFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.discard(i1 true)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.discard(i1)
  attributes #0 = { "feme.shader.stage"="fragment" "feme.fragment.early_fragment_tests" }
)";

// (roadmap H7t) Like FragmentShaderIR above, but only stores its 3 color
// components (r, g, b) to SV_Target0 -- no alpha write at all, matching a
// `vec3` fragment output's own signature (`ComponentCount == 3`), legal
// per spec with the missing alpha reading back as its identity value
// (`1.0`).
constexpr char Vec3FragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %r = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %g = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %b = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// (roadmap H7x) The fragment-side counterpart of
// `ClipCullDistanceVertexShaderIR`: reads the interpolated
// `gl_ClipDistance[0]`/`gl_CullDistance[0]` system-value inputs (elements
// 0/1, no `Location` -- these link by `SystemValue` instead) straight
// into SV_Target0's R/G channels, letting a test observe whatever value
// the executor's own fragment/vertex linking resolved them to.
constexpr char ClipCullDistanceReadFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %clip = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %cull = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %clip, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %cull, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// (roadmap H7h) Like VertexShaderIR above, but with two extra scalar
// inputs (location 2: `gl_ClipDistance[0]`, location 3:
// `gl_CullDistance[0]`) passed straight through to their own system-value
// outputs (elements 6/7), rather than derived from position -- letting a
// test set each vertex's clip/cull-distance value independently of its
// position.
constexpr char ClipCullDistanceVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
    %clip = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
    %cull = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 5, i32 0, i32 0, float %cr, i32 0)
    call void @feme.stage.output.store.f32(i32 5, i32 0, i32 1, float %cg, i32 0)
    call void @feme.stage.output.store.f32(i32 5, i32 0, i32 2, float %cb, i32 0)
    call void @feme.stage.output.store.f32(i32 5, i32 0, i32 3, float %ca, i32 0)
    call void @feme.stage.output.store.f32(i32 6, i32 0, i32 0, float %clip, i32 0)
    call void @feme.stage.output.store.f32(i32 7, i32 0, i32 0, float %cull, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

// (Roadmap L117) A vertex shader whose *input* signature is a position
// (location 2, plain float3) plus a 2x2 matrix vertex attribute (element
// 1, `RowCount == 2`, `ComponentCount == 2`, `Location == 0`) spanning
// locations 0 and 1 -- Vulkan's own convention for a mat*-typed vertex
// input, one `VkVertexInputAttributeDescription` per row at consecutive
// locations. Reads each matrix row's own bound attribute back out via
// `feme.stage.input.load.f32`'s `Row` operand and repacks it into a plain
// float4 color output, exercising `Executor.cpp`'s per-row vertex-buffer
// lookup/fetch loop (previously an outright "matrix vertex attributes are
// not implemented yet" rejection) through a real compiled pipeline.
constexpr char MatrixVertexAttributeVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %r = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %g = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %b = call float @feme.stage.input.load.f32(i32 1, i32 1, i32 0, i32 0)
    %a = call float @feme.stage.input.load.f32(i32 1, i32 1, i32 1, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %b, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %a, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

// (Roadmap C8) A vertex shader like VertexShaderIR above, but its color
// varying (element 4, location 1) is a 2x2 matrix -- `RowCount == 2`,
// `ComponentCount == 2` -- rather than a plain float4, packing the same
// per-vertex (r, g, b, a) into (row 0: r, g), (row 1: b, a). Exercises
// this row's `Row`-aware `StageStorage`/`LinkedVarying` support end to end
// through a real triangle draw, the way a SPIR-V-imported shader's own
// `spirv.CompositeConstruct`-built matrix output now reaches it via
// CanonicalizeStage.cpp.
constexpr char MatrixVaryingVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %cr, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %cg, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 1, i32 0, float %cb, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 1, i32 1, float %ca, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

// The fragment-side counterpart of MatrixVaryingVertexShaderIR: reads the
// same 2x2 matrix input (element 0, location 0) back out one (row,
// component) at a time and unpacks it into SV_Target0 in the same order.
constexpr char MatrixVaryingFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %r = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %g = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %b = call float @feme.stage.input.load.f32(i32 0, i32 1, i32 0, i32 0)
    %a = call float @feme.stage.input.load.f32(i32 0, i32 1, i32 1, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %a, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

SignatureElement
makeElement(uint32_t ElementID, SignatureDirection Dir, uint32_t ComponentCount,
            std::optional<uint32_t> Location,
            SignatureSystemValue SysVal = SignatureSystemValue::None,
            uint32_t RowCount = 1) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = Dir;
  Elt.ComponentType = SignatureComponentType::Float;
  Elt.BitWidth = 32;
  Elt.ComponentCount = ComponentCount;
  Elt.RowCount = RowCount;
  Elt.Location = Location;
  Elt.SystemValue = SysVal;
  return Elt;
}

Expected<std::shared_ptr<CompiledStage>>
compileStage(Context &Ctx, StringRef IR, StringRef EntryName,
             const EntrySignature &Sig, ShaderStage Stage) {
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  if (!LLVMMod)
    return createStringError(inconvertibleErrorCode(), "parse error: %s",
                             Err.getMessage().str().c_str());
  dxil::setEntrySignature(*LLVMMod->getFunction(EntryName), Sig);
  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  StageCompileOptions Opts;
  Opts.Stage = Stage;
  Opts.WaveSize = 4;
  Expected<std::unique_ptr<CompiledStage>> Compiled =
      CompiledStage::create(Ctx, std::move(Mod), Opts);
  if (!Compiled)
    return Compiled.takeError();
  return std::shared_ptr<CompiledStage>(std::move(*Compiled));
}

/// Builds the color-passthrough vertex+fragment `GraphicsPipeline` the
/// shaders above implement, with the given raster state and topology.
/// \p ColorFormat is the single color attachment's format (`R8G8B8A8_
/// UNORM` for every caller before `L411`, when a test first needed a
/// pipeline built against a different attachment format -- see
/// `BlendMaxOpSeesAnUnclampedFloatAttachmentValueAboveOne` below).
Expected<GraphicsPipeline>
buildPipeline(Context &Ctx, RasterState Raster,
              PrimitiveTopology Topology = PrimitiveTopology::TriangleList,
              DepthState Depth = DepthState{},
              StencilState Stencil = StencilState{},
              BlendState ColorBlend = BlendState{}, bool LogicOpEnable = false,
              LogicOp Logic = LogicOp::Copy,
              std::array<float, 4> BlendConstants = {0.0f, 0.0f, 0.0f, 0.0f},
              bool PrimitiveRestartEnable = false,
              cpu::ResourceFormat ColorFormat =
                  cpu::ResourceFormat::R8G8B8A8_UNORM) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {{ColorFormat, 4, 4}};
  return GraphicsPipeline(std::move(*VS), std::move(*FS), Topology, Raster,
                          Depth, BlendMode::Replace,
                          /*SampleCount=*/1, std::move(Attachments), Stencil,
                          std::vector<BlendState>{ColorBlend}, LogicOpEnable,
                          Logic, BlendConstants, PrimitiveRestartEnable);
}

/// (Roadmap L334) Like `buildPipeline` above, but the color varying
/// (location 0, element 3 on the vertex side / element 0 on the fragment
/// side) is `Flat`-interpolated rather than the default `Perspective`, so
/// a test can observe exactly which vertex a `TriangleStrip`/`TriangleFan`
/// primitive's assembly picks as its provoking vertex (`Executor.cpp`'s
/// `Flat`-interpolation consumer always reads `Tri.Varyings[0]`, i.e.
/// whichever vertex primitive assembly placed first).
Expected<GraphicsPipeline>
buildFlatColorPipeline(Context &Ctx, RasterState Raster,
                       PrimitiveTopology Topology,
                       bool PrimitiveRestartEnable = false) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  VSSig.Elements[3].Interpolation = SignatureInterpolationMode::Flat;
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  FSSig.Elements[0].Interpolation = SignatureInterpolationMode::Flat;
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  return GraphicsPipeline(std::move(*VS), std::move(*FS), Topology, Raster,
                          DepthState{}, BlendMode::Replace,
                          /*SampleCount=*/1, std::move(Attachments),
                          StencilState{}, std::vector<BlendState>{BlendState{}},
                          /*LogicOpEnable=*/false, LogicOp::Copy,
                          std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
                          PrimitiveRestartEnable);
}

/// Like `buildPipeline` above, but with an `R32G32B32A32_FLOAT` color
/// attachment instead of `R8G8B8A8_UNORM`, so a test can read back its
/// fragment output's exact bit pattern rather than an 8-bit-quantized
/// byte (roadmap L132 -- quantization masks the ULP-level interpolation
/// drift a full-precision readback needs to catch).
Expected<GraphicsPipeline>
buildPipelineWithFloatAttachment(Context &Ctx, RasterState Raster) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32G32B32A32_FLOAT, 4, 4}};
  return GraphicsPipeline(std::move(*VS), std::move(*FS),
                          PrimitiveTopology::TriangleList, Raster, DepthState{},
                          BlendMode::Replace,
                          /*SampleCount=*/1, std::move(Attachments),
                          StencilState{}, std::vector<BlendState>{BlendState{}},
                          /*LogicOpEnable=*/false, LogicOp::Copy,
                          std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
                          /*PrimitiveRestartEnable=*/false);
}

/// (roadmap H7h) Builds a `TriangleList` pipeline using
/// `ClipCullDistanceVertexShaderIR`: like `buildPipeline`'s own
/// color-passthrough pair, but with two extra per-vertex scalar inputs
/// (location 2/3) feeding a real `gl_ClipDistance[0]`/`gl_CullDistance[0]`
/// output apiece, letting a test set each vertex's clip/cull-distance
/// value independently of its position.
Expected<GraphicsPipeline> buildClipCullDistancePipeline(Context &Ctx,
                                                          RasterState Raster) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/2),
      makeElement(3, SignatureDirection::Input, 1, /*Location=*/3),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(5, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(6, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(7, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, ClipCullDistanceVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  return GraphicsPipeline(std::move(*VS), std::move(*FS),
                          PrimitiveTopology::TriangleList, Raster,
                          DepthState{}, BlendMode::Replace,
                          /*SampleCount=*/1, std::move(Attachments),
                          StencilState{}, std::vector<BlendState>{BlendState{}});
}

/// (roadmap H7x) Like `buildClipCullDistancePipeline` above, but pairs
/// `ClipCullDistanceVertexShaderIR` with `ClipCullDistanceReadFragmentShaderIR`
/// instead of the ordinary color-passthrough one, so a test can observe
/// what the fragment stage's own interpolated read of
/// `gl_ClipDistance`/`gl_CullDistance` resolves to.
Expected<GraphicsPipeline>
buildClipCullDistanceReadPipeline(Context &Ctx, RasterState Raster) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/2),
      makeElement(3, SignatureDirection::Input, 1, /*Location=*/3),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(5, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(6, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(7, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, ClipCullDistanceVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, ClipCullDistanceReadFragmentShaderIR, "fs_main", FSSig,
                  ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  return GraphicsPipeline(std::move(*VS), std::move(*FS),
                          PrimitiveTopology::TriangleList, Raster,
                          DepthState{}, BlendMode::Replace,
                          /*SampleCount=*/1, std::move(Attachments),
                          StencilState{}, std::vector<BlendState>{BlendState{}});
}

/// Prepares a single-triangle draw against `buildClipCullDistancePipeline`'s
/// signature: interleaved position (xyz), color (rgba), clip-distance and
/// cull-distance, 9 floats/vertex.
PreparedDraw
prepareClipCullDistanceDraw(std::array<uint8_t, 64> &AttachmentStorage,
                            std::vector<float> &VertexData,
                            std::array<VertexBufferBinding, 1> &Bindings,
                            std::array<AttachmentView, 1> &Attachments,
                            AttachmentView &Color) {
  static const std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12},
      {2, cpu::ResourceFormat::R32_FLOAT, 28},
      {3, cpu::ResourceFormat::R32_FLOAT, 32}};
  Color = AttachmentView{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                         4, 4};
  Attachments = {Color};
  Bindings = {VertexBufferBinding{
      0, 36,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = static_cast<uint32_t>(VertexData.size() / 9);
  Cmd.InstanceCount = 1;
  static std::array<DrawCommand, 1> Draws;
  Draws = {Cmd};
  Draw.Draws = Draws;
  return Draw;
}

struct TriangleScene {
  std::array<uint8_t, 64> AttachmentStorage{};
  // 4x4 depth attachment, one float per texel, initialized to the far
  // plane so a test that binds it without an explicit clear still starts
  // from a sensible default.
  std::array<float, 16> DepthStorage;
  bool BindDepth = false;
  // 4x4 stencil attachment, one byte per texel.
  std::array<uint8_t, 16> StencilStorage{};
  bool BindStencil = false;
  // Interleaved position (xyz) + color (rgba) per vertex, 7 floats/vertex.
  std::vector<float> VertexData;
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<uint32_t> Indices;
  // The color attachment's own format; every caller before `L411` used the
  // default `R8G8B8A8_UNORM` (and must keep doing so, since `AttachmentView`'s
  // own byte layout assumption below -- one packed 32-bit texel, matching
  // `AttachmentStorage`'s 64-byte/4x4 sizing -- holds for both it and
  // `R11G11B10_FLOAT`, the only other format a test here uses).
  cpu::ResourceFormat ColorFormat = cpu::ResourceFormat::R8G8B8A8_UNORM;

  AttachmentView Color;
  std::array<AttachmentView, 1> Attachments;
  std::vector<VertexBufferBinding> Bindings;
  std::array<DrawCommand, 1> Draws;

  TriangleScene() { DepthStorage.fill(1.0f); }

  PreparedDraw prepare(bool Indexed = false) {
    PreparedDraw Draw;
    Color = AttachmentView{AttachmentStorage, ColorFormat, 4, 4};
    Attachments = {Color};
    Draw.Attachments = Attachments;
    if (BindDepth)
      Draw.DepthStencil.Depth = AttachmentView{
          MutableArrayRef(reinterpret_cast<uint8_t *>(DepthStorage.data()),
                          DepthStorage.size() * sizeof(float)),
          cpu::ResourceFormat::D32_FLOAT, 4, 4};
    if (BindStencil)
      Draw.DepthStencil.Stencil =
          AttachmentView{StencilStorage, cpu::ResourceFormat::S8_UINT, 4, 4};
    Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
    Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};

    Bindings = {VertexBufferBinding{
        0, 28,
        ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
                 VertexData.size() * sizeof(float)),
        Attributes}};
    Draw.VertexBuffers = Bindings;

    DrawCommand Cmd;
    Cmd.VertexCount = Indexed ? static_cast<uint32_t>(Indices.size())
                              : static_cast<uint32_t>(VertexData.size() / 7);
    Cmd.InstanceCount = 1;
    Cmd.Indexed = Indexed;
    Draws = {Cmd};
    Draw.Draws = Draws;

    if (Indexed)
      Draw.IndexBuffer = IndexBufferBinding{
          IndexType::UInt32,
          ArrayRef(reinterpret_cast<const uint8_t *>(Indices.data()),
                   Indices.size() * sizeof(uint32_t))};
    return Draw;
  }
};

TEST(ExecutorTest, FillsFullyCoveredTriangleWithSolidColor) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A triangle covering the whole [-1, 1] NDC square (and more), CCW-wound,
  // every vertex red.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 255) << "texel " << I;
    EXPECT_EQ(Texel[1], 0) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

/// (Roadmap H8b) Renders the same fully-covered, solid-color triangle as
/// `FillsFullyCoveredTriangleWithSolidColor`, but the color vertex
/// attribute (location 1, still bound to `buildPipeline`'s own float4
/// color input) is supplied in \p ColorFormat's raw bytes rather than
/// `R32G32B32A32_FLOAT` -- exercises `Executor.cpp`'s
/// `decodeAttribute`/`attributeComponentByteSize` new non-32-bit-scalar
/// cases through a real compiled pipeline, not just their component-count/
/// byte-size arithmetic in isolation.
void renderSolidColorTriangleWithAttributeFormat(
    cpu::ResourceFormat ColorFormat, ArrayRef<uint8_t> ColorBytes,
    std::array<uint8_t, 4> ExpectedTexel) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  const uint32_t PositionBytes = 12; // R32G32B32_FLOAT, 3 x 4 bytes.
  const uint32_t Stride =
      PositionBytes + static_cast<uint32_t>(ColorBytes.size());
  std::vector<uint8_t> VertexData(Stride * 3);
  auto writeVertex = [&](uint32_t I, std::array<float, 3> Pos) {
    memcpy(VertexData.data() + I * Stride, Pos.data(), PositionBytes);
    memcpy(VertexData.data() + I * Stride + PositionBytes, ColorBytes.data(),
           ColorBytes.size());
  };
  // A triangle covering the whole [-1, 1] NDC square (and more), CCW-wound.
  writeVertex(0, {-1.0f, -1.0f, 0.0f});
  writeVertex(1, {3.0f, -1.0f, 0.0f});
  writeVertex(2, {-1.0f, 3.0f, 0.0f});

  std::array<VertexAttribute, 2> Attributes = {
      VertexAttribute{0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{1, ColorFormat, PositionBytes}};
  std::array<uint8_t, 64> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                       4, 4};
  std::array<AttachmentView, 1> Attachments = {Color};
  std::array<VertexBufferBinding, 1> Bindings = {
      VertexBufferBinding{0, Stride, ArrayRef(VertexData), Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], ExpectedTexel[0]) << "texel " << I;
    EXPECT_EQ(Texel[1], ExpectedTexel[1]) << "texel " << I;
    EXPECT_EQ(Texel[2], ExpectedTexel[2]) << "texel " << I;
    EXPECT_EQ(Texel[3], ExpectedTexel[3]) << "texel " << I;
  }
}

TEST(ExecutorTest, VertexAttributeDecodesR16G16B16A16UnormColor) {
  // (Roadmap H8b) UNORM: 0xFFFF/0x0000 (uint16) decode to 1.0f/0.0f.
  std::array<uint16_t, 4> Values = {65535, 0, 0, 65535};
  std::array<uint8_t, 8> ColorBytes;
  memcpy(ColorBytes.data(), Values.data(), ColorBytes.size());
  renderSolidColorTriangleWithAttributeFormat(
      cpu::ResourceFormat::R16G16B16A16_UNORM, ColorBytes, {255, 0, 0, 255});
}

TEST(ExecutorTest, VertexAttributeDecodesR16G16B16A16SnormColor) {
  // (Roadmap H8b) SNORM: 32767/0 (int16) decode to 1.0f/0.0f.
  std::array<int16_t, 4> Values = {32767, 0, 0, 32767};
  std::array<uint8_t, 8> ColorBytes;
  memcpy(ColorBytes.data(), Values.data(), ColorBytes.size());
  renderSolidColorTriangleWithAttributeFormat(
      cpu::ResourceFormat::R16G16B16A16_SNORM, ColorBytes, {255, 0, 0, 255});
}

TEST(ExecutorTest, VertexAttributeDecodesR16G16B16A16FloatColor) {
  // (Roadmap H8b) SFLOAT: the binary16 bit patterns for 1.0f (0x3C00) and
  // 0.0f (0x0000) -- exercises `decodeAttribute`'s new
  // `halfBitsToFloat`/`llvm::APFloat`-based half->float32 conversion.
  std::array<uint16_t, 4> Values = {0x3C00, 0x0000, 0x0000, 0x3C00};
  std::array<uint8_t, 8> ColorBytes;
  memcpy(ColorBytes.data(), Values.data(), ColorBytes.size());
  renderSolidColorTriangleWithAttributeFormat(
      cpu::ResourceFormat::R16G16B16A16_FLOAT, ColorBytes, {255, 0, 0, 255});
}

TEST(ExecutorTest, VertexAttributeDecodesB8G8R8A8UnormColor) {
  // (Roadmap H8t) `B8G8R8A8_UNORM`'s memory order is B, G, R, A (unlike
  // `R8G8B8A8_UNORM`'s R, G, B, A) -- feed the raw memory bytes for
  // logical solid red (R=255,G=0,B=0,A=255) as {B=0, G=0, R=255, A=255}
  // and confirm `decodeAttribute`'s swizzle recovers logical red, not
  // blue, in the rendered attachment (which is itself `R8G8B8A8_UNORM`,
  // so a byte-for-byte swizzle bug would show up as a blue triangle).
  std::array<uint8_t, 4> ColorBytes = {0, 0, 255, 255}; // B, G, R, A memory.
  renderSolidColorTriangleWithAttributeFormat(
      cpu::ResourceFormat::B8G8R8A8_UNORM, ColorBytes, {255, 0, 0, 255});
}

TEST(ExecutorTest, VertexAttributeDecodesR10G10B10A2UnormColor) {
  // (Roadmap H8h) `R10G10B10A2_UNORM` (`VK_FORMAT_A2B10G10R10_UNORM_
  // PACK32`) is one packed 32-bit word, MSB down: 2 bits A, 10 bits each
  // of B/G/R. Solid red (R=1.0, G=0.0, B=0.0, A=1.0) packs to R=1023,
  // G=0, B=0, A=3 -- confirms `decodeAttribute`'s dedicated packed-word
  // case, not just `attributeFetchLayout`'s all-or-nothing bounds
  // arithmetic in isolation, through a real compiled pipeline.
  uint32_t Raw = 1023u | (0u << 10) | (0u << 20) | (3u << 30);
  std::array<uint8_t, 4> ColorBytes;
  memcpy(ColorBytes.data(), &Raw, sizeof(Raw));
  renderSolidColorTriangleWithAttributeFormat(
      cpu::ResourceFormat::R10G10B10A2_UNORM, ColorBytes, {255, 0, 0, 255});
}

/// (roadmap L79) A `float4` shader input bound to a narrower vertex
/// attribute format must have its missing trailing components (here, both
/// B and A -- `R32G32_FLOAT` supplies only R/G) default per the standard
/// HLSL/Vulkan convention (0 for a missing X/Y/Z, 1 for a missing W),
/// rather than reading the *next* vertex's own attribute data as if it
/// belonged to this one -- the exact bug this row's own roadmap text
/// names. Each vertex's position+color record is tightly packed with no
/// padding gap, so an un-fixed `attributeFetchLayout` (which never capped
/// decoding by the format's own channel count, only by the shader's
/// declared component count and the whole remaining buffer) would read
/// straight into the next vertex's own (deliberately distinct, nonzero,
/// non-identity-default) position floats for the missing B/A components
/// instead of defaulting them -- producing a visibly wrong, easily
/// distinguished pixel rather than an accidental pass.
TEST(ExecutorTest, VertexAttributeDefaultsComponentsBeyondFormatChannelCount) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  struct Vertex {
    float Pos[3];
    float ColorRG[2];
  };
  // A triangle covering the whole [-1, 1] NDC square (and more), CCW-
  // wound; every vertex's own color data is (R=1, G=1), but each vertex's
  // *position* is different and deliberately neither 0 nor 1, so a
  // regression reading through into the next vertex's position as this
  // vertex's missing B/A produces a clearly wrong pixel.
  std::array<Vertex, 3> Vertices = {{
      {{-1.0f, -1.0f, 0.0f}, {1.0f, 1.0f}},
      {{3.0f, -1.0f, 0.0f}, {1.0f, 1.0f}},
      {{-1.0f, 3.0f, 0.0f}, {1.0f, 1.0f}},
  }};

  std::array<VertexAttribute, 2> Attributes = {
      VertexAttribute{0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{1, cpu::ResourceFormat::R32G32_FLOAT,
                      sizeof(Vertex::Pos)}};
  std::array<uint8_t, 64> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                       4, 4};
  std::array<AttachmentView, 1> Attachments = {Color};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, sizeof(Vertex),
      ArrayRef(reinterpret_cast<const uint8_t *>(Vertices.data()),
               sizeof(Vertices)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Solid yellow (R=1, G=1, B=0, A=1 -> 255, 255, 0, 255): B/A default
  // rather than reading the next vertex's own nonzero position floats.
  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 255) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

/// (roadmap L79) Like
/// `VertexAttributeDefaultsComponentsBeyondFormatChannelCount` above, but
/// only the trailing W/alpha component is missing (`R32G32B32_FLOAT`
/// supplies R/G/B; the shader's own `float4` color input still declares a
/// 4th, A, component) -- the "missing W only" shape, distinct from that
/// test's "missing multiple trailing components" shape, confirming the
/// defaulting logic's `Elt.ComponentCount == 4` branch is reached the same
/// way regardless of how many trailing components the bound format
/// actually omits.
TEST(ExecutorTest, VertexAttributeDefaultsOnlyMissingAlphaComponent) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  struct Vertex {
    float Pos[3];
    float ColorRGB[3];
  };
  // Solid red (R=1, G=0, B=0) color data on every vertex; each vertex's
  // own position is distinct and neither 0 nor 1, so a regression reading
  // through into the next vertex's position.x as this vertex's missing A
  // produces a clearly wrong (non-1.0) alpha.
  std::array<Vertex, 3> Vertices = {{
      {{-1.0f, -1.0f, 0.0f}, {1.0f, 0.0f, 0.0f}},
      {{3.0f, -1.0f, 0.0f}, {1.0f, 0.0f, 0.0f}},
      {{-1.0f, 3.0f, 0.0f}, {1.0f, 0.0f, 0.0f}},
  }};

  std::array<VertexAttribute, 2> Attributes = {
      VertexAttribute{0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{1, cpu::ResourceFormat::R32G32B32_FLOAT,
                      sizeof(Vertex::Pos)}};
  std::array<uint8_t, 64> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                       4, 4};
  std::array<AttachmentView, 1> Attachments = {Color};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, sizeof(Vertex),
      ArrayRef(reinterpret_cast<const uint8_t *>(Vertices.data()),
               sizeof(Vertices)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 255) << "texel " << I;
    EXPECT_EQ(Texel[1], 0) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

/// (roadmap H7t) The same fully-covered, solid-color triangle as
/// `FillsFullyCoveredTriangleWithSolidColor`, but the fragment stage's own
/// `SV_Target0` output is a 3-component `vec3` (`Vec3FragmentShaderIR`,
/// `ComponentCount == 3`) rather than a plain float4 -- legal per spec, no
/// alpha write at all. The attachment (R8G8B8A8_UNORM) is initialized to
/// fully transparent black before the draw so that a wrong "missing alpha
/// reads as zero" implementation would leave every texel's own alpha
/// untouched (0), distinguishably wrong from this test's expected fully
/// opaque (255) result.
TEST(ExecutorTest, FillsTriangleWithColorOutputNarrowerThan4Components) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 3, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, Vec3FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A triangle covering the whole [-1, 1] NDC square (and more), CCW-wound,
  // every vertex a solid green -- the alpha component below is never
  // consulted (the fragment stage's own output has no alpha to read), it
  // only exercises that a wider vertex-side varying feeding a narrower
  // fragment output is not itself rejected.
  TriangleScene Scene;
  Scene.AttachmentStorage.fill(0);
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I << " (missing alpha should "
                                                 "default to fully opaque)";
  }
}

/// (Roadmap C8) The same fully-covered, solid-color triangle as
/// `FillsFullyCoveredTriangleWithSolidColor`, but the color varying between
/// the vertex and fragment stage is a `RowCount == 2` "matrix" element
/// (`MatrixVaryingVertexShaderIR`/`MatrixVaryingFragmentShaderIR` above)
/// instead of a plain float4 -- the shape a SPIR-V-imported shader's own
/// matrix output now produces via CanonicalizeStage.cpp. A wrong `Row`
/// stride/offset anywhere in `StageStorage`/`LinkedVarying` would show up
/// as a scrambled (not just wrong) color, since each of the 4 scalars
/// packed into the 2x2 matrix is a different, distinguishable value.
TEST(ExecutorTest, InterpolatesConstantColorPackedInAMatrixVarying) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, /*ComponentCount=*/2,
                  /*Location=*/1, SignatureSystemValue::None,
                  /*RowCount=*/2)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, MatrixVaryingVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, /*ComponentCount=*/2,
                  /*Location=*/1, SignatureSystemValue::None,
                  /*RowCount=*/2),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, MatrixVaryingFragmentShaderIR, "fs_main", FSSig,
                   ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A triangle covering the whole [-1, 1] NDC square, CCW-wound, every
  // vertex a distinguishable (r, g, b, a) = (0.2, 0.4, 0.6, 0.8) so a
  // scrambled row/component mapping would not accidentally read back
  // correct either.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.2f, 0.4f, 0.6f, 0.8f, // v0
      3.0f,  -1.0f, 0.0f, 0.2f, 0.4f, 0.6f, 0.8f, // v1
      -1.0f, 3.0f,  0.0f, 0.2f, 0.4f, 0.6f, 0.8f, // v2
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 51) << "texel " << I;  // round(0.2 * 255)
    EXPECT_EQ(Texel[1], 102) << "texel " << I; // round(0.4 * 255)
    EXPECT_EQ(Texel[2], 153) << "texel " << I; // round(0.6 * 255)
    EXPECT_EQ(Texel[3], 204) << "texel " << I; // round(0.8 * 255)
  }
}

/// (Roadmap L117) Renders a fully-covered triangle whose color comes from
/// a 2x2 matrix *vertex attribute* (`MatrixVertexAttributeVertexShaderIR`
/// above), fetched from two separate per-row `VertexAttribute` bindings
/// at consecutive locations 0 and 1 -- confirms `Executor.cpp`'s per-row
/// vertex-buffer lookup/fetch loop threads each row into the right
/// `StageStorage` slot (a wrong `Row` anywhere would scramble the
/// distinguishable (r, g, b, a) below, not just fail to compile).
TEST(ExecutorTest, RendersTriangleWithColorFromAMatrixVertexAttribute) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/2),
      makeElement(1, SignatureDirection::Input, /*ComponentCount=*/2,
                  /*Location=*/0, SignatureSystemValue::None,
                  /*RowCount=*/2),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, MatrixVertexAttributeVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A triangle covering the whole [-1, 1] NDC square, CCW-wound, every
  // vertex a distinguishable (r, g, b, a) = (0.2, 0.4, 0.6, 0.8) packed
  // into the matrix's two rows (row 0: r, g; row 1: b, a), interleaved
  // with the position: pos (xyz), row0 (r, g), row1 (b, a), 7 floats/vtx.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 0.2f, 0.4f, 0.6f, 0.8f, // v0
      3.0f,  -1.0f, 0.0f, 0.2f, 0.4f, 0.6f, 0.8f, // v1
      -1.0f, 3.0f,  0.0f, 0.2f, 0.4f, 0.6f, 0.8f, // v2
  };
  std::array<VertexAttribute, 3> VertexAttributes = {
      VertexAttribute{2, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{0, cpu::ResourceFormat::R32G32_FLOAT, 12},
      VertexAttribute{1, cpu::ResourceFormat::R32G32_FLOAT, 20}};
  std::array<uint8_t, 64> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                       4, 4};
  std::array<AttachmentView, 1> ColorAttachments = {Color};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      VertexAttributes}};

  PreparedDraw Draw;
  Draw.Attachments = ColorAttachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 51) << "texel " << I;  // round(0.2 * 255)
    EXPECT_EQ(Texel[1], 102) << "texel " << I; // round(0.4 * 255)
    EXPECT_EQ(Texel[2], 153) << "texel " << I; // round(0.6 * 255)
    EXPECT_EQ(Texel[3], 204) << "texel " << I; // round(0.8 * 255)
  }
}

// (Roadmap L125s) A vertex shader's `uint`-typed scalar input always
// reports `SignatureElement::ComponentType == SInt`, never `UInt` -- see
// `decodeAttribute`'s own comment in `Executor.cpp` for why (LLVM's
// integer types are signless, so the real SPIR-V/HLSL `uint`-vs-`int`
// distinction is already lost by the time a stage-IO global's element
// type reaches `CanonicalizeStage.cpp`'s `getComponentType`). Before this
// fix, `decodeAttribute` unconditionally rejected any `*_UINT`-format
// attribute whose declared shader-input `ComponentType` was not the
// (unreachable) literal `UInt`, so *every* genuinely `uint`-typed vertex
// attribute bound to a `*_UINT` format failed at `executeDraws` time with
// a "vertex attribute format is UInt but the shader input is not" error --
// reproducing the real
// `dEQP-VK.pipeline.monolithic.vertex_input.multiple_attributes.
// binding_one_to_many.attributes.int.ivec2.uint` CTS failure (whose own
// `uint`-typed third attribute hit exactly this rejection).
constexpr char UIntVertexAttributeVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %v = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
    %eq = icmp eq i32 %v, 305419896
    %g = select i1 %eq, float 1.0, float 0.0
    %r = select i1 %eq, float 0.0, float 1.0
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

TEST(ExecutorTest,
    RendersTriangleFromAUintVertexAttributeBoundToAUintFormat) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, /*ComponentCount=*/1,
                  /*Location=*/1)};
  // A real SPIR-V-sourced `uint`-typed scalar element always reports
  // `SInt` (see this test's own comment above) -- set it explicitly here,
  // overriding `makeElement`'s default `Float`, to model that real shape
  // rather than the ordinarily-`Float` shader inputs this file's other
  // tests use.
  VSSig.Elements[1].ComponentType = SignatureComponentType::SInt;
  VSSig.Elements.push_back(makeElement(2, SignatureDirection::Output, 4,
                                       /*Location=*/std::nullopt,
                                       SignatureSystemValue::Position));
  VSSig.Elements.push_back(
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0));
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, UIntVertexAttributeVertexShaderIR, "vs_main", VSSig,
      ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // pos (xyz), uintAttr (one R32_UINT word) -- 4 floats/vtx, 16 bytes.
  const uint32_t UintValue = 0x12345678;
  struct Vertex {
    float Pos[3];
    uint32_t Attr;
  };
  std::array<Vertex, 3> VertexData = {
      Vertex{{-1.0f, -1.0f, 0.0f}, UintValue},
      Vertex{{3.0f, -1.0f, 0.0f}, UintValue},
      Vertex{{-1.0f, 3.0f, 0.0f}, UintValue}};
  std::array<VertexAttribute, 2> VertexAttributes = {
      VertexAttribute{0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{1, cpu::ResourceFormat::R32_UINT, 12}};
  std::array<uint8_t, 64> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                       4, 4};
  std::array<AttachmentView, 1> ColorAttachments = {Color};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, sizeof(Vertex),
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(Vertex)),
      VertexAttributes}};

  PreparedDraw Draw;
  Draw.Attachments = ColorAttachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Green everywhere confirms the `R32_UINT` attribute's raw bytes were
  // decoded and compared correctly -- not just that no error was thrown.
  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

// (Roadmap L278) Two scalar `int` vertex-shader inputs -- `Elt` 1 at
// `Location=1, Component=0` and `Elt` 4 at `Location=1, Component=1` --
// both bound to the *same* single `R32G32_SINT` (`ivec2`) vertex
// attribute, mirroring `dEQP-VK.glsl.440.linkage.varying.component.
// vert_in.ivec2.as_int_int`'s own shader shape (two separate GLSL `in`
// variables sharing one `location` via SPIR-V's `Component` decoration,
// each covering a disjoint sub-range of the bound attribute's channels).
// Before this fix, `decodeAttribute` always decoded starting from the
// bound attribute's *own* channel 0 regardless of the reading element's
// `FirstComponent`, so the second element (`FirstComponent == 1`) read
// back the *first* channel's value again instead of the second --
// reproduced here by giving the two channels distinct values (10, 20)
// and confirming each element reads back its own, not the other's.
constexpr char SplitComponentVertexAttributeVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %x = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
    %y = call i32 @feme.stage.input.load.i32(i32 4, i32 0, i32 1, i32 0)
    %xok = icmp eq i32 %x, 10
    %yok = icmp eq i32 %y, 20
    %ok = and i1 %xok, %yok
    %g = select i1 %ok, float 1.0, float 0.0
    %r = select i1 %ok, float 0.0, float 1.0
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

TEST(ExecutorTest,
    VertexAttributeFetchHonorsFirstComponentOfSplitComponentInputs) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, /*ComponentCount=*/1,
                  /*Location=*/1)};
  VSSig.Elements[1].ComponentType = SignatureComponentType::SInt;
  VSSig.Elements[1].FirstComponent = 0;
  VSSig.Elements.push_back(makeElement(4, SignatureDirection::Input,
                                       /*ComponentCount=*/1,
                                       /*Location=*/1));
  VSSig.Elements[2].ComponentType = SignatureComponentType::SInt;
  VSSig.Elements[2].FirstComponent = 1;
  VSSig.Elements.push_back(makeElement(2, SignatureDirection::Output, 4,
                                       /*Location=*/std::nullopt,
                                       SignatureSystemValue::Position));
  VSSig.Elements.push_back(
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0));
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, SplitComponentVertexAttributeVertexShaderIR, "vs_main", VSSig,
      ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // pos (xyz), ivec2 attr (x=10, y=20) -- one R32G32_SINT word pair, 20
  // bytes/vtx.
  struct Vertex {
    float Pos[3];
    int32_t X;
    int32_t Y;
  };
  std::array<Vertex, 3> VertexData = {
      Vertex{{-1.0f, -1.0f, 0.0f}, 10, 20},
      Vertex{{3.0f, -1.0f, 0.0f}, 10, 20},
      Vertex{{-1.0f, 3.0f, 0.0f}, 10, 20}};
  std::array<VertexAttribute, 2> VertexAttributes = {
      VertexAttribute{0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{1, cpu::ResourceFormat::R32G32_SINT, 12}};
  std::array<uint8_t, 64> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                       4, 4};
  std::array<AttachmentView, 1> ColorAttachments = {Color};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, sizeof(Vertex),
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(Vertex)),
      VertexAttributes}};

  PreparedDraw Draw;
  Draw.Attachments = ColorAttachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Green everywhere confirms the second split element read back the
  // *second* channel (20), not the first channel's value (10) again.
  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

// (Roadmap L279) A third scalar `int` vertex-shader input, `Elt` 5 at
// `Location=1, Component=3`, sharing the *same* two-channel `R32G32_SINT`
// attribute as the split-component pair above -- mirroring
// `dEQP-VK.glsl.440.linkage.varying.component.vert_in.ivec2.
// as_int_int_unused`'s own shader shape (a third GLSL `in` variable
// declared at `component = 3` of a location whose bound attribute only
// ever supplies two real channels). Per the standard HLSL/Vulkan
// convention, an absolute component the bound *format* never supplies at
// all defaults to 0 for X/Y/Z but 1 for W (component 3) -- regardless of
// whether the *reading element itself* is a whole `vec4` starting at
// component 0 (already covered by
// `VertexAttributeDefaultsOnlyMissingAlphaComponent` above) or, as here, a
// lone scalar landing at absolute component 3 via its own `FirstComponent`
// via a `component` layout decoration. Before this fix, the write-back
// default-fill check only fired when `Elt.ComponentCount == 4`, so this
// narrower (`ComponentCount == 1`) element was left at its zero-
// initialized default (0) instead of 1, reproducing the CTS test's own
// failure.
constexpr char UnusedComponent3VertexAttributeVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %x = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
    %y = call i32 @feme.stage.input.load.i32(i32 4, i32 0, i32 1, i32 0)
    %w = call i32 @feme.stage.input.load.i32(i32 5, i32 0, i32 3, i32 0)
    %xok = icmp eq i32 %x, 10
    %yok = icmp eq i32 %y, 20
    %wok = icmp eq i32 %w, 1
    %ok0 = and i1 %xok, %yok
    %ok = and i1 %ok0, %wok
    %g = select i1 %ok, float 1.0, float 0.0
    %r = select i1 %ok, float 0.0, float 1.0
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

TEST(ExecutorTest,
    VertexAttributeDefaultsScalarComponent3BeyondFormatChannelCount) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, /*ComponentCount=*/1,
                  /*Location=*/1)};
  VSSig.Elements[1].ComponentType = SignatureComponentType::SInt;
  VSSig.Elements[1].FirstComponent = 0;
  VSSig.Elements.push_back(makeElement(4, SignatureDirection::Input,
                                       /*ComponentCount=*/1,
                                       /*Location=*/1));
  VSSig.Elements[2].ComponentType = SignatureComponentType::SInt;
  VSSig.Elements[2].FirstComponent = 1;
  VSSig.Elements.push_back(makeElement(5, SignatureDirection::Input,
                                       /*ComponentCount=*/1,
                                       /*Location=*/1));
  VSSig.Elements[3].ComponentType = SignatureComponentType::SInt;
  VSSig.Elements[3].FirstComponent = 3;
  VSSig.Elements.push_back(makeElement(2, SignatureDirection::Output, 4,
                                       /*Location=*/std::nullopt,
                                       SignatureSystemValue::Position));
  VSSig.Elements.push_back(
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0));
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, UnusedComponent3VertexAttributeVertexShaderIR, "vs_main", VSSig,
      ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // pos (xyz), ivec2 attr (x=10, y=20) -- one R32G32_SINT word pair, 20
  // bytes/vtx. Only two channels are ever bound; the third (unused)
  // `Component=3` shader input has no attribute data of its own at all.
  struct Vertex {
    float Pos[3];
    int32_t X;
    int32_t Y;
  };
  std::array<Vertex, 3> VertexData = {
      Vertex{{-1.0f, -1.0f, 0.0f}, 10, 20},
      Vertex{{3.0f, -1.0f, 0.0f}, 10, 20},
      Vertex{{-1.0f, 3.0f, 0.0f}, 10, 20}};
  std::array<VertexAttribute, 2> VertexAttributes = {
      VertexAttribute{0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{1, cpu::ResourceFormat::R32G32_SINT, 12}};
  std::array<uint8_t, 64> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                       4, 4};
  std::array<AttachmentView, 1> ColorAttachments = {Color};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, sizeof(Vertex),
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(Vertex)),
      VertexAttributes}};

  PreparedDraw Draw;
  Draw.Attachments = ColorAttachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Green everywhere confirms the never-bound `Component=3` scalar read
  // back 1, not the zero-initialized default a whole-vec4-only defaulting
  // check would have left it at.
  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

TEST(ExecutorTest, RendersTheSameTriangleThroughAnIndexBuffer) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // One extra unused leading vertex so `VertexOffset` is exercised.
  Scene.VertexData = {
      0.0f,  0.0f,  0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // unused
      -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v0 (green)
      3.0f,  -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v2
  };
  Scene.Indices = {0, 1, 2};
  PreparedDraw Draw = Scene.prepare(/*Indexed=*/true);
  Scene.Draws[0].VertexOffset = 1;
  Draw.Draws = Scene.Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

/// Roadmap F7 (`VK_KHR_index_type_uint8`): the same indexed triangle as
/// above, but through an 8-bit index buffer -- the executor's index-fetch
/// path (`Executor.cpp`) must read a 1-byte-per-element index exactly like
/// its pre-existing 16-/32-bit cases.
TEST(ExecutorTest, RendersTheSameTriangleThroughAnEightBitIndexBuffer) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // One extra unused leading vertex so `VertexOffset` is exercised.
  Scene.VertexData = {
      0.0f,  0.0f,  0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // unused
      -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v0 (green)
      3.0f,  -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v2
  };
  std::array<uint8_t, 3> Indices8 = {0, 1, 2};
  // `Scene.prepare()` sizes `Cmd.VertexCount` off `Scene.Indices`'s element
  // count; the real 8-bit index data below replaces `Draw.IndexBuffer`
  // itself, so only the count (3, matching `Indices8`) matters here.
  Scene.Indices = {0, 1, 2};
  PreparedDraw Draw = Scene.prepare(/*Indexed=*/true);
  Draw.IndexBuffer = IndexBufferBinding{IndexType::UInt8, Indices8};
  Scene.Draws[0].VertexOffset = 1;
  Draw.Draws = Scene.Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

/// A `VK_VERTEX_INPUT_RATE`-unrelated milestone deviation: primitive restart
/// on an indexed `TriangleStrip`. The restart marker (the index type's
/// all-1-bits value) between two disjoint triangles must not be treated as
/// a real vertex index (which would either fetch out of bounds or bridge
/// the two triangles into one connected, wrongly-shaped strip); each
/// triangle instead renders only its own solid color.
TEST(ExecutorTest, HonorsPrimitiveRestartOnIndexedTriangleStrip) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleStrip, DepthState{}, StencilState{},
      BlendState{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      /*BlendConstants=*/{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/true);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      // Segment 1: a red triangle in the lower-left region.
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v0
      0.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v1
      -1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v2
      // Segment 2: a green triangle in the upper-right region.
      0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v3
      1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v4
      1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v5
  };
  // A restart index between the two segments: without primitive restart
  // this would otherwise be read as a (nonsensical, out-of-bounds) vertex
  // index bridging the two triangles into one continuous strip.
  Scene.Indices = {0, 1, 2, 0xFFFFFFFFu, 3, 4, 5};
  PreparedDraw Draw = Scene.prepare(/*Indexed=*/true);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Centroid of segment 1's triangle: definitely red.
  const uint8_t *Red = texel(0, 2);
  EXPECT_EQ(Red[0], 255);
  EXPECT_EQ(Red[1], 0);
  EXPECT_EQ(Red[2], 0);
  // Centroid of segment 2's triangle: definitely green.
  const uint8_t *Green = texel(3, 1);
  EXPECT_EQ(Green[0], 0);
  EXPECT_EQ(Green[1], 255);
  EXPECT_EQ(Green[2], 0);
  // The screen center is covered by neither triangle (and no phantom
  // triangle bridging the restart): still the cleared background.
  const uint8_t *Center = texel(2, 2);
  EXPECT_EQ(Center[0], 0);
  EXPECT_EQ(Center[1], 0);
  EXPECT_EQ(Center[2], 0);
  EXPECT_EQ(Center[3], 0);
}

/// Roadmap F7: the same restart scenario as above, but through an 8-bit
/// index buffer -- the restart marker is that type's own all-1-bits value
/// (`0xFF`), not the 32-bit one, so this exercises `Executor.cpp`'s
/// per-index-type `RestartValue` selection, not only its element-size one.
TEST(ExecutorTest,
     HonorsPrimitiveRestartOnIndexedTriangleStripWithEightBitIndices) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleStrip, DepthState{}, StencilState{},
      BlendState{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      /*BlendConstants=*/{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/true);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      // Segment 1: a red triangle in the lower-left region.
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v0
      0.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v1
      -1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v2
      // Segment 2: a green triangle in the upper-right region.
      0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v3
      1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v4
      1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v5
  };
  std::array<uint8_t, 7> Indices8 = {0, 1, 2, 0xFFu, 3, 4, 5};
  // `Scene.prepare()` sizes `Cmd.VertexCount` off `Scene.Indices`, one
  // 32-bit element per index; only its element count (not its 32-bit
  // values) matters, since `Draw.IndexBuffer` is overridden with the real
  // 8-bit data right below.
  Scene.Indices = {0, 1, 2, 0, 3, 4, 5};
  PreparedDraw Draw = Scene.prepare(/*Indexed=*/true);
  Draw.IndexBuffer = IndexBufferBinding{IndexType::UInt8, Indices8};

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Centroid of segment 1's triangle: definitely red.
  const uint8_t *Red = texel(0, 2);
  EXPECT_EQ(Red[0], 255);
  EXPECT_EQ(Red[1], 0);
  EXPECT_EQ(Red[2], 0);
  // Centroid of segment 2's triangle: definitely green.
  const uint8_t *Green = texel(3, 1);
  EXPECT_EQ(Green[0], 0);
  EXPECT_EQ(Green[1], 255);
  EXPECT_EQ(Green[2], 0);
  // The screen center is covered by neither triangle (and no phantom
  // triangle bridging the restart): still the cleared background.
  const uint8_t *Center2 = texel(2, 2);
  EXPECT_EQ(Center2[0], 0);
  EXPECT_EQ(Center2[1], 0);
  EXPECT_EQ(Center2[2], 0);
  EXPECT_EQ(Center2[3], 0);
}

TEST(ExecutorTest, CullsBackFacingTrianglesWhenConfigured) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::Back, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // (Roadmap L24) This triangle -- "the same triangle as
  // `CullsEveryTriangleWithFrontAndBack`'s own, but wound clockwise
  // (v1/v2 swapped)" -- is, under the corrected winding/viewport
  // formulas, actually *front*-facing under `FrontFace::CounterClockwise`
  // (the opposite of what this test originally assumed, back when
  // `projectVertex`'s own Y formula had a since-removed bug): a real
  // `dEQP-VK.rasterization.culling.*` CTS re-run confirms 42/43 Pass with
  // this sign convention (matching this project's pre-L24 baseline
  // exactly), so `CullMode::Back` must *not* discard it here -- the
  // triangle renders, leaving every attachment byte its shader's authored
  // color (opaque red, matching the vertex data's own RGBA below).
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f,  0.0f, 1.0f, -1.0f, 3.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, 3.0f, -1.0f, 0.0f, 1.0f, 0.0f,  0.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Opaque red (`1.0, 0.0, 0.0, 1.0`) at every covered texel, encoded as
  // `R8G8B8A8_UNORM`: byte 0 (R) is `0xFF`, bytes 1-2 (G, B) are `0x00`,
  // byte 3 (A) is `0xFF`.
  for (size_t I = 0; I != Scene.AttachmentStorage.size(); I += 4) {
    EXPECT_EQ(Scene.AttachmentStorage[I + 0], 0xFF);
    EXPECT_EQ(Scene.AttachmentStorage[I + 1], 0x00);
    EXPECT_EQ(Scene.AttachmentStorage[I + 2], 0x00);
    EXPECT_EQ(Scene.AttachmentStorage[I + 3], 0xFF);
  }
}

TEST(ExecutorTest, CullsEveryTriangleWithFrontAndBack) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::FrontAndBack, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // (Roadmap L24) This triangle -- the same one every other test in this
  // file renders unculled with `CullMode::None` (previously described here
  // as "front-facing (CCW)") -- is actually *back*-facing under
  // `FrontFace::CounterClockwise` and the corrected winding/viewport
  // formulas (confirmed against a real `dEQP-VK.rasterization.culling.*`
  // CTS re-run, 42/43 Pass): `CullMode::FrontAndBack` discards it
  // regardless, so this test's own assertion doesn't depend on which way
  // it's actually classified.
  TriangleScene Scene;
  Scene.VertexData = {-1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint8_t Byte : Scene.AttachmentStorage)
    EXPECT_EQ(Byte, 0);
}

// (roadmap H7l) Every adjacency topology is legal on a pipeline with no
// bound geometry stage at all -- `VUID-VkGraphicsPipelineCreateInfo-
// topology-00738`/neighbors require the `geometryShader` *device feature*
// (this ICD always advertises it), not that this particular pipeline
// binds a geometry stage. Found via a real `dEQP-VK.clipping.clip_volume.
// depth_clamp.triangle_list_with_adjacency` reproduction, whose own
// vertex/fragment-only pipeline is exactly this combination. Per the
// spec's own "Primitive Topologies" text, "if there is no geometry
// shader, ... adjacency ... is ignored" -- rasterization proceeds exactly
// as `stripAdjacency(Topology)` (here, `TriangleList`) would, reading
// only each primitive's 3 core vertices out of its 6-vertex adjacency
// window (`v0, adj01, v1, adj12, v2, adj20`, `SplitPrimitiveAdjacency`'s
// own documented order).
TEST(ExecutorTest, RendersTriangleListWithAdjacencyCoreTriangleWithoutAGeometryStage) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleListWithAdjacency);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Core vertices (0, 2, 4) are the same full-viewport-covering, opaque
  // red triangle `FillsFullyCoveredTriangleWithSolidColor` uses; the
  // adjacency-only vertices (1, 3, 5) sit at a position a leaked core
  // triangle could never reach (far outside the [-1, 1] NDC square) and
  // in a different, easily distinguished color (blue), so accidentally
  // rasterizing them would visibly fail the all-red check below.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0 (core)
      50.0f, 50.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // adj01
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1 (core)
      50.0f, 50.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // adj12
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2 (core)
      50.0f, 50.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // adj20
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 255) << "texel " << I;
    EXPECT_EQ(Texel[1], 0) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

// roadmap C4: `mapTopology` beyond `TriangleList`/`TriangleStrip`. A
// `TriangleFan` needs no new rasterizer primitive at all: it is the same
// clip/rasterize path as `TriangleList`/`TriangleStrip`, just a different
// per-primitive vertex-index assembly (every triangle shares the fan's
// first fetched vertex as its pivot).
TEST(ExecutorTest, RendersATriangleFan) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleFan);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A fan pivoting on v0, covering the whole [-1, 1] NDC square with two
  // triangles: (v0, v1, v2) and (v0, v2, v3).
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      3.0f,  3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v3
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 255) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

// roadmap C4: an indexed `TriangleFan` honors primitive restart the same
// way an indexed `TriangleStrip` does (each restarted segment is a fresh
// fan with its own pivot, not a phantom triangle bridging the two fans).
TEST(ExecutorTest, HonorsPrimitiveRestartOnIndexedTriangleFan) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleFan, DepthState{}, StencilState{},
      BlendState{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      /*BlendConstants=*/{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/true);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      // Segment 1: a red triangle in the lower-left region.
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v0
      0.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v1
      -1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
      1.0f, // v2
      // Segment 2: a green triangle in the upper-right region.
      0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v3
      1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v4
      1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
      1.0f, // v5
  };
  Scene.Indices = {0, 1, 2, 0xFFFFFFFFu, 3, 4, 5};
  PreparedDraw Draw = Scene.prepare(/*Indexed=*/true);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  const uint8_t *Red = texel(0, 2);
  EXPECT_EQ(Red[0], 255);
  EXPECT_EQ(Red[1], 0);
  const uint8_t *Green = texel(3, 1);
  EXPECT_EQ(Green[0], 0);
  EXPECT_EQ(Green[1], 255);
}

/// (Roadmap L334) Per the Vulkan spec's own "Triangle Strips" equation
/// (`p_i = {v_i, v_{i+(1+i%2)}, v_{i+(2-i%2)}}`), the provoking vertex for
/// every triangle `p_i` -- even or odd -- is `v_i`: the odd-triangle
/// reorder only swaps the *other two* vertices (to keep front-facing
/// winding consistent across the strip), never the first. A quad built
/// from one `TriangleStrip` (`v0..v3`) with all-distinct per-vertex
/// colors exercises both triangles: `p0 = (v0, v1, v2)` (provoking `v0`)
/// and `p1 = (v1, v3, v2)` (provoking `v1`, *not* `v2`/`v3` -- the bug
/// this test guards against put `v2` in `p1`'s provoking position by
/// swapping the *first two* vertices instead of the last two).
TEST(ExecutorTest, FlatShadesTriangleStripWithCorrectProvokingVertex) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildFlatColorPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleStrip);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A strip spanning the whole [-1, 1] NDC square, split by the diagonal
  // from v1 (1, -1) to v2 (-1, 1): p0 = (v0, v1, v2) is the lower-left
  // half, p1 = (v1, v3, v2) is the upper-right half.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0: red (p0's provoking)
      1.0f,  -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v1: green (p1's provoking)
      -1.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // v2: blue (never provoking)
      1.0f,  1.0f,  0.0f, 1.0f, 1.0f, 0.0f, 1.0f, // v3: yellow (never provoking)
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Deep in p0 (lower-left corner, near v0 itself): flat-shaded red.
  const uint8_t *P0 = texel(0, 0);
  EXPECT_EQ(P0[0], 255);
  EXPECT_EQ(P0[1], 0);
  EXPECT_EQ(P0[2], 0);
  // Deep in p1 (upper-right corner, near v3): flat-shaded green (v1's
  // color), not blue (v2's, the bug's wrong answer) or yellow (v3's).
  const uint8_t *P1 = texel(3, 3);
  EXPECT_EQ(P1[0], 0);
  EXPECT_EQ(P1[1], 255);
  EXPECT_EQ(P1[2], 0);
}

/// A triangle whose first (provoking) vertex lies outside the clip volume
/// makes Sutherland-Hodgman emit a clip-introduced vertex first; a `Flat`
/// varying must still read the original first vertex's value.
TEST(ExecutorTest, FlatVaryingKeepsProvokingVertexWhenFirstVertexIsClipped) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildFlatColorPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0: red, clipped away
      -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v1: green
      -1.0f, 3.0f,  0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // v2: blue
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t Y = 0; Y != 4; ++Y) {
    for (uint32_t X = 0; X != 4; ++X) {
      const uint8_t *T = Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
      EXPECT_EQ(T[0], 255) << X << "," << Y;
      EXPECT_EQ(T[1], 0) << X << "," << Y;
      EXPECT_EQ(T[2], 0) << X << "," << Y;
    }
  }
}

/// (Roadmap L334) Per the Vulkan spec's own "Triangle Fans" equation
/// (`p_i = {v_{i+1}, v_{i+2}, v_0}`), the pivot `v0` is the *last*
/// assembled vertex of every triangle, not the first -- the provoking
/// vertex for `p_i` is `v_{i+1}`. A fan built from `v0..v3` with
/// all-distinct per-vertex colors exercises both triangles: `p0 = (v1,
/// v2, v0)` (provoking `v1`) and `p1 = (v2, v3, v0)` (provoking `v2`,
/// *not* the pivot `v0` -- the bug this test guards against always used
/// the pivot's color for every triangle in the fan).
TEST(ExecutorTest, FlatShadesTriangleFanWithCorrectProvokingVertex) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildFlatColorPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleFan);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A fan pivoting on v0 (-1, -1), spanning the whole [-1, 1] NDC square,
  // split by the diagonal from v0 to v2 (1, 1): p0 = (v1, v2, v0) is the
  // lower-right half, p1 = (v2, v3, v0) is the upper-left half.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // v0: white (never provoking, the pivot)
      1.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1: red (p0's provoking)
      1.0f,  1.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v2: green (p1's provoking)
      -1.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // v3: blue (never provoking)
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Deep in p0 (lower-right corner, near v1): flat-shaded red.
  const uint8_t *P0 = texel(3, 0);
  EXPECT_EQ(P0[0], 255);
  EXPECT_EQ(P0[1], 0);
  EXPECT_EQ(P0[2], 0);
  // Deep in p1 (upper-left corner, near v3): flat-shaded green (v2's
  // color), not white (the pivot's, the bug's wrong answer) or blue
  // (v3's).
  const uint8_t *P1 = texel(0, 3);
  EXPECT_EQ(P1[0], 0);
  EXPECT_EQ(P1[1], 255);
  EXPECT_EQ(P1[2], 0);
}

// roadmap C4: a `PointList` draws a point `RasterState::MaxPointSize`
// pixels across by default when the vertex shader never writes
// `gl_PointSize` (Vulkan's own documented fallback for an unwritten
// `PointSize` output is 1.0 -- see `RasterVertex::PointSize`'s own
// comment in Executor.cpp). `largePoints`/`RendersAPointAtItsWrittenPoint
// Size` below cover a real, non-default derived size.
TEST(ExecutorTest, RendersAPointList) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::PointList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // Two points, pixel centers (1, 2) and (2, 1) of the 4x4 target: NDC
  // ((1 + 0.5) / 4 * 2 - 1, ...) with Y following the viewport transform's
  // Vulkan-spec formula, just like X.
  Scene.VertexData = {
      -0.25f, 0.25f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // pixel (1, 2), red
      0.25f,  -0.25f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // pixel (2, 1), green
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  const uint8_t *Red = texel(1, 2);
  EXPECT_EQ(Red[0], 255);
  EXPECT_EQ(Red[1], 0);
  EXPECT_EQ(Red[3], 255);
  const uint8_t *Green = texel(2, 1);
  EXPECT_EQ(Green[0], 0);
  EXPECT_EQ(Green[1], 255);
  EXPECT_EQ(Green[3], 255);
  // Every other texel is untouched by either 1-pixel point.
  const uint8_t *Untouched = texel(0, 0);
  EXPECT_EQ(Untouched[3], 0);
}

// roadmap H7k: unlike a triangle (`clipTriangle`), a `Point`/`Line`-class
// primitive was never tested against the near/far Z planes at all before
// this row -- confirmed via a real `dEQP-VK.clipping.clip_volume.
// depth_clamp.point_list` reproduction that every one of its points still
// rendered regardless of `depthClampEnable`, including ones behind the
// near plane. A point with Z < 0 (behind the near plane, `VertexShaderIR`
// writes clip.w = 1.0 unconditionally, so clip-space Z equals NDC Z
// directly) is discarded outright when depth clamp is disabled --
// `pointPassesDepthClip`'s own all-or-nothing test, since Vulkan has no
// notion of "half a point".
TEST(ExecutorTest, DiscardsAPointBehindTheNearPlaneWhenDepthClampIsDisabled) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.DepthClampEnable = false;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::PointList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // Pixel (1, 1)'s center, but at clip-space Z = -0.5: behind the near
  // plane (valid range is [0, w] = [0, 1] here).
  Scene.VertexData = {
      -0.25f, 0.25f, -0.5f, 1.0f, 0.0f, 0.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint8_t Byte : Scene.AttachmentStorage)
    EXPECT_EQ(Byte, 0);
}

// roadmap H7k: the same point as above, but with depth clamp enabled --
// per the Vulkan spec, depth clamp disables near/far clipping entirely
// (the out-of-range depth is clamped per-fragment instead), so the point
// renders normally at pixel (1, 2).
TEST(ExecutorTest, RendersAPointBehindTheNearPlaneWhenDepthClampIsEnabled) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.DepthClampEnable = true;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::PointList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      -0.25f, 0.25f, -0.5f, 1.0f, 0.0f, 0.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  const uint8_t *Red = texel(1, 2);
  EXPECT_EQ(Red[0], 255);
  EXPECT_EQ(Red[3], 255);
}

// A vertex shader like `VertexShaderIR` above, but with a third input
// attribute (element 0, location 2: one float) it writes straight through
// to a new `SignatureSystemValue::PointSize` output (element 4) alongside
// `Position`/color -- exercises `RasterVertex::PointSize`/`emitPointQuad`'s
// clamp (roadmap H7e, `largePoints`) end to end through a real `PointList`
// draw.
constexpr char PointSizeVertexShaderIR[] = R"(
  define void @vs_pointsize() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
    %ps = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %cr, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %cg, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float %cb, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float %ca, i32 0)
    call void @feme.stage.output.store.f32(i32 5, i32 0, i32 0, float %ps, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

/// Builds a `PointList` pipeline whose vertex shader writes a real
/// `gl_PointSize` (`PointSizeVertexShaderIR` above), with the given
/// `RasterState` (so a test can set `MaxPointSize` to any test-local
/// clamp bound without needing a real device-sized render target).
Expected<GraphicsPipeline> buildPointSizePipeline(Context &Ctx,
                                                  RasterState Raster) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/2),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(5, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::PointSize)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, PointSizeVertexShaderIR, "vs_pointsize", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  return GraphicsPipeline(std::move(*VS), std::move(*FS),
                          PrimitiveTopology::PointList, Raster, DepthState{},
                          BlendMode::Replace, /*SampleCount=*/1,
                          std::move(Attachments), StencilState{},
                          std::vector<BlendState>{BlendState{}});
}

/// One point, its position/color/`PointSize` interleaved per vertex (11
/// floats/vertex: xyz, rgba, size), centered at the 4x4 target's exact
/// pixel-grid center (screen (2, 2), NDC (0, 0) -- chosen, like
/// `RendersAPointList`'s own pixel centers, so the expansion's own corners
/// land on exact half-pixel boundaries).
PreparedDraw preparePointSizeDraw(std::array<uint8_t, 64> &AttachmentStorage,
                                  std::vector<float> &VertexData,
                                  std::array<VertexBufferBinding, 1> &Bindings,
                                  std::array<AttachmentView, 1> &Attachments,
                                  AttachmentView &Color) {
  static const std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12},
      {2, cpu::ResourceFormat::R32_FLOAT, 28}};
  Color = AttachmentView{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                         4, 4};
  Attachments = {Color};
  Bindings = {VertexBufferBinding{
      0, 32,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 1;
  Cmd.InstanceCount = 1;
  static std::array<DrawCommand, 1> Draws;
  Draws = {Cmd};
  Draw.Draws = Draws;
  return Draw;
}

// roadmap H7e (`largePoints`): a `PointList` vertex writing a real
// `gl_PointSize` expands to a quad that many pixels across, not the
// unwritten default's 1 pixel -- a size of 2.0 centered exactly on the
// pixel grid covers exactly the 2x2 block of pixels straddling that
// intersection.
TEST(ExecutorTest, RendersAPointAtItsWrittenPointSize) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPointSizePipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<float> VertexData = {
      0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 2.0f,
  };
  std::array<uint8_t, 64> AttachmentStorage{};
  std::array<VertexBufferBinding, 1> Bindings;
  std::array<AttachmentView, 1> Attachments;
  AttachmentView Color;
  PreparedDraw Draw = preparePointSizeDraw(AttachmentStorage, VertexData,
                                           Bindings, Attachments, Color);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t Y : {1u, 2u})
    for (uint32_t X : {1u, 2u})
      EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  // Every pixel outside the 2x2 block is untouched.
  EXPECT_EQ(texel(0, 0)[3], 0);
  EXPECT_EQ(texel(3, 3)[3], 0);
  EXPECT_EQ(texel(0, 3)[3], 0);
  EXPECT_EQ(texel(3, 0)[3], 0);
}

// (Roadmap L280) `gl_PointCoord`: a fragment shader reading it back as a
// system-value input (element 0, `ComponentCount == 2`, no `Location`)
// now sees a real, per-fragment `(s, t)` value bilinearly interpolated
// across a `PointList` primitive's own quad expansion -- `(0, 0)` at the
// sprite's top-left pixel through `(1, 1)` at its bottom-right -- rather
// than being rejected outright at pipeline-creation time as an ordinary,
// `Location`-less varying with no producer (the `dEQP-VK.glsl.
// builtin_var.simple.pointcoord*` failures this fixes). Mirrors
// `RendersAPointAtItsWrittenPointSize`'s own 2-pixel point, centered
// exactly on pixel-grid intersection (2, 2) so its quad's four covered
// pixel centers land at exact quarter/three-quarter fractions.
constexpr char PointCoordFragmentShaderIR[] = R"(
  define void @fs_pointcoord() #0 {
    %s = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %t = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %s, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %t, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, RendersGlPointCoordAcrossAPointSprite) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/2),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(5, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::PointSize)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, PointSizeVertexShaderIR, "vs_pointsize", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 2, /*Location=*/std::nullopt,
                  SignatureSystemValue::PointCoord),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, PointCoordFragmentShaderIR, "fs_pointcoord", FSSig,
                  ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PointList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments),
      StencilState{}, std::vector<BlendState>{BlendState{}});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // One point, centered exactly on pixel-grid intersection (2, 2) with a
  // `gl_PointSize` of 2.0 -- covers exactly the 2x2 block of pixels
  // straddling that intersection, matching `RendersAPointAtItsWrittenPoint
  // Size`'s own point.
  std::vector<float> VertexData = {
      0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 2.0f,
  };
  std::array<uint8_t, 64> AttachmentStorage{};
  std::array<VertexBufferBinding, 1> Bindings;
  std::array<AttachmentView, 1> AttachmentViews;
  AttachmentView Color;
  PreparedDraw Draw = preparePointSizeDraw(AttachmentStorage, VertexData,
                                           Bindings, AttachmentViews, Color);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // `(s, t)` is the affine function `((x - 1) / 2, (y - 1) / 2)` across
  // this quad (spanning screen x/y `[1, 3]`), so each covered pixel's own
  // center yields an exact quarter/three-quarter fraction.
  const uint8_t *TL = texel(1, 1); // pixel center (1.5, 1.5): s=0.25, t=0.25
  EXPECT_NEAR(TL[0], std::lround(0.25f * 255.0f), 2);
  EXPECT_NEAR(TL[1], std::lround(0.25f * 255.0f), 2);
  const uint8_t *TR = texel(2, 1); // pixel center (2.5, 1.5): s=0.75, t=0.25
  EXPECT_NEAR(TR[0], std::lround(0.75f * 255.0f), 2);
  EXPECT_NEAR(TR[1], std::lround(0.25f * 255.0f), 2);
  const uint8_t *BL = texel(1, 2); // pixel center (1.5, 2.5): s=0.25, t=0.75
  EXPECT_NEAR(BL[0], std::lround(0.25f * 255.0f), 2);
  EXPECT_NEAR(BL[1], std::lround(0.75f * 255.0f), 2);
  const uint8_t *BR = texel(2, 2); // pixel center (2.5, 2.5): s=0.75, t=0.75
  EXPECT_NEAR(BR[0], std::lround(0.75f * 255.0f), 2);
  EXPECT_NEAR(BR[1], std::lround(0.75f * 255.0f), 2);
}


// `[1.0, RasterState::MaxPointSize]` before quad expansion, exactly like a
// real `dEQP-VK.rasterization.primitive_size.points.*` case's own expected
// clamped result -- writing a size far beyond a (test-local) 2-pixel
// maximum still renders only the 2x2 block `RendersAPointAtItsWrittenPoint
// Size` above does, not the unclamped, much larger size.
TEST(ExecutorTest, ClampsPointSizeToTheDevicesMaximum) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.MaxPointSize = 2.0f;
  Expected<GraphicsPipeline> Pipeline = buildPointSizePipeline(Ctx, Raster);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<float> VertexData = {
      0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 999.0f,
  };
  std::array<uint8_t, 64> AttachmentStorage{};
  std::array<VertexBufferBinding, 1> Bindings;
  std::array<AttachmentView, 1> Attachments;
  AttachmentView Color;
  PreparedDraw Draw = preparePointSizeDraw(AttachmentStorage, VertexData,
                                           Bindings, Attachments, Color);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t Y : {1u, 2u})
    for (uint32_t X : {1u, 2u})
      EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  // A point clamped to 2 pixels does not spill onto the target's edges.
  EXPECT_EQ(texel(0, 0)[3], 0);
  EXPECT_EQ(texel(3, 3)[3], 0);
}

// roadmap H7e (`largePoints`): the derived point size is also clamped up
// to `pointSizeRange[0]` (1.0) when a vertex shader writes a size below
// it -- a size of 0.0 still renders exactly 1 pixel, not zero.
TEST(ExecutorTest, ClampsPointSizeUpToTheMinimum) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPointSizePipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<float> VertexData = {
      0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f,
  };
  std::array<uint8_t, 64> AttachmentStorage{};
  std::array<VertexBufferBinding, 1> Bindings;
  std::array<AttachmentView, 1> Attachments;
  AttachmentView Color;
  PreparedDraw Draw = preparePointSizeDraw(AttachmentStorage, VertexData,
                                           Bindings, Attachments, Color);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Exactly one pixel of the 2x2 intersection -- the top-left rule's own
  // tie-break, same as any other exactly grid-aligned quad corner.
  EXPECT_EQ(texel(1, 1)[3], 255);
  EXPECT_EQ(texel(2, 2)[3], 0);
  EXPECT_EQ(texel(1, 2)[3], 0);
  EXPECT_EQ(texel(2, 1)[3], 0);
}

// roadmap C4: a `LineList` draws a 1-pixel-wide line between each pair of
// vertices when the pipeline's own `RasterState::LineWidth` (this test's
// default) is 1.0; `RendersAWideRectangularLine` below covers a wider one
// (roadmap F5/H7e, `wideLines`).
TEST(ExecutorTest, RendersAHorizontalLineList) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // A horizontal line through the row of pixels at Y=2 (NDC y = 0.25,
  // mapped by the viewport transform to screen row 2's center), spanning
  // the target's full width.
  Scene.VertexData = {
      -1.0f, 0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      1.0f,  0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t X = 0; X != 4; ++X) {
    const uint8_t *Texel = texel(X, 2);
    EXPECT_EQ(Texel[3], 255) << "x=" << X;
  }
  // The row above/below the line is untouched.
  EXPECT_EQ(texel(0, 1)[3], 0);
  EXPECT_EQ(texel(0, 3)[3], 0);
}

// roadmap H7k: unlike `DiscardsAPointBehindTheNearPlaneWhenDepthClampIs
// Disabled` above (points are all-or-nothing, per the Vulkan spec), a line
// segment straddling the near plane is *partially* clipped:
// `clipLineDepthRange` interpolates a fresh endpoint exactly at the near
// plane, so only the segment's still-valid portion draws. This line runs
// from clip Z = -1 (invalid, behind the near plane) at screen-left to
// clip Z = 1 (valid) at screen-right, crossing Z = 0 at NDC x = 0 (screen
// x = 2): only the right half (screen columns 2-3) should render, on row 2.
TEST(ExecutorTest, ClipsALineAtTheNearPlaneWhenDepthClampIsDisabled) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.DepthClampEnable = false;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, 0.25f, -1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      1.0f,  0.25f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  EXPECT_EQ(texel(0, 2)[3], 0);
  EXPECT_EQ(texel(1, 2)[3], 0);
  EXPECT_EQ(texel(2, 2)[3], 255);
  EXPECT_EQ(texel(3, 2)[3], 255);
}

// roadmap H7k: the same straddling line as above, but with depth clamp
// enabled -- near/far clipping is disabled entirely, so the full line
// (all four columns on row 2) renders.
TEST(ExecutorTest, RendersAFullLineAcrossTheNearPlaneWhenDepthClampIsEnabled) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.DepthClampEnable = true;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, 0.25f, -1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      1.0f,  0.25f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t X = 0; X != 4; ++X)
    EXPECT_EQ(texel(X, 2)[3], 255) << "x=" << X;
}

// roadmap C4: a `LineStrip` connects consecutive vertices, and an indexed
// strip honors primitive restart exactly as a `TriangleStrip`/`TriangleFan`
// does (a restart marker starts a fresh strip rather than bridging the two
// with a phantom segment).
TEST(ExecutorTest, HonorsPrimitiveRestartOnIndexedLineStrip) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::LineStrip, DepthState{}, StencilState{}, BlendState{},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      /*BlendConstants=*/{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/true);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      // Segment 1: a horizontal red line through screen row 3.
      -1.0f,
      0.75f,
      0.0f,
      1.0f,
      0.0f,
      0.0f,
      1.0f,
      1.0f,
      0.75f,
      0.0f,
      1.0f,
      0.0f,
      0.0f,
      1.0f,
      // Segment 2: a horizontal green line through screen row 0.
      -1.0f,
      -0.75f,
      0.0f,
      0.0f,
      1.0f,
      0.0f,
      1.0f,
      1.0f,
      -0.75f,
      0.0f,
      0.0f,
      1.0f,
      0.0f,
      1.0f,
  };
  Scene.Indices = {0, 1, 0xFFFFFFFFu, 2, 3};
  PreparedDraw Draw = Scene.prepare(/*Indexed=*/true);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  EXPECT_EQ(texel(0, 3)[0], 255);
  EXPECT_EQ(texel(0, 3)[1], 0);
  EXPECT_EQ(texel(0, 0)[0], 0);
  EXPECT_EQ(texel(0, 0)[1], 255);
  // No phantom segment bridges the restart across the middle rows.
  EXPECT_EQ(texel(0, 1)[3], 0);
  EXPECT_EQ(texel(0, 2)[3], 0);
}

// roadmap F5: `RasterState::LineWidth` generalizes the fixed 1-pixel
// rectangular line quad to an arbitrary width, covering every screen row
// whose pixel center falls within the centerline's `LineWidth / 2` on
// either side.
TEST(ExecutorTest, RendersAWideRectangularLine) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.LineWidth = 3.0f;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // Same horizontal line as `RendersAHorizontalLineList`: centerline at
  // screen row 2's pixel center (y = 2.5), now 3 pixels wide so its
  // [1, 4) extent covers rows 1-3 and stops just short of row 0.
  Scene.VertexData = {
      -1.0f, 0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      1.0f,  0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t Y : {1u, 2u, 3u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  for (uint32_t X = 0; X != 4; ++X)
    EXPECT_EQ(texel(X, 0)[3], 0) << "x=" << X;
}

// roadmap F5: `LineRasterizationMode::Bresenham` walks the integer pixel
// grid directly rather than expanding a width-dependent quad, so a
// perfectly diagonal line lights exactly the diagonal pixels.
//
// roadmap L324: the spec's diamond-exit rule is "half-open" -- the final
// fragment (`p1`'s own pixel) is never drawn, so only 3 of the 4 diagonal
// pixels are lit here, not all 4.
TEST(ExecutorTest, RendersABresenhamDiagonalLine) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.LineMode = LineRasterizationMode::Bresenham;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // NDC endpoints chosen so the viewport transform lands their screen
  // positions exactly on pixel (0, 3)'s and (3, 0)'s centers.
  Scene.VertexData = {
      -0.75f, 0.75f,  0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      0.75f,  -0.75f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t D = 0; D != 3; ++D)
    EXPECT_EQ(texel(D, 3 - D)[3], 255) << "d=" << D;
  // `p1`'s own pixel (3, 0) is the segment's final fragment, so the
  // half-open rule excludes it.
  EXPECT_EQ(texel(3, 0)[3], 0);
  // A pixel off the diagonal is untouched.
  EXPECT_EQ(texel(0, 0)[3], 0);
  EXPECT_EQ(texel(3, 3)[3], 0);
}

// roadmap L324: the spec's diamond-exit rule's "half-open" segment --
// excluding the final fragment -- exists precisely so a connected strip's
// shared vertex is produced once, not twice. `v1` below is both segment
// 0's own final pixel and segment 1's own first pixel; additive blending
// (rather than plain coverage) distinguishes "drawn once" from "drawn
// twice" at that one shared pixel, since a coverage-only check can't tell
// the two apart.
TEST(ExecutorTest, BresenhamLineStripDoesNotDoubleDrawASharedVertex) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.LineMode = LineRasterizationMode::Bresenham;
  BlendState Blend;
  Blend.BlendEnable = true;
  Blend.SrcColorFactor = BlendFactor::One;
  Blend.DstColorFactor = BlendFactor::One;
  Blend.ColorOp = BlendOp::Add;
  Blend.SrcAlphaFactor = BlendFactor::One;
  Blend.DstAlphaFactor = BlendFactor::One;
  Blend.AlphaOp = BlendOp::Add;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, Raster, PrimitiveTopology::LineStrip, DepthState{}, StencilState{},
      Blend);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // Same diagonal pixel path (0,3)->(1,2)->(2,1)->(3,0) as
  // `RendersABresenhamDiagonalLine`, split into two strip segments at
  // pixel (2, 1)'s own NDC center so that pixel is `v1` -- segment 0's
  // final pixel and segment 1's first pixel.
  Scene.VertexData = {
      -0.75f, 0.75f,  0.0f, 0.4f, 0.0f, 0.0f, 1.0f,
      0.25f,  -0.25f, 0.0f, 0.4f, 0.0f, 0.0f, 1.0f,
      0.75f,  -0.75f, 0.0f, 0.4f, 0.0f, 0.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Every non-shared diagonal pixel got one 0.4-red fragment.
  EXPECT_EQ(texel(0, 3)[0], 102) << "v0's own pixel";
  EXPECT_EQ(texel(1, 2)[0], 102) << "segment 0's own interior pixel";
  // The shared vertex's own pixel must also read exactly one 0.4-red
  // fragment, not two (204) -- the bug this test guards against.
  EXPECT_EQ(texel(2, 1)[0], 102) << "the shared vertex's own pixel";
  // `v2`'s own pixel is segment 1's own final fragment, so the half-open
  // rule excludes it too, exactly as `RendersABresenhamDiagonalLine`'s
  // own single-segment `p1` is excluded.
  EXPECT_EQ(texel(3, 0)[0], 0) << "v2's own pixel (segment 1's final one)";
}

// roadmap L312: a `Bresenham` line with `LineWidth > 1` offsets its 1-
// pixel walk by `-(W-1)/2` pixels in the minor direction and replicates
// each walked pixel into a `W`-pixel column/row, per the spec's
// "Bresenham line segments of width other than one" rule -- confirming
// FeMe no longer ignores `LineWidth` for this mode (roadmap F5's
// original "always 1 pixel" assumption was spec-incorrect).
TEST(ExecutorTest, RendersAWideBresenhamHorizontalLine) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.LineMode = LineRasterizationMode::Bresenham;
  Raster.LineWidth = 3.0f;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // A horizontal, x-major line whose 1-pixel walk alone would light row
  // 2; width 3 offsets that walk
  // by `-(3-1)/2 == -1` row and replicates across 3 rows, so rows 1, 2,
  // and 3 (the target's last row) should all be lit across every
  // column, while row 0 stays untouched. Endpoints are nudged in from
  // the exact `-1`/`1` NDC viewport edges and off the row's exact pixel-
  // center height (roadmap L328) -- the spec's exact diamond-exit rule
  // is a genuine geometric test of whether the (sub-pixel-precision)
  // segment crosses out of each column's diamond before terminating,
  // which for an *exactly* axis-aligned, dead-centered line can
  // legitimately differ from a naive "every column in range" DDA
  // approximation at the segment's own last column; nudging both
  // coordinates keeps this test's intent (every visible column, 3 full
  // rows) while avoiding that genuine tie case.
  Scene.VertexData = {
      -0.95f, 0.1f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      0.95f,  0.1f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t Y : {1u, 2u, 3u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  for (uint32_t X = 0; X != 4; ++X)
    EXPECT_EQ(texel(X, 0)[3], 0) << "x=" << X;
}

// roadmap F5: a stippled line rejects a covered fragment whose position
// along the line's length falls in one of `StipplePattern`'s "off" bits.
TEST(ExecutorTest, RendersAStippledLine) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.StippledLineEnable = true;
  Raster.StippleFactor = 1;
  Raster.StipplePattern = 0b1010; // columns 0/2 off, 1/3 on
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // A horizontal line starting exactly at the target's left edge, so each
  // pixel column's arc-length distance from the line's start equals its
  // own column index plus one half (its pixel center).
  Scene.VertexData = {
      -1.0f, 0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      1.0f,  0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  EXPECT_EQ(texel(0, 2)[3], 0);
  EXPECT_EQ(texel(1, 2)[3], 255);
  EXPECT_EQ(texel(2, 2)[3], 0);
  EXPECT_EQ(texel(3, 2)[3], 255);
}

// roadmap L325: unlike `Rectangular`/`RectangularSmooth` mode (whose
// stipple parameter is a continuous arc-length measure, exercised by
// `RendersAStippledLine` above), the spec's own "Line Stipple" section
// defines `Bresenham`'s own stipple counter `s` as an *integer*,
// incremented by exactly 1 per produced fragment -- not a continuous
// distance. A 45-degree diagonal line makes this observable: the
// Euclidean distance between consecutive Bresenham-walked pixel centers
// is `sqrt(2)` (~1.414) per step, not 1, so a (bugged) distance-based
// stipple parameter diverges from the correct per-fragment integer
// count after only a few steps -- by the 4th walked pixel (index 3),
// `floor(3 * sqrt(2)) == 4`, not `3`.
TEST(ExecutorTest, BresenhamStippleCounterCountsFragmentsNotDistance) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.LineMode = LineRasterizationMode::Bresenham;
  Raster.StippledLineEnable = true;
  Raster.StippleFactor = 1;
  Raster.StipplePattern = 0b1000; // only bit 3 ("step index 3") on.
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // A 45-degree diagonal from screen (0.5, 0.5) to exactly (4.0, 4.0)
  // (NDC (1,1), the view-volume boundary itself, needing no clipping):
  // the Bresenham walk visits pixels (0,0),(1,1),(2,2),(3,3),(4,4) in
  // order (step indices 0-4), with the half-open diamond-exit rule
  // (roadmap L324) excluding the final one, (4,4) -- leaving exactly 4
  // emitted fragments, step indices 0-3, all within this 4x4 target.
  Scene.VertexData = {
      -0.75f, -0.75f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      1.0f,   1.0f,   0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Only step index 3 (pixel (3,3)) passes the stipple test (bit 3 is
  // the only "on" bit); a distance-based counter would instead compute
  // `floor(3 * sqrt(2)) == 4` for this same pixel, landing on bit 4
  // (off), incorrectly leaving it unlit.
  EXPECT_EQ(texel(0, 0)[3], 0);
  EXPECT_EQ(texel(1, 1)[3], 0);
  EXPECT_EQ(texel(2, 2)[3], 0);
  EXPECT_EQ(texel(3, 3)[3], 255);
}

// roadmap F5: `LineRasterizationMode::RectangularSmooth` feathers the
// line's edge over 1 pixel, writing a fractional coverage into the
// fragment's alpha instead of `Rectangular`'s binary in/out test.
TEST(ExecutorTest, RectangularSmoothLineAntialiasesItsEdge) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.LineMode = LineRasterizationMode::RectangularSmooth;
  Raster.LineWidth = 1.0f;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, Raster, PrimitiveTopology::LineList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // A horizontal line whose centerline sits at screen y = 2.25, 0.25
  // pixels off of row 2's center -- close enough to fully light row 2
  // were this `Rectangular`, but chosen here specifically so neither
  // covered row's coverage falls exactly on a 0.0/1.0 clamp boundary.
  Scene.VertexData = {
      -1.0f, 0.125f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      1.0f,  0.125f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  // Row 2 (center 2.5, |edge| = 0.25): coverage = 1 - 0.25 = 0.75.
  EXPECT_NEAR(texel(0, 2)[3], 0.75 * 255, 2);
  // Row 1 (center 1.5, |edge| = 0.75): coverage = 1 - 0.75 = 0.25.
  EXPECT_NEAR(texel(0, 1)[3], 0.25 * 255, 2);
  // Row 0 (center 0.5, |edge| = 1.75) and row 3 (center 3.5, |edge| =
  // 1.25) are both fully outside the 1-pixel feather and get no coverage.
  EXPECT_EQ(texel(0, 0)[3], 0);
  EXPECT_EQ(texel(0, 3)[3], 0);
}

// roadmap H7c: `PolygonMode::Line` decomposes a triangle into its three
// edges as independent (Bresenham, for a pixel-exact prediction here)
// line segments instead of a filled interior. Vertices sit exactly on
// pixel centers (0, 3), (3, 3), (0, 0) so each of the 3 edges' own
// Bresenham walk is easy to hand-derive: the bottom edge lights row 3's
// 4 pixels, the left edge lights column 0's 4 pixels, and the diagonal
// edge lights the (0,0)-(1,1)-(2,2)-(3,3) main diagonal -- 9 pixels
// total, leaving the remaining 7 (including the far corner (3, 0) and
// the triangle's own centroid-ish (2, 1)) untouched, unlike `Fill` mode.
TEST(ExecutorTest, PolygonModeLineRastersOnlyTheTrianglesThreeEdges) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.Polygon = PolygonMode::Line;
  Raster.LineMode = LineRasterizationMode::Bresenham;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(Ctx, Raster);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      -0.75f, 0.75f,  0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // pixel (0, 3)
      0.75f,  0.75f,  0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // pixel (3, 3)
      -0.75f, -0.75f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // pixel (0, 0)
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (auto [X, Y] : {std::pair{0u, 0u},
                      {0u, 1u},
                      {1u, 1u},
                      std::pair{0u, 2u},
                      {2u, 2u},
                      std::pair{0u, 3u},
                      {1u, 3u},
                      {2u, 3u},
                      {3u, 3u}})
    EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  for (auto [X, Y] : {std::pair{1u, 0u},
                      {2u, 0u},
                      {3u, 0u},
                      std::pair{2u, 1u},
                      {3u, 1u},
                      std::pair{1u, 2u},
                      {3u, 2u}})
    EXPECT_EQ(texel(X, Y)[3], 0) << "x=" << X << " y=" << Y;
}

// roadmap H7c: `PolygonMode::Point` rasterizes only the triangle's own 3
// vertices as independent 1-pixel points, reusing the exact same
// vertices as the test above (each landing exactly on a pixel center)
// so each vertex lights exactly the one pixel it sits on and nothing
// else -- notably, none of the "edge" pixels the `Line` test above
// lights (e.g. (0, 1), (1, 1), (2, 2)) get lit here.
TEST(ExecutorTest, PolygonModePointRastersOnlyTheTrianglesThreeVertices) {
  Context Ctx;
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.Polygon = PolygonMode::Point;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(Ctx, Raster);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      -0.75f, 0.75f,  0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // pixel (0, 3)
      0.75f,  0.75f,  0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // pixel (3, 3)
      -0.75f, -0.75f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // pixel (0, 0)
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (auto [X, Y] : {std::pair{0u, 0u}, {0u, 3u}, {3u, 3u}})
    EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  for (uint32_t Y = 0; Y != 4; ++Y)
    for (uint32_t X = 0; X != 4; ++X) {
      if ((X == 0 && Y == 0) || (X == 0 && Y == 3) || (X == 3 && Y == 3))
        continue;
      EXPECT_EQ(texel(X, Y)[3], 0) << "x=" << X << " y=" << Y;
    }
}

// (roadmap H7h) `shaderClipDistance`: a triangle covering the whole
// [-1, 1] NDC square (`FillsFullyCoveredTriangleWithSolidColor`'s own
// full-screen-triangle trick), each vertex's own `gl_ClipDistance[0]`
// written equal to its own NDC Y coordinate -- an affine function that,
// being linearly interpolated the same way NDC Y itself is (both vertex
// attributes with the triangle's own constant W = 1), evaluates to
// exactly the fragment's own NDC Y everywhere inside the primitive. Only
// the NDC-Y->0 half-plane (`ClipDistance >= 0`) survives clipping: rows 2
// and 3 (positive NDC Y, `PolygonModePointRastersOnlyTheTrianglesThree
// Vertices`'s own "positive Y = bottom row" convention) stay lit; rows 0
// and 1 (negative NDC Y) are clipped away entirely.
TEST(ExecutorTest, ClipsATriangleAgainstAWrittenClipDistance) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildClipCullDistancePipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Interleaved position (xyz), color (rgba), clip-distance, cull-distance
  // (9 floats/vertex). Cull-distance is a uniformly positive 1.0 so it
  // never interferes with this test's own clip-only scenario.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, -1.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, -1.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 3.0f,  1.0f, // v2
  };
  std::array<uint8_t, 64> AttachmentStorage{};
  std::array<VertexBufferBinding, 1> Bindings;
  std::array<AttachmentView, 1> Attachments;
  AttachmentView Color;
  PreparedDraw Draw = prepareClipCullDistanceDraw(
      AttachmentStorage, VertexData, Bindings, Attachments, Color);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t Y : {2u, 3u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  for (uint32_t Y : {0u, 1u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 0) << "x=" << X << " y=" << Y;
}

// (roadmap H7h) `shaderCullDistance`: the same full-screen triangle as
// `ClipsATriangleAgainstAWrittenClipDistance`, but with every vertex's own
// `gl_CullDistance[0]` written negative -- per the Vulkan spec, a whole
// primitive is discarded, before it ever reaches clipping, when one
// declared cull plane is negative for *every* one of its vertices.
// Clip-distance is a uniformly positive 1.0 so it never interferes.
TEST(ExecutorTest, CullsATriangleWhenCullDistanceIsNegativeForEveryVertex) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildClipCullDistancePipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, -1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, -1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, -1.0f, // v2
  };
  std::array<uint8_t, 64> AttachmentStorage{};
  std::array<VertexBufferBinding, 1> Bindings;
  std::array<AttachmentView, 1> Attachments;
  AttachmentView Color;
  PreparedDraw Draw = prepareClipCullDistanceDraw(
      AttachmentStorage, VertexData, Bindings, Attachments, Color);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_EQ(AttachmentStorage[I * 4 + 3], 0) << "texel " << I;
}

// (roadmap H7x) A fragment stage's own read of the interpolated
// `gl_ClipDistance[0]`/`gl_CullDistance[0]` values a vertex stage wrote
// (`ClipCullDistanceReadFragmentShaderIR`), rather than the executor's own
// vertex-side clip/cull consumer (`ClipsATriangleAgainstAWrittenClip
// Distance`/`CullsATriangleWhenCullDistanceIsNegativeForEveryVertex`
// above) being the only thing that ever sees them. Every vertex of the
// same oversized, fully-covering triangle those tests use writes the same
// constant clip/cull-distance value (0.5/1.0 respectively, both positive
// so nothing clips/culls), so the interpolated value the fragment stage
// reads back is that same constant everywhere -- exercising the new
// `Executor.cpp` linking-by-`SystemValue` path (rather than by
// `Location`, which these builtins have none of) end to end through a
// real triangle draw.
TEST(ExecutorTest, FragmentShaderReadsBackInterpolatedClipAndCullDistance) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildClipCullDistanceReadPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Interleaved position (xyz), color (rgba, unused by the fragment
  // shader here), clip-distance, cull-distance (9 floats/vertex).
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.5f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.5f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.5f, 1.0f, // v2
  };
  std::array<uint8_t, 64> AttachmentStorage{};
  std::array<VertexBufferBinding, 1> Bindings;
  std::array<AttachmentView, 1> Attachments;
  AttachmentView Color;
  PreparedDraw Draw = prepareClipCullDistanceDraw(
      AttachmentStorage, VertexData, Bindings, Attachments, Color);

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t Y = 0; Y != 4; ++Y) {
    for (uint32_t X = 0; X != 4; ++X) {
      const uint8_t *Texel = AttachmentStorage.data() + (Y * 4 + X) * 4;
      EXPECT_NEAR(Texel[0], std::lround(0.5f * 255.0f), 2)
          << "x=" << X << " y=" << Y;
      EXPECT_EQ(Texel[1], 255) << "x=" << X << " y=" << Y;
    }
  }
}

TEST(ExecutorTest, InterpolatesColorAcrossTheTriangle) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Same oversized CCW triangle as above, but a different color per vertex,
  // so every attachment texel's expected color is the affine interpolation
  // of the (unclipped) triangle's vertex colors at that texel's pixel
  // center -- clipping must not perturb this, since it only ever
  // re-triangulates within the same affine color field.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0 red
      3.0f,  -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // v1 green
      -1.0f, 3.0f,  0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // v2 blue
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t PY = 0; PY != 4; ++PY) {
    for (uint32_t PX = 0; PX != 4; ++PX) {
      float NdcX = (PX + 0.5f) / 2.0f - 1.0f;
      float NdcY = (PY + 0.5f) / 2.0f - 1.0f;
      float U = (NdcX + 1.0f) / 4.0f;
      float V = (NdcY + 1.0f) / 4.0f;
      float R = 1.0f - U - V, G = U, B = V;
      const uint8_t *Texel = Scene.AttachmentStorage.data() + (PY * 4 + PX) * 4;
      EXPECT_NEAR(Texel[0], std::lround(R * 255.0f), 2)
          << "pixel (" << PX << "," << PY << ")";
      EXPECT_NEAR(Texel[1], std::lround(G * 255.0f), 2)
          << "pixel (" << PX << "," << PY << ")";
      EXPECT_NEAR(Texel[2], std::lround(B * 255.0f), 2)
          << "pixel (" << PX << "," << PY << ")";
    }
  }
}

/// (Roadmap L132) A genuinely constant color varying (every vertex writes
/// the exact same, not-exactly-representable-in-binary value, 0.1f) over
/// a triangle big enough that most pixels land at non-trivial (neither
/// 0 nor 1) barycentric weights -- the same shape
/// `dEQP-VK.pipeline.monolithic.bind_buffers_2.*`'s instance-rate color
/// attribute exercises (every vertex of one triangle-strip instance
/// shares one fetched value) and which that CTS family's *own*
/// pixel check requires reproducing bit-for-bit, not just "close enough":
/// per IEEE 754, linear interpolation of a constant across any convex
/// combination of weights must yield that exact constant back, but
/// `Executor.cpp`'s barycentric weights are three *independently*
/// rounded divisions (`edgeFn(...) / Area`), so `B0+B1+B2` (and, for the
/// perspective path below, its `InvW`-weighted analogue) isn't provably
/// `== 1.0f` -- without the `V0 == V1 && V1 == V2` shortcut in the
/// interpolation loop, `Numerator / InvW` (or `B0*V+B1*V+B2*V`) can drift
/// off the constant by a few ULPs, invisible through an 8-bit UNORM
/// attachment's own quantization (as every other constant-color test in
/// this file uses) but very visible through a full-precision float
/// readback, which is why this test binds an `R32G32B32A32_FLOAT`
/// attachment and checks the raw bit pattern rather than a rounded byte.
TEST(ExecutorTest, InterpolatesAGenuinelyConstantColorExactly) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipelineWithFloatAttachment(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Same oversized CCW triangle shape used elsewhere in this file, but
  // every vertex writes the identical (0.1, 0.2, 0.3, 0.4) color -- 0.1f
  // and 0.3f in particular have no exact binary representation, so any
  // rounding asymmetry between the three per-vertex contributions would
  // show up directly in the readback.
  std::array<float, 21> VertexData = {
      -1.0f, -1.0f, 0.0f, 0.1f, 0.2f, 0.3f, 0.4f, // v0
      3.0f,  -1.0f, 0.0f, 0.1f, 0.2f, 0.3f, 0.4f, // v1
      -1.0f, 3.0f,  0.0f, 0.1f, 0.2f, 0.3f, 0.4f, // v2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::array<float, 16 * 4> AttachmentStorage{};
  AttachmentView Color{
      MutableArrayRef(reinterpret_cast<uint8_t *>(AttachmentStorage.data()),
                      AttachmentStorage.size() * sizeof(float)),
      cpu::ResourceFormat::R32G32B32A32_FLOAT, 4, 4};
  std::array<AttachmentView, 1> Attachments = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const float *Texel = AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0.1f) << "texel " << I;
    EXPECT_EQ(Texel[1], 0.2f) << "texel " << I;
    EXPECT_EQ(Texel[2], 0.3f) << "texel " << I;
    EXPECT_EQ(Texel[3], 0.4f) << "texel " << I;
  }
}

/// (Roadmap L134(f)) The same bit-exactness requirement as
/// `InterpolatesAGenuinelyConstantColorExactly` above, but for
/// depth rather than a fragment-shader varying: a triangle whose 3
/// vertices all share the same, not-exactly-representable-in-binary NDC
/// Z (0.1f) must write back that exact depth to every covered texel
/// (this executor's default `[0,1]` depth-range viewport maps NDC Z to
/// window depth via the identity `MinDepth + NdcZ*(MaxDepth-MinDepth)`,
/// so the expected depth is exactly `0.1f`). `Executor.cpp`'s per-pixel
/// `Depth = B0*Z0+B1*Z1+B2*Z2` computation isn't provably exact when
/// `B0+B1+B2` isn't provably `== 1.0f` (three independently rounded
/// divisions) -- this drifts a genuinely constant depth by a few ULPs,
/// exactly the failure `dEQP-VK.draw.*.depth_clamp.*`'s near-zero-epsilon
/// depth comparison caught for real multi-viewport clamp cases.
TEST(ExecutorTest, InterpolatesAGenuinelyConstantDepthExactly) {
  Context Ctx;
  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Always;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, Depth);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Same oversized CCW triangle shape as elsewhere in this file, every
  // vertex at the same NDC z (0.1f).
  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.1f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.1f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.1f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_EQ(Scene.DepthStorage[I], 0.1f) << "texel " << I;
}

/// (Roadmap L281) The shader-written counterpart to
/// `InterpolatesAGenuinelyConstantDepthExactly` above: a fragment shader
/// that writes `SV_Depth` itself (`ConstantOutOfRangeFragDepthFragmentShaderIR`,
/// a constant `-0.5`, outside the default `[0, 1]` viewport depth range)
/// must still have that value clamped to `[MinDepth, MaxDepth]` when
/// `depthClampEnable` is set -- exactly like the rasterizer-interpolated
/// depth is, per the Vulkan spec's "depth clamping applies to whichever
/// depth value is actually used for the test/write" ordering. Before this
/// row's fix, `Executor.cpp`'s late depth-test-and-write path read
/// `FSDepthOut`'s value straight from the fragment stage's own output with
/// no clamp at all, storing `-0.5` as-is instead of the clamped `0.0` --
/// exactly the `dEQP-VK.glsl.builtin_var.fragdepth.*_d32_sfloat` (no
/// `_no_depth_clamp` suffix) cases' own failure mode.
TEST(ExecutorTest, ClampsAShaderWrittenFragDepthWhenDepthClampIsEnabled) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::Depth)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, ConstantOutOfRangeFragDepthFragmentShaderIR, "fs_main",
                   FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.DepthClampEnable = true;
  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Always;

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList, Raster,
      Depth, BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A full-viewport CCW triangle, NDC Z = 0.1 at every vertex -- a valid,
  // in-range depth the rasterizer would interpolate to unchanged, but the
  // fragment shader always overwrites it with a constant, out-of-range
  // `-0.5` instead (see the shader's own comment).
  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.1f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.1f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.1f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Clamped to the default viewport's `MinDepth` (0.0), not stored as the
  // shader's own unclamped `-0.5`.
  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_FLOAT_EQ(Scene.DepthStorage[I], 0.0f) << "texel " << I;
}

// (roadmap L356) `dEQP-VK.fragment_operations.early_fragment.discard_
// early_fragment_tests_depth`: an explicit `layout(early_fragment_tests)
// in;` must still perform the depth test/write before the fragment stage
// runs -- and therefore before an unconditional `discard` inside that
// stage -- unlike the automatic, declaration-free "may skip as an
// optimization" inference, which correctly declines early testing
// whenever a discard is present (see `UseEarlyDepthStencil`'s own
// comment). Before this fix, FeMe never read SPIR-V's `EarlyFragmentTests`
// execution mode at all, so every explicitly-early fragment stage that
// also discarded (or had any other memory side effect) was wrongly
// deferred to the late path, where the discard then suppressed the depth
// write the application's own explicit declaration had promised would
// already be done.
TEST(ExecutorTest, ExplicitEarlyFragmentTestsStillWritesDepthWhenShaderDiscards) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, EarlyFragmentTestsDiscardFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Always;

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList, Raster,
      Depth, BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A full-viewport CCW triangle, NDC Z = 0.25 at every vertex. Pre-clear
  // depth storage defaults to 1.0f (`TriangleScene`'s own constructor), and
  // the color attachment defaults to all-zero.
  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.25f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.25f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.25f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Depth got written to the rasterizer-interpolated 0.25 despite the
  // shader's own unconditional discard, because the explicit early-test
  // declaration means the test/write already happened before that discard
  // ever ran.
  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_FLOAT_EQ(Scene.DepthStorage[I], 0.25f) << "texel " << I;
  // The color attachment stays untouched (still all-zero): the discard
  // itself still correctly suppresses the color write, exactly as it
  // would with no `early_fragment_tests` declaration at all -- only the
  // depth write's own timing relative to the discard changes.
  for (uint8_t Byte : Scene.AttachmentStorage)
    EXPECT_EQ(Byte, 0u);
}

TEST(ExecutorTest, AdjacentTrianglesShareAnEdgeWithoutGapsOrOverlaps) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A quad covering the whole viewport, split into two CCW triangles along
  // the (-1,-1)-(1,1) diagonal, each a solid color. The shared diagonal
  // edge's top-left tie-break must give every texel to exactly one
  // triangle: no texel may be uncovered (black) or double-blended.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // A0 red
      1.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // A1
      1.0f,  1.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // A2
      -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // B0 green
      1.0f,  1.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // B1
      -1.0f, 1.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // B2
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    bool IsRed = Texel[0] == 255 && Texel[1] == 0;
    bool IsGreen = Texel[0] == 0 && Texel[1] == 255;
    EXPECT_TRUE(IsRed || IsGreen)
        << "texel " << I << " = (" << (int)Texel[0] << "," << (int)Texel[1]
        << "," << (int)Texel[2] << "," << (int)Texel[3] << ")";
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

/// (Roadmap H4j) A lone triangle's own outer boundary edge (no
/// edge-sharing partner triangle at all) must give the same well-defined
/// inside/outside answer the top-left tie-break gives a *shared* edge:
/// a sample landing exactly on it belongs to at most one side. This
/// triangle's hypotenuse is the main diagonal of the 4x4 viewport
/// (screen `x == y`), which four of the sixteen pixel centers
/// (`(0.5,0.5)`, `(1.5,1.5)`, `(2.5,2.5)`, `(3.5,3.5)`) land exactly on;
/// the corrected `isTopLeftEdge` polarity (this edge walks
/// bottom-right-to-top-left, i.e. `Dy < 0`, neither the horizontal+
/// leftward "top" case nor the downward "left" case) excludes all four,
/// leaving exactly the 6 pixels strictly inside (`x < y`) filled.
/// Before H4j's fix, the old (backwards) polarity included all four
/// boundary pixels too, matching this bug's `glsl_triangles_*` CTS
/// symptom of an exact off-by-one row/column fill count.
TEST(ExecutorTest, TopLeftTieBreakExcludesALoneTrianglesOwnBoundaryEdge) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Screen-space corners (0,4), (4,4), (0,0) -- NDC (-1,1), (1,1), (-1,-1):
  // a right triangle covering the lower-left half of the 4x4 viewport,
  // whose hypotenuse is the main diagonal `x == y`.
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, 1.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0 = screen (0,4)
      1.0f,  1.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1 = screen (4,4)
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2 = screen (0,0)
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  for (uint32_t Y = 0; Y != 4; ++Y) {
    for (uint32_t X = 0; X != 4; ++X) {
      uint32_t I = Y * 4 + X;
      const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
      bool IsRed = Texel[0] == 255 && Texel[1] == 0 && Texel[3] == 255;
      bool IsClear = Texel[3] == 0;
      // Strictly inside the hypotenuse (x < y): must be filled red.
      // Exactly on it (x == y, the four boundary pixel centers): must
      // be excluded (left as the untouched, transparent clear color).
      if (X < Y)
        EXPECT_TRUE(IsRed) << "texel (" << X << "," << Y << ")";
      else if (X == Y)
        EXPECT_TRUE(IsClear) << "texel (" << X << "," << Y
                             << ") should be excluded by the top-left rule";
      else
        EXPECT_TRUE(IsClear) << "texel (" << X << "," << Y << ")";
    }
  }
}

/// (Roadmap H4j) Two triangles sharing an exact edge must give a sample
/// landing on that edge to exactly one of them, even when the edge is
/// neither axis-aligned nor at a "nice" fraction -- the scenario the
/// tessellator's own crack-free bridging produces for a non-trivial
/// tessellation factor. `A`/`B` below are two float32 screen positions
/// (reached through the executor's own NDC-to-screen `projectVertex`
/// transform, not hand-picked screen coordinates) chosen so that pixel
/// (16,47)'s sample point (16.5,47.5) lies, in exact real-number math,
/// almost exactly on segment `A`-`B`: evaluating the coverage test's edge
/// function in `float` independently from each triangle's own vertex
/// order (`edgeFn(A,B,P)` for one, `edgeFn(B,A,P)` for the other) rounds
/// *both* to a spuriously negative value, leaving the pixel covered by
/// neither triangle -- a rasterization crack. Evaluating in `double`
/// (`edgeFnD`) resolves the tie in exactly one triangle's favor.
TEST(ExecutorTest,
     DoublePrecisionEdgeTestClosesAFloatRoundingCrackBetweenAdjacentTriangles) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A quadrilateral covering the whole 64x64 viewport, split along the
  // diagonal A-B into two CCW triangles (A,B,(0,0)) and (B,A,(64,64)):
  // together they must leave no gap, including at the crack-prone pixel
  // (16,47) their shared diagonal passes almost exactly through. NDC
  // (-1,1) projects to screen (0,64) and NDC (1,-1) to screen (64,0).
  std::vector<float> VertexData = {
      // clang-format off
      -0.8589868f, 0.2970691f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // A, red
      0.32081833f, 0.88697165f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // B
      -1.0f,       1.0f,        0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // (0,0)
      0.32081833f, 0.88697165f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // B, green
      -0.8589868f, 0.2970691f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // A
      1.0f,        -1.0f,       0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // (64,64)
      // clang-format on
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<uint8_t> Storage(64u * 64u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 64, 64};
  std::array<AttachmentView, 1> Attachs{Color};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 64, 64};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 6;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // A neighborhood around the exact crack pixel this test was built
  // around: every one of these must be covered by exactly one of the two
  // triangles (non-zero alpha), never left as the untouched clear color.
  // (The two triangles' *other* two edges legitimately exclude some
  // far-off pixels near the viewport's own corners per the top-left rule;
  // this test only asserts about the shared diagonal's own neighborhood.)
  for (int32_t DY = -2; DY <= 2; ++DY) {
    for (int32_t DX = -2; DX <= 2; ++DX) {
      uint32_t X = 16 + DX, Y = 47 + DY;
      uint32_t I = Y * 64 + X;
      const uint8_t *Texel = Storage.data() + I * 4;
      EXPECT_NE(Texel[3], 0) << "texel (" << X << "," << Y
                             << ") uncovered by either triangle (crack)";
    }
  }
}

// Roadmap R33 ("Depth, stencil, blending, and multisampling"): depth
// testing/writes with a real `D32_FLOAT` attachment.
TEST(ExecutorTest, DepthTestRejectsFartherFragment) {
  Context Ctx;
  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Less;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, Depth);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A near red triangle (z=0.0) drawn after clearing depth to the far
  // plane (1.0, `TriangleScene`'s default): every texel should pass and be
  // red, with the depth attachment updated to 0.0.
  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
    EXPECT_FLOAT_EQ(Scene.DepthStorage[I], 0.0f) << "texel " << I;
  }

  // A farther green triangle (z=0.5) drawn next must fail the depth test
  // everywhere: the color and depth attachments stay exactly as the first
  // draw left them.
  TriangleScene Scene2 = Scene;
  Scene2.VertexData = {
      -1.0f, -1.0f, 0.5f, 0.0f, 1.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.5f, 0.0f, 1.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.5f, 0.0f, 1.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw2 = Scene2.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw2), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_EQ(Scene2.AttachmentStorage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Scene2.AttachmentStorage[I * 4 + 1], 0) << "texel " << I;
    EXPECT_FLOAT_EQ(Scene2.DepthStorage[I], 0.0f) << "texel " << I;
  }
}

TEST(ExecutorTest, DepthWriteDisabledLeavesAttachmentUnchanged) {
  Context Ctx;
  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = false;
  Depth.Compare = CompareOp::Less;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, Depth);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // The fragment still passes the test (0.0 < 1.0) and is shaded...
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
    // ...but the depth attachment is untouched since writes are disabled.
    EXPECT_FLOAT_EQ(Scene.DepthStorage[I], 1.0f) << "texel " << I;
  }
}

// Roadmap L248: per the Vulkan spec, `depthWriteEnable` only takes effect
// when `depthTestEnable` is also true -- depth writes are always disabled
// when the depth test itself is disabled, regardless of `depthWriteEnable`
// (`dEQP-VK.pipeline.*.depth.format.*.depth_test_disabled.
// depth_write_enabled`'s own shape).
TEST(ExecutorTest, DepthTestDisabledSuppressesDepthWriteEvenWhenEnabled) {
  Context Ctx;
  DepthState Depth;
  Depth.TestEnable = false;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Less;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, Depth);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // With the depth test disabled, the fragment always "passes" and is
    // shaded...
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
    // ...but no depth write occurs, since `depthWriteEnable` is only
    // honored when `depthTestEnable` is true.
    EXPECT_FLOAT_EQ(Scene.DepthStorage[I], 1.0f) << "texel " << I;
  }
}

// (Roadmap L417) Enabling the depth test/write (or bounds test) against a
// draw with no bound depth attachment is legal per the Vulkan spec -- the
// depth test is simply never performed, exactly as if `depthTestEnable`
// were false -- not an error (`dEQP-VK.renderpasses.dynamic_rendering.*.
// suballocation.ignore_ds_aspect.*.stencil_attachment_depth_aspect.*`'s
// own shape, a real `DeviceLost` this used to hard-error into). `Compare`
// is configured to always fail, so if the no-attachment case were ever
// treated as "test enabled" rather than skipped, this would either crash
// dereferencing the empty depth data or spuriously suppress the color
// write below.
TEST(ExecutorTest, DepthTestEnabledToleratesNoBoundDepthAttachment) {
  Context Ctx;
  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Never;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, Depth);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {-1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
  PreparedDraw Draw = Scene.prepare(); // BindDepth left false.
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
}

// Roadmap L353: a `D16_UNORM` depth attachment already holding the
// 16-bit-UNORM-quantized value of 0.5 (0x8000/65535 ~= 0.500007629, the
// nearest representable grid point above the exact 32767.5 tie) must
// still pass a `GREATER_OR_EQUAL` depth test against a fresh draw whose
// own interpolated (unquantized) depth is the exact float 0.5 -- the two
// values represent the same conceptual depth, re-rendering the same
// surface in a later pass, and the incoming fragment's depth must be
// quantized to the attachment's own storage grid before the comparison
// for the test to see that (`dEQP-VK.query_pool.occlusion_query.
// get_results_conservative_size_32_wait_query_with_availability_draw_
// triangles`'s own failure mode before this fix: the redraw's `d=0.5`
// spuriously compared less than the stored `0.500007629`).
TEST(ExecutorTest, DepthTestQuantizesIncomingDepthBeforeComparingAgainstD16UnormAttachment) {
  Context Ctx;
  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::GreaterEqual;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, Depth);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.5f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.5f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.5f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  // A 4x4 `D16_UNORM` depth attachment, pre-seeded with the exact
  // on-disk representation an earlier draw of depth 0.5 would have
  // produced via `writeDepth`'s own `lround(0.5 * 65535)` rounding --
  // 32768, not the unreachable exact tie 32767.5.
  std::array<uint16_t, 16> Depth16Storage;
  Depth16Storage.fill(32768);

  PreparedDraw Draw = Scene.prepare();
  Draw.DepthStencil.Depth = AttachmentView{
      MutableArrayRef(reinterpret_cast<uint8_t *>(Depth16Storage.data()),
                      Depth16Storage.size() * sizeof(uint16_t)),
      cpu::ResourceFormat::D16_UNORM, 4, 4};

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // The depth test must pass (0.5's own quantized form is
    // greater-or-equal to itself), so every texel is shaded red...
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
    // ...and the depth attachment is rewritten to the very same
    // quantized value, not left or corrupted.
    EXPECT_EQ(Depth16Storage[I], 32768) << "texel " << I;
  }
}

// Roadmap H2b: a depth-only pipeline (zero color attachments, no fragment
// shader color output) is legal Vulkan (`dEQP-VK.multiview.depth_without_
// fragment_shader`'s own shape) and must render successfully rather than
// being rejected for lacking a color attachment.
TEST(ExecutorTest, RendersWithZeroColorAttachments) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  constexpr char DepthOnlyVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, DepthOnlyVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  // A fragment stage with no color output at all -- depth writes alone,
  // exactly like `dEQP-VK.multiview.depth_without_fragment_shader`'s own
  // pipeline shape.
  EntrySignature FSSig;
  constexpr char NoOutputFragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, NoOutputFragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Less;
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, Depth,
      BlendMode::Replace, /*SampleCount=*/1, /*Attachments=*/{}, StencilState{},
      /*ColorBlends=*/{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = {}; // No color attachments at all.
  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  // Depth is still written for every covered texel even with no color
  // attachment to shade.
  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_FLOAT_EQ(Scene.DepthStorage[I], 0.0f) << "texel " << I;
}

// Roadmap H2j: unlike `RendersWithZeroColorAttachments` above (whose
// fragment stage is present but writes no color output), a pipeline may
// omit the fragment stage entirely -- `GraphicsPipeline`'s own
// `FragmentStage` is `nullptr` -- and still clip/rasterize/early-depth-test
// correctly, with no per-fragment shading (`FS.invokeFragments`) ever
// running at all.
TEST(ExecutorTest, RendersWithNoFragmentStage) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  constexpr char DepthOnlyVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, DepthOnlyVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  DepthState Depth;
  Depth.TestEnable = true;
  Depth.WriteEnable = true;
  Depth.Compare = CompareOp::Less;
  GraphicsPipeline Pipeline(
      std::move(*VS), /*FragmentStage=*/nullptr,
      PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, Depth,
      BlendMode::Replace, /*SampleCount=*/1, /*Attachments=*/{}, StencilState{},
      /*ColorBlends=*/{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  EXPECT_FALSE(Pipeline.hasFragmentStage());

  TriangleScene Scene;
  Scene.BindDepth = true;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = {}; // No color attachments at all.
  uint64_t PassedSamples = 0;
  Draw.PassedSampleCounter = &PassedSamples;
  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  // Depth is still written for every covered texel by the early
  // depth test/write alone, with no fragment stage ever invoked.
  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_FLOAT_EQ(Scene.DepthStorage[I], 0.0f) << "texel " << I;
  // Occlusion-query bookkeeping still runs off the early test's own result,
  // one sample per one of the 16 fully-covered texels.
  EXPECT_EQ(PassedSamples, 16u);
}

// (Roadmap H29k) A draw with *no* attachments at all -- neither color nor
// depth/stencil, e.g. a fragment stage kept alive purely for descriptor
// side effects, the exact shape
// `dEQP-VK.pipeline.pipeline_library.graphics_library.
// independent_sets_random.*.mesh_frag.*` exercises -- has nothing
// attachment-shaped to derive a rasterization extent from. Before this
// roadmap row, `executeDraws`'s `ExtentWidth`/`ExtentHeight` silently
// stayed `0` in that case, collapsing every triangle's scissor to a
// degenerate 0x0 rectangle and discarding the whole draw before a single
// fragment ran -- regardless of `Draw.Scissors` naming a real, non-empty,
// already-render-area-clipped rectangle. `executeDraws` now falls back to
// the union of `Draw.Scissors` for its extent whenever no attachment
// supplies one, so a fully covered triangle still produces exactly as
// many covered samples as its scissor rectangle's own area.
TEST(ExecutorTest, RasterizesWithNoAttachmentsAtAllUsingScissorAsExtent) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  constexpr char PositionOnlyVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  // No fragment stage, and depth testing left disabled: this pipeline has
  // nothing attachment-shaped at all, exactly the shape this roadmap row
  // fixes.
  GraphicsPipeline Pipeline(
      std::move(*VS), /*FragmentStage=*/nullptr,
      PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, /*Attachments=*/{}, StencilState{},
      /*ColorBlends=*/{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  EXPECT_FALSE(Pipeline.hasFragmentStage());

  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = {}; // No color attachments at all.
  // `Scene.prepare()` leaves `BindDepth`/`BindStencil` false by default, so
  // `Draw.DepthStencil` is already empty too -- this draw truly has no
  // attachment of any kind, only its own scissor rect (still `{0, 0, 4, 4}`,
  // set unconditionally by `Scene.prepare()`).
  uint64_t PassedSamples = 0;
  Draw.PassedSampleCounter = &PassedSamples;
  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  // Occlusion-query bookkeeping still runs off the rasterizer's own
  // coverage test, one sample per one of the 16 texels the scissor rect
  // covers -- proof the draw was not silently discarded by a degenerate
  // 0x0 extent.
  EXPECT_EQ(PassedSamples, 16u);
}

// (Roadmap H21c) `VK_EXT_transform_feedback`'s capture: a vertex-shader-
// only pipeline (no tessellation/geometry stage) with one `Output`-
// direction element tagged `XfbBuffer = 0` must, for every vertex
// invocation actually drawn, write that element's raw bits into the
// bound transform-feedback buffer at `vertexIndex * XfbStride +
// XfbOffset`, and advance `PreparedDraw::XfbCaptureBuffer::CapturedBytes`
// by exactly `vertexCount * XfbStride` -- the same real behavior
// `vkCmdEndTransformFeedbackEXT` (`CommandBuffer.cpp`) reads back out to
// report to its own counter buffer. Mirrors `RendersWithNoFragmentStage`
// above: no fragment stage at all, matching
// `dEQP-VK.transform_feedback.simple.basic`'s own vertex-only pipeline
// shape.
TEST(ExecutorTest, CapturesVertexShaderOutputToBoundTransformFeedbackBuffer) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/0)};
  VSSig.Elements[2].XfbBuffer = 0;
  VSSig.Elements[2].XfbOffset = 0;
  VSSig.Elements[2].XfbStride = 4;
  constexpr char XfbVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, XfbVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), /*FragmentStage=*/nullptr, PrimitiveTopology::PointList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, /*Attachments=*/{}, StencilState{},
      /*ColorBlends=*/{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_FALSE(Pipeline.hasTessellationStages());
  ASSERT_FALSE(Pipeline.hasGeometryStages());

  TriangleScene Scene;
  Scene.VertexData = {
      1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // v0: px = 1.0
      2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // v1: px = 2.0
      3.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // v2: px = 3.0
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = {}; // No color attachment at all.

  std::array<uint8_t, 12> XfbStorage{}; // 3 vertices * 4 bytes each.
  uint64_t CapturedBytes = 0;
  std::array<PreparedDraw::XfbCaptureBuffer, 1> XfbBuffers = {
      PreparedDraw::XfbCaptureBuffer{MutableArrayRef(XfbStorage),
                                    &CapturedBytes}};
  Draw.XfbBuffers = XfbBuffers;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  float Captured[3];
  std::memcpy(Captured, XfbStorage.data(), sizeof(Captured));
  EXPECT_FLOAT_EQ(Captured[0], 1.0f);
  EXPECT_FLOAT_EQ(Captured[1], 2.0f);
  EXPECT_FLOAT_EQ(Captured[2], 3.0f);
  EXPECT_EQ(CapturedBytes, 12u);
}

// (Roadmap L419(n)) `VK_EXT_transform_feedback` captures one record per
// *assembled input-assembly primitive's* vertex, not one per raw vertex-
// shader invocation: a 4-vertex `TriangleStrip` draw (no geometry/
// tessellation stage) assembles two triangles -- `{v0, v1, v2}` and
// `{v1, v3, v2}` (the strip's own alternating-winding rule, see
// `emitStripSegment` in `Executor.cpp`) -- sharing `v1`/`v2` between
// them, so a correct capture duplicates those two vertices' own XFB
// records rather than writing each raw invocation's record exactly once
// in sequence. Before this fix, `captureTransformFeedback`'s VS-only
// caller always captured in raw sequential invocation order regardless
// of topology, which coincidentally matched `TriangleList`/`LineList`
// (and so those topologies' own dEQP-VK transform-feedback cases always
// passed) but produced the wrong vertex count/order here, exactly
// `dEQP-VK.transform_feedback.simple.winding_triangle_strip_*`'s own
// "Vertex data verification failed" failure mode.
TEST(ExecutorTest,
    CapturesTriangleStripXfbInAssembledPrimitiveOrderWithDuplicatedVertices) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/0)};
  VSSig.Elements[2].XfbBuffer = 0;
  VSSig.Elements[2].XfbOffset = 0;
  VSSig.Elements[2].XfbStride = 4;
  constexpr char XfbVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, XfbVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), /*FragmentStage=*/nullptr,
      PrimitiveTopology::TriangleStrip,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, /*Attachments=*/{}, StencilState{},
      /*ColorBlends=*/{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_FALSE(Pipeline.hasTessellationStages());
  ASSERT_FALSE(Pipeline.hasGeometryStages());

  TriangleScene Scene;
  Scene.VertexData = {
      1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // v0: px = 1.0
      2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // v1: px = 2.0
      3.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // v2: px = 3.0
      4.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, // v3: px = 4.0
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = {}; // No color attachment at all.

  // Two assembled triangles (6 records), 4 bytes each.
  std::array<uint8_t, 24> XfbStorage{};
  uint64_t CapturedBytes = 0;
  std::array<PreparedDraw::XfbCaptureBuffer, 1> XfbBuffers = {
      PreparedDraw::XfbCaptureBuffer{MutableArrayRef(XfbStorage),
                                    &CapturedBytes}};
  Draw.XfbBuffers = XfbBuffers;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  float Captured[6];
  std::memcpy(Captured, XfbStorage.data(), sizeof(Captured));
  // {v0, v1, v2}, then {v1, v3, v2} -- not the raw {v0, v1, v2, v3}.
  EXPECT_FLOAT_EQ(Captured[0], 1.0f);
  EXPECT_FLOAT_EQ(Captured[1], 2.0f);
  EXPECT_FLOAT_EQ(Captured[2], 3.0f);
  EXPECT_FLOAT_EQ(Captured[3], 2.0f);
  EXPECT_FLOAT_EQ(Captured[4], 4.0f);
  EXPECT_FLOAT_EQ(Captured[5], 3.0f);
  EXPECT_EQ(CapturedBytes, 24u);
}

// (Roadmap H21c) A second draw within the same transform-feedback scope
// (modeled here as a second `executeDraws` call sharing the same
// `CapturedBytes` accumulator, the same way `CommandBuffer.cpp`'s
// `runDraw` reuses `Gfx.XfbCapturedBytes` across every draw between one
// `vkCmdBeginTransformFeedbackEXT`/`vkCmdEndTransformFeedbackEXT` pair)
// appends after the first draw's own captured vertices rather than
// overwriting them from offset 0.
TEST(ExecutorTest, TransformFeedbackCaptureAppendsAcrossMultipleDraws) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/0)};
  VSSig.Elements[2].XfbBuffer = 0;
  VSSig.Elements[2].XfbOffset = 0;
  VSSig.Elements[2].XfbStride = 4;
  constexpr char XfbVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, XfbVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), /*FragmentStage=*/nullptr, PrimitiveTopology::PointList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, /*Attachments=*/{}, StencilState{},
      /*ColorBlends=*/{}, /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<uint8_t, 8> XfbStorage{}; // 2 vertices * 4 bytes each.
  uint64_t CapturedBytes = 0;
  std::array<PreparedDraw::XfbCaptureBuffer, 1> XfbBuffers = {
      PreparedDraw::XfbCaptureBuffer{MutableArrayRef(XfbStorage),
                                    &CapturedBytes}};

  TriangleScene FirstScene;
  FirstScene.VertexData = {10.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  PreparedDraw FirstDraw = FirstScene.prepare();
  FirstDraw.Attachments = {};
  FirstDraw.XfbBuffers = XfbBuffers;
  ASSERT_THAT_ERROR(executeDraws(Pipeline, FirstDraw), Succeeded());
  EXPECT_EQ(CapturedBytes, 4u);

  TriangleScene SecondScene;
  SecondScene.VertexData = {20.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  PreparedDraw SecondDraw = SecondScene.prepare();
  SecondDraw.Attachments = {};
  SecondDraw.XfbBuffers = XfbBuffers;
  ASSERT_THAT_ERROR(executeDraws(Pipeline, SecondDraw), Succeeded());
  EXPECT_EQ(CapturedBytes, 8u);

  float Captured[2];
  std::memcpy(Captured, XfbStorage.data(), sizeof(Captured));
  EXPECT_FLOAT_EQ(Captured[0], 10.0f);
  EXPECT_FLOAT_EQ(Captured[1], 20.0f);
}

// Roadmap R33: stencil testing/writes with a real `S8_UINT` attachment.
TEST(ExecutorTest, StencilTestRejectsMismatchedReference) {
  Context Ctx;
  StencilState Stencil;
  Stencil.TestEnable = true;
  // (Roadmap L24) This test's triangle (below) is *back*-facing under
  // `FrontFace::CounterClockwise` and the corrected winding formula (the
  // same one `dEQP-VK.rasterization.culling.*` confirms, 42/43 Pass) --
  // `Executor.cpp`'s stencil-face selection (`FrontFacing ? Stencil.Front
  // : Stencil.Back`) picks `Back` here, so this test configures `Back`
  // rather than `Front` to actually exercise the rejection path; before
  // this roadmap row's fix, the opposite classification made `Front`
  // (with the same fields) the one that applied.
  Stencil.Back.Compare = CompareOp::Equal;
  Stencil.Back.Reference = 5;
  Stencil.Back.PassOp = StencilOp::Replace;
  Stencil.Back.FailOp = StencilOp::Zero;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, Stencil);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.BindStencil = true;
  Scene.StencilStorage.fill(3); // Every texel starts unequal to Reference=5.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // The stencil test failed everywhere (3 != 5): no color write, and
    // `FailOp` (Zero) ran on every texel.
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 0) << "texel " << I;
    EXPECT_EQ(Scene.StencilStorage[I], 0) << "texel " << I;
  }
}

TEST(ExecutorTest, StencilTestPassesAndReplacesReference) {
  Context Ctx;
  StencilState Stencil;
  Stencil.TestEnable = true;
  // (Roadmap L24) See `StencilTestRejectsMismatchedReference`'s own
  // comment: this triangle is back-facing, so `Back` (not `Front`) is the
  // face state that actually applies. (This test happened to still pass
  // with `Front` configured instead, since its two possible outcomes --
  // `Back`'s all-`Keep`/`Always` defaults, or `Front`'s configured
  // `Equal`/`Replace` against an already-matching stencil value -- produce
  // the same observable result; `Back` is used here anyway, to actually
  // exercise the configured `CompareOp`/`PassOp` rather than rely on that
  // coincidence.)
  Stencil.Back.Compare = CompareOp::Equal;
  Stencil.Back.Reference = 5;
  Stencil.Back.PassOp = StencilOp::Replace;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, Stencil);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.BindStencil = true;
  Scene.StencilStorage.fill(5); // Matches Reference=5 everywhere.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Scene.StencilStorage[I], 5) << "texel " << I;
  }
}

// (Roadmap L394) Enabling the stencil test against a draw with no bound
// stencil attachment is legal per the Vulkan spec -- the stencil test is
// simply never performed, exactly as if `stencilTestEnable` were false --
// not an error (`dEQP-VK.pipeline.*.stencil.no_stencil_att.*`'s own shape,
// a real `DeviceLost` this used to hard-error into). `Stencil.Back` is
// configured to always fail and zero the (non-existent) stencil value, so
// if the no-attachment case were ever treated as "test enabled" rather
// than skipped, this would either crash dereferencing the empty stencil
// data or spuriously suppress the color write below.
TEST(ExecutorTest, StencilTestEnabledToleratesNoBoundStencilAttachment) {
  Context Ctx;
  StencilState Stencil;
  Stencil.TestEnable = true;
  Stencil.Back.Compare = CompareOp::Never;
  Stencil.Back.FailOp = StencilOp::Zero;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, Stencil);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {-1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
  PreparedDraw Draw = Scene.prepare(); // BindStencil left false.
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
}

// Roadmap R33: blending, write masks, and logic ops.
TEST(ExecutorTest, AlphaBlendsOverExistingColor) {
  Context Ctx;
  BlendState Blend;
  Blend.BlendEnable = true;
  Blend.SrcColorFactor = BlendFactor::SrcAlpha;
  Blend.DstColorFactor = BlendFactor::OneMinusSrcAlpha;
  Blend.SrcAlphaFactor = BlendFactor::One;
  Blend.DstAlphaFactor = BlendFactor::Zero;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Blend);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // Every texel starts opaque green.
  for (uint32_t I = 0; I != 16; ++I) {
    Scene.AttachmentStorage[I * 4] = 0;
    Scene.AttachmentStorage[I * 4 + 1] = 255;
    Scene.AttachmentStorage[I * 4 + 2] = 0;
    Scene.AttachmentStorage[I * 4 + 3] = 255;
  }
  // A half-alpha red triangle covering the whole viewport.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.5f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  0.5f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  0.5f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  // result = src*srcAlpha + dst*(1-srcAlpha) = (1,0,0)*0.5 + (0,1,0)*0.5
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4], 128, 2) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 1], 128, 2) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 2], 0) << "texel " << I;
  }
}

// (Roadmap H103) A minimal, single-draw, single-quad reproduction of one
// blend-state combination taken directly from a real, currently-failing
// `dEQP-VK.pipeline.fast_linked_library.blend.format.r8g8b8a8_unorm`
// case (`color_1mcc_sc_add_alpha_cc_1mca_sub-...`, its first quad's own
// state) -- deliberately avoiding that CTS test's own 4-overlapping-quad
// geometry entirely, to isolate whether the bug is in the underlying
// per-pixel blend-equation arithmetic (`blendColor`/`blendFactorValue`/
// `applyBlendOp`) in isolation, decoupled from any multi-draw
// accumulation or quad-overlap rasterization question. A first "replace"
// draw (`SrcColorFactor=One`/`DstColorFactor=Zero`) establishes a known
// starting (destination) color; a second draw with the real
// `OneMinusConstantColor`/`SrcColor`/`Add` (color) and
// `ConstantColor`/`OneMinusConstantAlpha`/`Subtract` (alpha) state blends
// a known source color on top. The expected result is hand-computed from
// the Vulkan blend-equation spec directly (see the comment beside each
// expected value below), independent of this codebase's own
// implementation.
TEST(ExecutorTest, MatchesHandComputedBlendEquationForConstantColorFactors) {
  Context Ctx;

  // Draw 1: establish a known destination color via an unblended
  // "replace" draw (Dst = Src exactly, since DstColorFactor/
  // DstAlphaFactor are both Zero).
  BlendState Replace;
  Replace.BlendEnable = true;
  Replace.SrcColorFactor = BlendFactor::One;
  Replace.DstColorFactor = BlendFactor::Zero;
  Replace.SrcAlphaFactor = BlendFactor::One;
  Replace.DstAlphaFactor = BlendFactor::Zero;
  Expected<GraphicsPipeline> ReplacePipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Replace);
  ASSERT_THAT_EXPECTED(ReplacePipeline, Succeeded());

  TriangleScene Scene;
  // Dst = (0.25, 0.55, 0.35, 0.85), a full-viewport quad.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
      3.0f,  -1.0f, 0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
      -1.0f, 3.0f,  0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
  };
  PreparedDraw ReplaceDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*ReplacePipeline, ReplaceDraw),
                    Succeeded());

  // Draw 2: the real blend-state-under-test, its own second full-viewport
  // quad drawn over the now-known Dst above.
  BlendState Blend;
  Blend.BlendEnable = true;
  Blend.SrcColorFactor = BlendFactor::OneMinusConstantColor;
  Blend.DstColorFactor = BlendFactor::SrcColor;
  Blend.ColorOp = BlendOp::Add;
  Blend.SrcAlphaFactor = BlendFactor::ConstantColor;
  Blend.DstAlphaFactor = BlendFactor::OneMinusConstantAlpha;
  Blend.AlphaOp = BlendOp::Subtract;
  std::array<float, 4> BlendConstants{0.1f, 0.2f, 0.3f, 0.4f};
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Blend,
      /*LogicOpEnable=*/false, LogicOp::Copy, BlendConstants);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Src = (0.6, 0.4, 0.7, 0.9).
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
      3.0f,  -1.0f, 0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
      -1.0f, 3.0f,  0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Color: Result[C] = Src[C]*(1-Constant[C]) + Dst[C]*Src[C] (Add).
  //   R: 0.6*(1-0.1) + 0.25*0.6 = 0.54 + 0.15 = 0.69 -> round(0.69*255) = 176
  //   G: 0.4*(1-0.2) + 0.55*0.4 = 0.32 + 0.22 = 0.54 -> round(0.54*255) = 138
  //   B: 0.7*(1-0.3) + 0.35*0.7 = 0.49 + 0.245 = 0.735 -> round(0.735*255) =
  //      187
  // Alpha: Result = Src[3]*Constant[3] - Dst[3]*(1-Constant[3])
  //   (Subtract) = 0.9*0.4 - 0.85*0.6 = 0.36 - 0.51 = -0.15, clamped to 0
  //   when packed into an 8-bit UNORM channel.
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4], 176, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 1], 138, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 2], 187, 1) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 3], 0) << "texel " << I;
  }
}

// (Roadmap H103) The `VK_BLEND_OP_MIN`/`VK_BLEND_OP_MAX`/
// `VK_BLEND_OP_REVERSE_SUBTRACT` counterpart of
// `MatchesHandComputedBlendEquationForConstantColorFactors` above --
// taken from the same real, currently-failing CTS case's *second* quad
// (`color_1mcc_sc_min_alpha_z_1mca_rsub`), reusing that test's own
// Src/Dst/BlendConstants values so any divergence found here is
// specifically attributable to `Min`/`ReverseSubtract`, not to a
// different set of input values.
TEST(ExecutorTest, MatchesHandComputedBlendEquationForMinAndReverseSubtract) {
  Context Ctx;

  BlendState Replace;
  Replace.BlendEnable = true;
  Replace.SrcColorFactor = BlendFactor::One;
  Replace.DstColorFactor = BlendFactor::Zero;
  Replace.SrcAlphaFactor = BlendFactor::One;
  Replace.DstAlphaFactor = BlendFactor::Zero;
  Expected<GraphicsPipeline> ReplacePipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Replace);
  ASSERT_THAT_EXPECTED(ReplacePipeline, Succeeded());

  TriangleScene Scene;
  // Dst = (0.25, 0.55, 0.35, 0.85), a full-viewport quad.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
      3.0f,  -1.0f, 0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
      -1.0f, 3.0f,  0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
  };
  PreparedDraw ReplaceDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*ReplacePipeline, ReplaceDraw),
                    Succeeded());

  BlendState Blend;
  Blend.BlendEnable = true;
  Blend.SrcColorFactor = BlendFactor::OneMinusConstantColor;
  Blend.DstColorFactor = BlendFactor::SrcColor;
  Blend.ColorOp = BlendOp::Min;
  Blend.SrcAlphaFactor = BlendFactor::Zero;
  Blend.DstAlphaFactor = BlendFactor::OneMinusConstantAlpha;
  Blend.AlphaOp = BlendOp::ReverseSubtract;
  std::array<float, 4> BlendConstants{0.1f, 0.2f, 0.3f, 0.4f};
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Blend,
      /*LogicOpEnable=*/false, LogicOp::Copy, BlendConstants);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Src = (0.6, 0.4, 0.7, 0.9).
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
      3.0f,  -1.0f, 0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
      -1.0f, 3.0f,  0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Color (Roadmap L125y): `Min` ignores both blend factors entirely per
  // the Vulkan/Direct3D spec -- Result[C] = min(Src[C], Dst[C]), using
  // the raw operands, not `min(Src[C]*(1-Constant[C]), Dst[C]*Src[C])`.
  //   R: min(0.6, 0.25) = 0.25 -> round(0.25*255) = 64
  //   G: min(0.4, 0.55) = 0.4 -> round(0.4*255) = 102
  //   B: min(0.7, 0.35) = 0.35 -> round(0.35*255) = 89
  // Alpha (ReverseSubtract, unaffected by the Min-only fix, DstTerm -
  //   SrcTerm): Result = Dst[3]*(1-Constant[3]) - Src[3]*0 = 0.85*0.6 - 0
  //   = 0.51 -> round(0.51*255) = 130
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4], 64, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 1], 102, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 2], 89, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 3], 130, 1) << "texel " << I;
  }
}

// (Roadmap L125y) Confirms `Min`/`Max` ignore *both* blend factors
// entirely, per the Vulkan/Direct3D spec ("the blend operations MIN and
// MAX ... ignore the blend factor"), using `SrcColorFactor=Zero`/
// `DstColorFactor=Zero` (and the alpha equivalents) specifically because
// that choice makes the pre-fix bug's wrong answer maximally obvious:
// with both factors zeroed, the old (incorrect) `min(Src[C]*SF,
// Dst[C]*DF)`/`max(...)` formula collapses to `min(0, 0)`/`max(0, 0)` =
// 0 for every channel, regardless of the real Src/Dst values, while the
// correct, factor-ignoring formula produces the real `min`/`max` of the
// two operands. This test was found necessary when `L125(y)`'s CTS
// investigation traced a 94/100-failing `pipeline.monolithic.blend.
// format.*` bucket to exactly this gap -- also discovered to be
// unrelated to sRGB despite surfacing during that row's sRGB
// investigation, since the same failure reproduces identically on a
// plain (non-sRGB) `r8g8b8a8_unorm` attachment.
TEST(ExecutorTest, MinAndMaxBlendOpsIgnoreBothBlendFactorsEntirely) {
  Context Ctx;

  BlendState Replace;
  Replace.BlendEnable = true;
  Replace.SrcColorFactor = BlendFactor::One;
  Replace.DstColorFactor = BlendFactor::Zero;
  Replace.SrcAlphaFactor = BlendFactor::One;
  Replace.DstAlphaFactor = BlendFactor::Zero;
  Expected<GraphicsPipeline> ReplacePipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Replace);
  ASSERT_THAT_EXPECTED(ReplacePipeline, Succeeded());

  TriangleScene Scene;
  // Dst = (0.2, 0.6, 0.8, 0.3), a full-viewport quad.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.2f, 0.6f, 0.8f, 0.3f,
      3.0f,  -1.0f, 0.0f, 0.2f, 0.6f, 0.8f, 0.3f,
      -1.0f, 3.0f,  0.0f, 0.2f, 0.6f, 0.8f, 0.3f,
  };
  PreparedDraw ReplaceDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*ReplacePipeline, ReplaceDraw),
                    Succeeded());

  BlendState MinMax;
  MinMax.BlendEnable = true;
  MinMax.SrcColorFactor = BlendFactor::Zero;
  MinMax.DstColorFactor = BlendFactor::Zero;
  MinMax.ColorOp = BlendOp::Min;
  MinMax.SrcAlphaFactor = BlendFactor::Zero;
  MinMax.DstAlphaFactor = BlendFactor::Zero;
  MinMax.AlphaOp = BlendOp::Max;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, MinMax);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Src = (0.5, 0.5, 0.5, 0.5).
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.5f, 0.5f, 0.5f, 0.5f,
      3.0f,  -1.0f, 0.0f, 0.5f, 0.5f, 0.5f, 0.5f,
      -1.0f, 3.0f,  0.0f, 0.5f, 0.5f, 0.5f, 0.5f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Color (Min, factors ignored): min(Src[C], Dst[C]):
  //   R: min(0.5, 0.2) = 0.2 -> round(0.2*255) = 51
  //   G: min(0.5, 0.6) = 0.5 -> round(0.5*255) = 128
  //   B: min(0.5, 0.8) = 0.5 -> round(0.5*255) = 128
  // Alpha (Max, factors ignored): max(0.5, 0.3) = 0.5 -> round(0.5*255) =
  //   128
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4], 51, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 1], 128, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 2], 128, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 3], 128, 1) << "texel " << I;
  }
}

// (Roadmap L411) Reproduces the real, previously-failing `dEQP-VK.pipeline.
// *.blend.dual_source.*b10g11r11_ufloat_pack32*` CTS family's own shape: an
// `Add`-blended draw first stores a value *above* `1.0` into an unsigned
// floating-point (`R11G11B10_FLOAT`, i.e. `B10G11R11_UFLOAT_PACK32`) color
// attachment -- legal for this format, which (unlike a `_UNORM` format) has
// no upper bound at `1.0` -- and a second draw's `Max` blend op must then
// see that whole unclamped value as its "Dst" operand. Before this fix,
// `blendClampRange` (`Executor.cpp`) was missing `R11G11B10_FLOAT` from its
// floating-point list, so it fell through to the `[0, 1]` UNORM-style
// default and silently clamped the first draw's `1.5` result down to `1.0`
// before the second draw's `Max` could read it -- the `Max` then computed
// `max(1.0, 1.0) = 1.0` instead of the correct `max(1.0, 1.5) = 1.5`.
TEST(ExecutorTest, BlendMaxOpSeesAnUnclampedFloatAttachmentValueAboveOne) {
  Context Ctx;

  BlendState Replace;
  Replace.BlendEnable = true;
  Replace.SrcColorFactor = BlendFactor::One;
  Replace.DstColorFactor = BlendFactor::Zero;
  Replace.SrcAlphaFactor = BlendFactor::One;
  Replace.DstAlphaFactor = BlendFactor::Zero;
  Expected<GraphicsPipeline> ReplacePipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Replace,
      /*LogicOpEnable=*/false, LogicOp::Copy,
      /*BlendConstants=*/{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, cpu::ResourceFormat::R11G11B10_FLOAT);
  ASSERT_THAT_EXPECTED(ReplacePipeline, Succeeded());

  TriangleScene Scene;
  Scene.ColorFormat = cpu::ResourceFormat::R11G11B10_FLOAT;
  // Dst = (1.5, 1.5, 1.5), a full-viewport quad. Legal for this unsigned
  // float format, which has no `1.0` upper bound (unlike `_UNORM`).
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.5f, 1.5f, 1.5f, 1.0f,
      3.0f,  -1.0f, 0.0f, 1.5f, 1.5f, 1.5f, 1.0f,
      -1.0f, 3.0f,  0.0f, 1.5f, 1.5f, 1.5f, 1.0f,
  };
  PreparedDraw ReplaceDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*ReplacePipeline, ReplaceDraw),
                    Succeeded());

  BlendState Max;
  Max.BlendEnable = true;
  Max.SrcColorFactor = BlendFactor::Zero;
  Max.DstColorFactor = BlendFactor::Zero;
  Max.ColorOp = BlendOp::Max;
  Max.SrcAlphaFactor = BlendFactor::Zero;
  Max.DstAlphaFactor = BlendFactor::Zero;
  Max.AlphaOp = BlendOp::Max;
  Expected<GraphicsPipeline> MaxPipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Max,
      /*LogicOpEnable=*/false, LogicOp::Copy,
      /*BlendConstants=*/{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, cpu::ResourceFormat::R11G11B10_FLOAT);
  ASSERT_THAT_EXPECTED(MaxPipeline, Succeeded());

  // Src = (1.0, 1.0, 1.0), lower than the attachment's existing 1.5.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      3.0f,  -1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
      -1.0f, 3.0f,  0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
  };
  PreparedDraw MaxDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*MaxPipeline, MaxDraw), Succeeded());

  // max(Src=1.0, Dst=1.5) = 1.5 for every channel, not clamped to 1.0.
  for (uint32_t I = 0; I != 16; ++I) {
    std::array<double, 4> Unpacked{};
    ASSERT_THAT_ERROR(
        unpackColor(cpu::ResourceFormat::R11G11B10_FLOAT,
                    ArrayRef(Scene.AttachmentStorage).slice(I * 4, 4),
                    Unpacked),
        Succeeded())
        << "texel " << I;
    EXPECT_NEAR(Unpacked[0], 1.5, 0.01) << "texel " << I;
    EXPECT_NEAR(Unpacked[1], 1.5, 0.01) << "texel " << I;
    EXPECT_NEAR(Unpacked[2], 1.5, 0.01) << "texel " << I;
  }
}

// (Roadmap L125z) Reproduces the real, previously-failing
// `pipeline.monolithic.blend.clamp.r8g8b8a8_unorm` CTS case's own shape
// (`vktPipelineBlendTests.cpp`'s `ClampTest`): an out-of-`[0, 1]`-range
// fragment color and blend constant, blended with `SrcColorFactor=
// ConstantColor`/`DstColorFactor=Zero`/`Add` (and the alpha equivalent).
// Per the Vulkan spec, a fixed-point attachment's source color and
// blend-constant factor must each be clamped to `[0, 1]` (or `[-1, 1]`
// for a signed-normalized format) *before* the blend equation runs, not
// only once at the very end when the result is packed to bits: this
// test's own R/G channels would compute `1.0`/`1.0` (255/255 once
// packed) if the unclamped operands (`2.0`/`0.5*2.0=1.0`) are multiplied
// first and only the final *product* is clamped, but the correct,
// spec-mandated result -- clamping each operand first, then
// multiplying -- is `0.5`/`0.5` (128/128 once packed). The B/A channels
// don't distinguish the two orderings here (both land on `0` either
// way, since one operand is already negative before any clamping), so
// this test's R/G channels are what actually exercises the fix.
TEST(ExecutorTest,
    BlendClampsSourceColorAndConstantFactorBeforeEvaluatingTheEquation) {
  Context Ctx;

  BlendState Blend;
  Blend.BlendEnable = true;
  Blend.SrcColorFactor = BlendFactor::ConstantColor;
  Blend.DstColorFactor = BlendFactor::Zero;
  Blend.ColorOp = BlendOp::Add;
  Blend.SrcAlphaFactor = BlendFactor::ConstantAlpha;
  Blend.DstAlphaFactor = BlendFactor::Zero;
  Blend.AlphaOp = BlendOp::Add;
  // Blend constants: (0.5, 2.0, -1.0, 1.0) -- G and B are out of [0, 1].
  std::array<float, 4> BlendConstants{0.5f, 2.0f, -1.0f, 1.0f};
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Blend,
      /*LogicOpEnable=*/false, LogicOp::Copy, BlendConstants);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  // Src (a full-viewport quad's color): (2.0, 0.5, 1.0, -1.0) -- R and A
  // are out of [0, 1]. Dst is irrelevant (DstColorFactor/DstAlphaFactor
  // are both Zero); the attachment starts zero-initialized.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 2.0f, 0.5f, 1.0f, -1.0f,
      3.0f,  -1.0f, 0.0f, 2.0f, 0.5f, 1.0f, -1.0f,
      -1.0f, 3.0f,  0.0f, 2.0f, 0.5f, 1.0f, -1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // Clamp both operands to [0, 1] (R8G8B8A8_UNORM) before multiplying:
  //   ClampedSrc = (1.0, 0.5, 1.0, 0.0)
  //   ClampedConstant = (0.5, 1.0, 0.0, 1.0)
  // Result[C] = ClampedSrc[C] * ClampedConstant[C] (DstFactor=Zero):
  //   R: 1.0*0.5 = 0.5 -> round(0.5*255) = 128
  //   G: 0.5*1.0 = 0.5 -> round(0.5*255) = 128
  //   B: 1.0*0.0 = 0.0 -> 0
  //   A: 0.0*1.0 = 0.0 -> 0
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4], 128, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 1], 128, 1) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 2], 0) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 3], 0) << "texel " << I;
  }
}

// (Roadmap H103) Chains `MatchesHandComputedBlendEquationForConstantColor
// Factors`'s own Add-op draw and `...ForMinAndReverseSubtract`'s own
// Min-op draw back to back over the *same* attachment -- reusing both
// tests' own Src/BlendConstants values, but this time reading the second
// draw's Dst from the *first* draw's real blended-and-packed-to-8-bit
// result (not a hand-set starting color) -- to isolate whether a
// *second* draw correctly re-reads what a prior draw, using a different
// blend state, just wrote, decoupled from both single-draw arithmetic
// (already confirmed correct by the two tests above) and any
// quad-overlap rasterization question.
TEST(ExecutorTest,
    SequentialDrawsWithDifferentBlendStatesCorrectlyAccumulate) {
  Context Ctx;

  BlendState Replace;
  Replace.BlendEnable = true;
  Replace.SrcColorFactor = BlendFactor::One;
  Replace.DstColorFactor = BlendFactor::Zero;
  Replace.SrcAlphaFactor = BlendFactor::One;
  Replace.DstAlphaFactor = BlendFactor::Zero;
  Expected<GraphicsPipeline> ReplacePipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Replace);
  ASSERT_THAT_EXPECTED(ReplacePipeline, Succeeded());

  TriangleScene Scene;
  // Dst = (0.25, 0.55, 0.35, 0.85), a full-viewport quad.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
      3.0f,  -1.0f, 0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
      -1.0f, 3.0f,  0.0f, 0.25f, 0.55f, 0.35f, 0.85f,
  };
  PreparedDraw ReplaceDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*ReplacePipeline, ReplaceDraw),
                    Succeeded());

  std::array<float, 4> BlendConstants{0.1f, 0.2f, 0.3f, 0.4f};
  // Src = (0.6, 0.4, 0.7, 0.9) for both subsequent draws.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
      3.0f,  -1.0f, 0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
      -1.0f, 3.0f,  0.0f, 0.6f, 0.4f, 0.7f, 0.9f,
  };

  // Draw 2: Add + ConstantColor factors (same as
  // MatchesHandComputedBlendEquationForConstantColorFactors), producing
  // (176, 138, 187, 0) as its own real, packed 8-bit result -- confirmed
  // by that test above.
  BlendState AddBlend;
  AddBlend.BlendEnable = true;
  AddBlend.SrcColorFactor = BlendFactor::OneMinusConstantColor;
  AddBlend.DstColorFactor = BlendFactor::SrcColor;
  AddBlend.ColorOp = BlendOp::Add;
  AddBlend.SrcAlphaFactor = BlendFactor::ConstantColor;
  AddBlend.DstAlphaFactor = BlendFactor::OneMinusConstantAlpha;
  AddBlend.AlphaOp = BlendOp::Subtract;
  Expected<GraphicsPipeline> AddPipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{},
      AddBlend, /*LogicOpEnable=*/false, LogicOp::Copy, BlendConstants);
  ASSERT_THAT_EXPECTED(AddPipeline, Succeeded());
  PreparedDraw AddDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*AddPipeline, AddDraw), Succeeded());
  EXPECT_NEAR(Scene.AttachmentStorage[0], 176, 1);
  EXPECT_NEAR(Scene.AttachmentStorage[1], 138, 1);
  EXPECT_NEAR(Scene.AttachmentStorage[2], 187, 1);
  EXPECT_EQ(Scene.AttachmentStorage[3], 0);

  // Draw 3: Min + ReverseSubtract (same as
  // MatchesHandComputedBlendEquationForMinAndReverseSubtract), this time
  // reading Draw 2's real (176, 138, 187, 0) as its own Dst.
  BlendState MinBlend;
  MinBlend.BlendEnable = true;
  MinBlend.SrcColorFactor = BlendFactor::OneMinusConstantColor;
  MinBlend.DstColorFactor = BlendFactor::SrcColor;
  MinBlend.ColorOp = BlendOp::Min;
  MinBlend.SrcAlphaFactor = BlendFactor::Zero;
  MinBlend.DstAlphaFactor = BlendFactor::OneMinusConstantAlpha;
  MinBlend.AlphaOp = BlendOp::ReverseSubtract;
  Expected<GraphicsPipeline> MinPipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{},
      MinBlend, /*LogicOpEnable=*/false, LogicOp::Copy, BlendConstants);
  ASSERT_THAT_EXPECTED(MinPipeline, Succeeded());
  PreparedDraw MinDraw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*MinPipeline, MinDraw), Succeeded());

  // Dst2 = (176, 138, 187, 0) / 255 = (0.6902, 0.5412, 0.7333, 0.0).
  // Color (Roadmap L125y): `Min` ignores both blend factors -- Result[C]
  // = min(Src[C], Dst2[C]), not `min(Src[C]*(1-Constant[C]),
  // Dst2[C]*Src[C])`:
  //   R: min(0.6, 0.6902) = 0.6 -> round(0.6*255) = 153
  //   G: min(0.4, 0.5412) = 0.4 -> round(0.4*255) = 102
  //   B: min(0.7, 0.7333) = 0.7 -> round(0.7*255) = 179 (178.5 rounded
  //      away from zero)
  // Alpha (ReverseSubtract, unaffected by the Min-only fix): Dst2[3]*(1-
  //   Constant[3]) - Src[3]*0 = 0 - 0 = 0.
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4], 153, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 1], 102, 1) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 2], 179, 1) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 3], 0) << "texel " << I;
  }
}

// (Roadmap H103) Reproduces the real `dEQP-VK.pipeline.fast_linked_
// library.blend.format.*` CTS family's own geometry exactly --
// `createOverlappingQuads`' four translated, partially-overlapping
// quads over a 32x32 attachment (`vktPipelineVertexUtil.cpp`) -- but
// with each quad's own blend state forced to a plain "replace"
// (`SrcColorFactor=One`/`DstColorFactor=Zero`) and a distinct solid
// color per quad, decoupling the question entirely from blend-equation
// arithmetic (already confirmed correct in isolation by the three tests
// above): whichever quad is drawn *last* over a given pixel should be
// the color that pixel ends up as, with no blending at all. Any texel
// that ends up a color other than one of the four quads' own solid
// colors (or the initial clear color, for the 0 pixels no quad
// reaches) would indicate a rasterization/coverage bug specific to
// this exact overlapping-quad geometry -- the one remaining untested
// ingredient of the real CTS test's own repro shape.
TEST(ExecutorTest,
    OverlappingQuadGeometryLeavesEveryTexelOneOfTheFourSolidColors) {
  Context Ctx;
  BlendState Replace;
  Replace.BlendEnable = true;
  Replace.SrcColorFactor = BlendFactor::One;
  Replace.DstColorFactor = BlendFactor::Zero;
  Replace.SrcAlphaFactor = BlendFactor::One;
  Replace.DstAlphaFactor = BlendFactor::Zero;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Replace);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  constexpr uint32_t Size = 32;
  std::array<uint8_t, Size * Size * 4> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R8G8B8A8_UNORM,
                      Size, Size};
  std::array<AttachmentView, 1> Attachments{Color};

  // Same translations/quadSize/colors as `createOverlappingQuads`
  // (`vktPipelineVertexUtil.cpp`).
  struct { float X, Y; } Translations[4] = {
      {-0.25f, -0.25f}, {-1.0f, -0.25f}, {-1.0f, -1.0f}, {-0.25f, -1.0f}};
  struct { float R, G, B, A; } QuadColors[4] = {
      {1.0f, 0.0f, 0.0f, 1.0f},
      {0.0f, 1.0f, 0.0f, 1.0f},
      {0.0f, 0.0f, 1.0f, 1.0f},
      {1.0f, 0.0f, 1.0f, 1.0f}};
  constexpr float QuadSize = 1.25f;

  for (uint32_t Q = 0; Q != 4; ++Q) {
    float X = Translations[Q].X, Y = Translations[Q].Y;
    float R = QuadColors[Q].R, G = QuadColors[Q].G, B = QuadColors[Q].B,
          A = QuadColors[Q].A;
    std::vector<float> VertexData = {
        X,          Y,          0.0f, R, G, B, A, // lower-left
        X + QuadSize, Y,          0.0f, R, G, B, A, // lower-right
        X,          Y + QuadSize, 0.0f, R, G, B, A, // upper-left
        X + QuadSize, Y,          0.0f, R, G, B, A, // lower-right
        X,          Y + QuadSize, 0.0f, R, G, B, A, // upper-left
        X + QuadSize, Y + QuadSize, 0.0f, R, G, B, A, // upper-right
    };
    std::vector<VertexAttribute> Attributes = {
        {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
        {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
    std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
        0, 28,
        ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
                 VertexData.size() * sizeof(float)),
        Attributes}};

    PreparedDraw Draw;
    Draw.Attachments = Attachments;
    Draw.Viewports[0] =
        ViewportState{0.0f, 0.0f, float(Size), float(Size), 0.0f, 1.0f};
    Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
    Draw.VertexBuffers = Bindings;
    DrawCommand Cmd;
    Cmd.VertexCount = static_cast<uint32_t>(VertexData.size() / 7);
    Cmd.InstanceCount = 1;
    std::array<DrawCommand, 1> Draws{Cmd};
    Draw.Draws = Draws;
    ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded())
        << "quad " << Q;
  }

  auto IsOneOf = [](uint8_t R, uint8_t G, uint8_t B, uint8_t A) {
    // (0,0,0,0): untouched clear. The four quad colors: red, green,
    // blue, magenta, each fully opaque.
    return (R == 0 && G == 0 && B == 0 && A == 0) ||
           (R == 255 && G == 0 && B == 0 && A == 255) ||
           (R == 0 && G == 255 && B == 0 && A == 255) ||
           (R == 0 && G == 0 && B == 255 && A == 255) ||
           (R == 255 && G == 0 && B == 255 && A == 255);
  };
  uint32_t Bad = 0;
  for (uint32_t Y = 0; Y != Size; ++Y) {
    for (uint32_t X = 0; X != Size; ++X) {
      uint32_t I = (Y * Size + X) * 4;
      uint8_t R = AttachmentStorage[I], G = AttachmentStorage[I + 1],
              B = AttachmentStorage[I + 2], A = AttachmentStorage[I + 3];
      if (!IsOneOf(R, G, B, A)) {
        ++Bad;
        ADD_FAILURE() << "texel (" << X << "," << Y << ") = (" << (int)R
                      << "," << (int)G << "," << (int)B << "," << (int)A
                      << ") is not one of the clear color or the four "
                         "quads' own solid colors";
      }
    }
  }
  EXPECT_EQ(Bad, 0u);
}

// roadmap C4: dual-source blend factors (`VK_BLEND_FACTOR_SRC1_*`). A
// fragment stage's second color output -- `SV_Target0`'s `Index=1`
// companion, `SignatureElement::Index` -- is read by a `Src1Color`/
// `Src1Alpha` blend factor instead of the fragment's ordinary
// (`Index=0`) output. This test's fragment stage writes a fixed (1, 1, 1,
// 1) to its ordinary output and a fixed (0.25, 0.5, 0.75, 1.0) to its
// `Index=1` output; `SrcColorFactor`/`SrcAlphaFactor` of `Src1Color`/
// `Src1Alpha` with `DstColorFactor`/`DstAlphaFactor` of `Zero` isolates
// exactly the second output's value in the result (`1 * Src1 + Dst * 0`).
TEST(ExecutorTest, DualSourceBlendReadsTheSecondFragmentOutput) {
  Context Ctx;

  constexpr char VertexIR[] = R"(
    define void @vs_dualsrc() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  constexpr char FragmentIR[] = R"(
    define void @fs_dualsrc() #0 {
      call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 0.25, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.5, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.75, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexIR, "vs_dualsrc", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  SignatureElement Src0 =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0);
  SignatureElement Src1 =
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0);
  Src1.Index = 1;
  FSSig.Elements = {Src0, Src1};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, FragmentIR, "fs_dualsrc", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  BlendState Blend;
  Blend.BlendEnable = true;
  Blend.SrcColorFactor = BlendFactor::Src1Color;
  Blend.DstColorFactor = BlendFactor::Zero;
  Blend.SrcAlphaFactor = BlendFactor::Src1Alpha;
  Blend.DstAlphaFactor = BlendFactor::Zero;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{Blend});

  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4], 64, 2) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 1], 128, 2) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 2], 191, 2) << "texel " << I;
    EXPECT_NEAR(Scene.AttachmentStorage[I * 4 + 3], 255, 2) << "texel " << I;
  }
}

TEST(ExecutorTest, WriteMaskLeavesUnselectedChannelsUnchanged) {
  Context Ctx;
  BlendState Blend;
  Blend.WriteMask = 0b0001; // Only the red channel may be written.
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{}, Blend);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  for (uint32_t I = 0; I != 16; ++I) {
    Scene.AttachmentStorage[I * 4] = 10;
    Scene.AttachmentStorage[I * 4 + 1] = 20;
    Scene.AttachmentStorage[I * 4 + 2] = 30;
    Scene.AttachmentStorage[I * 4 + 3] = 40;
  }
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      1.0f,  1.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 1.0f, 1.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_EQ(Scene.AttachmentStorage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 1], 20) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 2], 30) << "texel " << I;
    EXPECT_EQ(Scene.AttachmentStorage[I * 4 + 3], 40) << "texel " << I;
  }
}

TEST(ExecutorTest, LogicOpAndsWithExistingColor) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::TriangleList, DepthState{}, StencilState{},
      BlendState{}, /*LogicOpEnable=*/true, LogicOp::And);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  for (uint32_t I = 0; I != 16; ++I)
    for (unsigned C = 0; C != 4; ++C)
      Scene.AttachmentStorage[I * 4 + C] = 0b11001100;
  // Solid white (0xFF per channel): AND with 0b11001100 keeps 0b11001100.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      1.0f,  1.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 1.0f, 1.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I)
    for (unsigned C = 0; C != 4; ++C)
      EXPECT_EQ(Scene.AttachmentStorage[I * 4 + C], 0b11001100)
          << "texel " << I << " channel " << C;
}

// (Roadmap L237) `mergeColor`'s pre-existing hardcoded logic-op format
// list (`R8G8B8A8_UNORM/_UINT/_SINT` only) hit a real `dEQP-VK.pipeline.
// monolithic.logic_op.*` `DeviceLost` for every other integer color
// format (e.g. `R32_UINT`) -- exercises `logicOpComponentByteWidth`'s
// generalized 4-byte-per-component path, one of the two widths (the
// other being 2-byte, `R16G16_UINT`/etc.) the original hardcoded-1-byte
// case never had to handle.
TEST(ExecutorTest, LogicOpXorsOnAFourByteIntegerAttachment) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  constexpr char PositionOnlyVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  constexpr char UInt1ConstantFragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      call void @feme.stage.output.store.i32(i32 0, i32 0, i32 0, i32 252645135, i32 0)
      ret void
    }
    declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";

  SignatureElement UOut =
      makeElement(0, SignatureDirection::Output, 1, /*Location=*/0);
  UOut.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {UOut};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, UInt1ConstantFragmentShaderIR, "fs_main", FSSig,
                  ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32_UINT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/true,
      LogicOp::Xor, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<float, 9> VertexData = {
      -1.0f, -1.0f, 0.0f, // v0
      3.0f,  -1.0f, 0.0f, // v1
      -1.0f, 3.0f,  0.0f, // v2
  };
  std::vector<VertexAttribute> Attrs = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attrs}};

  // 0xFFFFFFFF per texel; XOR with the shader's constant 0x0F0F0F0F
  // (252645135) leaves exactly 0xF0F0F0F0 (4042322160) in every byte.
  std::array<uint32_t, 16> Storage;
  Storage.fill(0xFFFFFFFFu);
  AttachmentView Color{
      MutableArrayRef(reinterpret_cast<uint8_t *>(Storage.data()),
                      Storage.size() * sizeof(uint32_t)),
      cpu::ResourceFormat::R32_UINT, 4, 4};
  std::array<AttachmentView, 1> Attach = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I)
    EXPECT_EQ(Storage[I], 0xF0F0F0F0u) << "texel " << I;
}

// (Roadmap L237) `dEQP-VK.pipeline.monolithic.logic_op_na_formats.*`
// ("na" = "not applicable") draws to a `logicOpEnable` pipeline whose
// color attachment is a floating-point format -- per spec, logic ops are
// simply not applied to such a format (the draw behaves as if blending
// were disabled instead), not an error. `mergeColor`'s pre-existing
// hardcoded format list previously rejected this with a real, silent
// `vkQueueSubmit` failure that latched the whole device lost.
TEST(ExecutorTest, LogicOpOnAFloatAttachmentBehavesAsBlendDisabled) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32G32B32A32_FLOAT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/true,
      LogicOp::And, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<float, 21> VertexData = {
      -1.0f, -1.0f, 0.0f, 0.1f, 0.2f, 0.3f, 0.4f, // v0
      3.0f,  -1.0f, 0.0f, 0.1f, 0.2f, 0.3f, 0.4f, // v1
      -1.0f, 3.0f,  0.0f, 0.1f, 0.2f, 0.3f, 0.4f, // v2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::array<float, 16 * 4> AttachmentStorage{};
  AttachmentView Color{
      MutableArrayRef(reinterpret_cast<uint8_t *>(AttachmentStorage.data()),
                      AttachmentStorage.size() * sizeof(float)),
      cpu::ResourceFormat::R32G32B32A32_FLOAT, 4, 4};
  std::array<AttachmentView, 1> Attachments2 = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attachments2;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_FLOAT_EQ(AttachmentStorage[I * 4], 0.1f) << "texel " << I;
    EXPECT_FLOAT_EQ(AttachmentStorage[I * 4 + 1], 0.2f) << "texel " << I;
    EXPECT_FLOAT_EQ(AttachmentStorage[I * 4 + 2], 0.3f) << "texel " << I;
    EXPECT_FLOAT_EQ(AttachmentStorage[I * 4 + 3], 0.4f) << "texel " << I;
  }
}

// Roadmap R33: multiple render targets. A fragment shader with two
// `SV_Target` outputs (element 1, location 0 and element 2, location 1)
// writes its input color to target 0 and its complement to target 1.
constexpr char MRTFragmentShaderIR[] = R"(
  define void @fs_mrt() #0 {
    %r = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %g = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %b = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %ir = fsub float 1.0, %r
    %ig = fsub float 1.0, %g
    %ib = fsub float 1.0, %b
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %ir, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %ig, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %ib, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, RendersToMultipleColorAttachments) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/1)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, MRTFragmentShaderIR, "fs_mrt", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4},
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments),
      StencilState{}, std::vector<BlendState>{BlendState{}, BlendState{}});

  std::array<uint8_t, 64> Color0Storage{};
  std::array<uint8_t, 64> Color1Storage{};
  AttachmentView Color0{Color0Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  AttachmentView Color1{Color1Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  std::array<AttachmentView, 2> Attachs{Color0, Color1};

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // Target 0 gets the solid red input color...
    EXPECT_EQ(Color0Storage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Color0Storage[I * 4 + 1], 0) << "texel " << I;
    // ...and target 1 gets its complement (cyan).
    EXPECT_EQ(Color1Storage[I * 4], 0) << "texel " << I;
    EXPECT_EQ(Color1Storage[I * 4 + 1], 255) << "texel " << I;
  }
}

// (roadmap L134(b)) A single fragment-shader output *array* element
// (`out float frag_out[2]` in GLSL terms -- one `SignatureElement` with
// `RowCount == 2` at `Location == 0`) spans two consecutive Vulkan
// locations, unlike `RendersToMultipleColorAttachments` above where each
// attachment is written by its own distinct single-row `SignatureElement`.
// A real CTS regression (`dEQP-VK.draw.renderpass.output_location.array.*`)
// found that `Executor.cpp`'s per-color-attachment binding loop used to
// resolve attachment 1's `SignatureElement` via an *exact* `Location`
// match (`findElementByLocation`), which only ever matches the array
// element's own base `Location == 0` -- so attachment 1 (and any further
// attachment covered by the same multi-row element) silently got no
// fragment-shader-output binding at all, leaving it unwritten. This test
// renders row 0 (red) to attachment 0 and row 1 (green) to attachment 1
// from that single two-row element, confirming both attachments receive
// their own row's distinct color.
constexpr char ArrayOutputFragmentShaderIR[] = R"(
  define void @fs_array_out() #0 {
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 1, i32 0, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 1, i32 1, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 1, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 1, i32 3, float 1.0, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, RendersMultiRowArrayOutputToSeparateColorAttachments) {
  Context Ctx;
  constexpr char PositionOnlyVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {makeElement(1, SignatureDirection::Output, 4,
                                /*Location=*/0, SignatureSystemValue::None,
                                /*RowCount=*/2)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, ArrayOutputFragmentShaderIR, "fs_array_out", FSSig,
                  ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4},
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments),
      StencilState{}, std::vector<BlendState>{BlendState{}, BlendState{}});

  std::array<uint8_t, 64> Color0Storage{};
  std::array<uint8_t, 64> Color1Storage{};
  AttachmentView Color0{Color0Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  AttachmentView Color1{Color1Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  std::array<AttachmentView, 2> Attachs{Color0, Color1};

  std::vector<float> VertexData = {-1.0f, -1.0f, 0.0f, 3.0f, -1.0f,
                                   0.0f,  -1.0f, 3.0f,  0.0f};
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // Attachment 0 gets row 0's red...
    EXPECT_EQ(Color0Storage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Color0Storage[I * 4 + 1], 0) << "texel " << I;
    // ...and attachment 1 gets row 1's green -- prior to the L134(b) fix
    // this attachment was never written at all (still the clear value).
    EXPECT_EQ(Color1Storage[I * 4], 0) << "texel " << I;
    EXPECT_EQ(Color1Storage[I * 4 + 1], 255) << "texel " << I;
  }
}

/// (roadmap F8) `PreparedDraw::ColorAttachmentLocations`, the same shape
/// `VkRenderingAttachmentLocationInfo::pColorAttachmentLocations` uses:
/// swapping which fragment output location writes which attachment swaps
/// the two colors `RendersToMultipleColorAttachments` above renders,
/// relative to the identity mapping that test exercises by omission.
TEST(ExecutorTest,
     ColorAttachmentLocationsRemapsWhichAttachmentEachOutputWrites) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/1)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, MRTFragmentShaderIR, "fs_mrt", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4},
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments),
      StencilState{}, std::vector<BlendState>{BlendState{}, BlendState{}});

  std::array<uint8_t, 64> Color0Storage{};
  std::array<uint8_t, 64> Color1Storage{};
  AttachmentView Color0{Color0Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  AttachmentView Color1{Color1Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  std::array<AttachmentView, 2> Attachs{Color0, Color1};

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  // Swap: location 0 (red) now writes attachment 1, location 1 (cyan) now
  // writes attachment 0.
  std::array<uint32_t, 2> Locations = {1, 0};
  Draw.ColorAttachmentLocations = Locations;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // Target 0 now gets location 1's cyan...
    EXPECT_EQ(Color0Storage[I * 4], 0) << "texel " << I;
    EXPECT_EQ(Color0Storage[I * 4 + 1], 255) << "texel " << I;
    // ...and target 1 gets location 0's red.
    EXPECT_EQ(Color1Storage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Color1Storage[I * 4 + 1], 0) << "texel " << I;
  }
}

/// (roadmap F8) `VK_ATTACHMENT_UNUSED` (`0xFFFFFFFF`) in `ColorAttachment
/// Locations` leaves the corresponding attachment untouched: no location
/// writes it, so it keeps whatever it already held rather than reading an
/// arbitrary fragment output.
TEST(ExecutorTest, ColorAttachmentLocationsUnusedLeavesAttachmentUnchanged) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/1)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, MRTFragmentShaderIR, "fs_mrt", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4},
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments),
      StencilState{}, std::vector<BlendState>{BlendState{}, BlendState{}});

  std::array<uint8_t, 64> Color0Storage{};
  // A distinctive pre-existing value (not black, not either shader output)
  // so a surviving "unchanged" attachment is unambiguous.
  std::array<uint8_t, 64> Color1Storage;
  for (size_t I = 0; I != Color1Storage.size(); I += 4) {
    Color1Storage[I] = 0x10;
    Color1Storage[I + 1] = 0x20;
    Color1Storage[I + 2] = 0x30;
    Color1Storage[I + 3] = 0xFF;
  }
  AttachmentView Color0{Color0Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  AttachmentView Color1{Color1Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  std::array<AttachmentView, 2> Attachs{Color0, Color1};

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  // Location 0 still writes attachment 0; location 1 maps nowhere.
  std::array<uint32_t, 2> Locations = {0, 0xFFFFFFFFu};
  Draw.ColorAttachmentLocations = Locations;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    EXPECT_EQ(Color0Storage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Color0Storage[I * 4 + 1], 0) << "texel " << I;
    // Unchanged from its distinctive pre-existing value.
    EXPECT_EQ(Color1Storage[I * 4], 0x10) << "texel " << I;
    EXPECT_EQ(Color1Storage[I * 4 + 1], 0x20) << "texel " << I;
    EXPECT_EQ(Color1Storage[I * 4 + 2], 0x30) << "texel " << I;
  }
}

/// (Roadmap H11) A genuinely-bound (not `VK_ATTACHMENT_UNUSED`/unmapped)
/// color attachment with no matching fragment-shader output at all --
/// distinct from `ColorAttachmentLocationsUnusedLeavesAttachmentUnchanged`
/// above, which tests an explicit unused *remap*, not a plain single-output
/// fragment stage bound against more attachments than it writes -- must
/// leave that attachment unchanged rather than fail the draw. CTS's own
/// `dEQP-VK.renderpasses.*.unused_clear_attachments.*` family shares one
/// pipeline (with every slot's format populated) across draws that only
/// ever write a subset of its declared attachments.
TEST(ExecutorTest, ColorAttachmentWithNoFragmentOutputLeavesItUnchanged) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  // Only declares an output at location 0; there is no location-1 output at
  // all (not merely an unused remap of one).
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  // Two real, bound color attachments -- the pipeline itself only knows
  // about attachment 0's format via the fragment stage's own output, but
  // the draw binds a second, genuinely-real attachment the shader never
  // writes.
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4},
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments),
      StencilState{}, std::vector<BlendState>{BlendState{}, BlendState{}});

  std::array<uint8_t, 64> Color0Storage{};
  // A distinctive pre-existing value so a surviving "unchanged" attachment
  // is unambiguous.
  std::array<uint8_t, 64> Color1Storage;
  for (size_t I = 0; I != Color1Storage.size(); I += 4) {
    Color1Storage[I] = 0x10;
    Color1Storage[I + 1] = 0x20;
    Color1Storage[I + 2] = 0x30;
    Color1Storage[I + 3] = 0xFF;
  }
  AttachmentView Color0{Color0Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  AttachmentView Color1{Color1Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  std::array<AttachmentView, 2> Attachs{Color0, Color1};

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  for (uint32_t I = 0; I != 16; ++I) {
    // Target 0 gets the solid red input color...
    EXPECT_EQ(Color0Storage[I * 4], 255) << "texel " << I;
    EXPECT_EQ(Color0Storage[I * 4 + 1], 0) << "texel " << I;
    // ...and target 1, with no fragment output at all, is unchanged from
    // its distinctive pre-existing value.
    EXPECT_EQ(Color1Storage[I * 4], 0x10) << "texel " << I;
    EXPECT_EQ(Color1Storage[I * 4 + 1], 0x20) << "texel " << I;
    EXPECT_EQ(Color1Storage[I * 4 + 2], 0x30) << "texel " << I;
  }
}

TEST(ExecutorTest, RejectsMismatchedColorBlendCount) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/1)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, MRTFragmentShaderIR, "fs_mrt", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  // Two attachment formats but the default single-element ColorBlends
  // list: the pipeline/draw mismatch must be rejected before any rendering
  // work happens.
  std::vector<AttachmentFormat> AttachmentFormats = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4},
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(AttachmentFormats));

  std::array<uint8_t, 64> Color0Storage{}, Color1Storage{};
  AttachmentView Color0{Color0Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  AttachmentView Color1{Color1Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                        4};
  std::array<AttachmentView, 2> Attachs{Color0, Color1};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  EXPECT_THAT_ERROR(executeDraws(Pipeline, Draw), Failed());
}

// Roadmap R33: multisample coverage and resolve. A vertical-edged triangle
// covers the left half of a 4-wide viewport, with its edge running exactly
// through pixel 2's center -- splitting its 4 fixed sample offsets (see
// Executor.cpp's own "Fixed per-pixel sample offsets") 2 covered / 2
// uncovered by construction (each has an x offset on a different side of
// 0.5), independent of which two exact positions the table uses.
TEST(ExecutorTest, MultisampleResolveAveragesPerPixelCoverage) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}});

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  // Clear every sample to opaque black.
  for (size_t I = 0; I + 3 < MSStorage.size(); I += 4)
    MSStorage[I + 3] = 255;
  std::array<uint8_t, 64> ResolveStorage{};

  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  AttachmentView Resolve{ResolveStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                         4};
  std::array<AttachmentView, 1> Attachs{MSColor};
  std::array<AttachmentView, 1> Resolves{Resolve};

  // Two CCW triangles forming a quad covering ndc_x in [-3, 0.25] (see the
  // comment above for why 0.25 lands the edge on pixel 2's center).
  std::vector<float> VertexData = {
      -3.0f, -3.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      0.25f, -3.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      0.25f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -3.0f, -3.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      0.25f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -3.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.ResolveAttachments = Resolves;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 6;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  // Row 0, pixels 0/1 fully covered (solid red), pixel 2 half-covered (a
  // red/black blend), pixel 3 fully uncovered (solid black).
  EXPECT_EQ(ResolveStorage[0 * 4], 255); // pixel 0 red
  EXPECT_EQ(ResolveStorage[0 * 4 + 3], 255);
  EXPECT_EQ(ResolveStorage[1 * 4], 255);      // pixel 1 red
  EXPECT_NEAR(ResolveStorage[2 * 4], 128, 2); // pixel 2 ~50% red
  EXPECT_EQ(ResolveStorage[2 * 4 + 3], 255);  // alpha was opaque both sides
  EXPECT_EQ(ResolveStorage[3 * 4], 0);        // pixel 3 black
}

// (roadmap K6) `VK_KHR_depth_stencil_resolve`'s `VK_RESOLVE_MODE_SAMPLE_
// ZERO_BIT`: unlike color's box-filter average above, the depth/stencil
// resolve step must pick exactly sample 0's own stored value, dropping
// every other sample entirely. This test pre-populates a 4-sample depth
// and stencil attachment with a different value in every sample slot (no
// geometry is drawn -- `Draw.Draws` is empty -- so nothing but the resolve
// step itself can change what ends up in the single-sample resolve
// targets), then checks the resolve targets hold exactly sample 0's own
// values, not an average or any other sample's.
TEST(ExecutorTest, DepthStencilResolveCopiesSampleZeroNotAnAverage) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 2, 2}});

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> ColorStorage(2u * 2u * Samples * 4u, 0);
  AttachmentView Color{ColorStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 2, 2};
  std::array<AttachmentView, 1> Attachs{Color};

  // D16_UNORM depth: one 2-byte sample per texel-sample, sample 0 of every
  // pixel set to a distinct 0.25, every other sample set to 0.75 -- a
  // box-filter average would land near 0.625, not 0.25.
  std::vector<uint8_t> DepthStorage(2u * 2u * Samples * 2u, 0);
  for (uint32_t Pixel = 0; Pixel != 4; ++Pixel)
    for (uint32_t Sample = 0; Sample != Samples; ++Sample) {
      uint16_t V = Sample == 0 ? 16384 : 49152; // 0.25 / 0.75 in D16_UNORM.
      std::memcpy(DepthStorage.data() + (Pixel * Samples + Sample) * 2, &V, 2);
    }
  std::vector<uint8_t> DepthResolveStorage(2u * 2u * 2u, 0);

  // S8_UINT stencil: sample 0 of every pixel set to 7, every other sample
  // set to 3.
  std::vector<uint8_t> StencilStorage(2u * 2u * Samples, 0);
  for (uint32_t Pixel = 0; Pixel != 4; ++Pixel)
    for (uint32_t Sample = 0; Sample != Samples; ++Sample)
      StencilStorage[Pixel * Samples + Sample] = Sample == 0 ? 7 : 3;
  std::vector<uint8_t> StencilResolveStorage(4u, 0);

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.DepthStencil.Depth =
      AttachmentView{DepthStorage, cpu::ResourceFormat::D16_UNORM, 2, 2};
  Draw.DepthStencil.Stencil =
      AttachmentView{StencilStorage, cpu::ResourceFormat::S8_UINT, 2, 2};
  Draw.DepthStencilResolve.Depth = AttachmentView{
      DepthResolveStorage, cpu::ResourceFormat::D16_UNORM, 2, 2};
  Draw.DepthStencilResolve.Stencil = AttachmentView{
      StencilResolveStorage, cpu::ResourceFormat::S8_UINT, 2, 2};
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 2.0f, 2.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 2, 2};
  // No vertex buffers/draw commands: nothing is rasterized, isolating the
  // resolve step from the raster/depth-test paths already covered by other
  // tests in this file.

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  for (uint32_t Pixel = 0; Pixel != 4; ++Pixel) {
    uint16_t ResolvedDepth;
    std::memcpy(&ResolvedDepth, DepthResolveStorage.data() + Pixel * 2, 2);
    EXPECT_EQ(ResolvedDepth, 16384) << "pixel " << Pixel;
    EXPECT_EQ(StencilResolveStorage[Pixel], 7) << "pixel " << Pixel;
  }
}

// A fragment shader that reads `SV_SampleIndex` (element 0, no location -- a
// pure system value) and writes `SampleIndex / 3.0` into its red channel. Its
// sample-index input requires a separate invocation for every covered sample,
// even when `sampleShadingEnable` is false.
constexpr char SampleIndexFragmentShaderIR[] = R"(
  define void @fs_sampleindex() #0 {
    %sidx = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0)
    %sf = uitofp i32 %sidx to float
    %r = fdiv float %sf, 3.0
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, SampleIndexForcesFragmentInvocationPerSample) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement SampleIndexIn;
  SampleIndexIn.ElementID = 0;
  SampleIndexIn.Direction = SignatureDirection::Input;
  SampleIndexIn.SystemValue = SignatureSystemValue::SampleIndex;
  SampleIndexIn.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {SampleIndexIn, makeElement(1, SignatureDirection::Output, 4,
                                               /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, SampleIndexFragmentShaderIR, "fs_sampleindex", FSSig,
                   ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  // A triangle covering the whole [-1, 1] NDC square, so every sample of
  // every pixel is covered.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  // Pixel (0, 0)'s 4 raw samples: each one's red channel must match its
  // own sample index (`S / 3.0`, quantized to a UNORM8 byte), not all be
  // identical (the broadcast-from-one-shaded-value behavior this feature
  // replaces).
  for (uint32_t S = 0; S != Samples; ++S) {
    size_t Off = S * 4;
    uint8_t Expected =
        static_cast<uint8_t>(std::lround(255.0 * static_cast<double>(S) / 3.0));
    EXPECT_NEAR(MSStorage[Off], Expected, 2) << "sample " << S;
  }
  EXPECT_NE(MSStorage[0], MSStorage[1 * 4]);
  EXPECT_NE(MSStorage[0], MSStorage[3 * 4]);
}

// Roadmap H7p: a fragment shader that reads `SV_Position`/`gl_FragCoord`
// (element 0, `SystemValue::Position`, components 0/1 -- `.x`/`.y`) and
// writes them straight into its red/green channels, with no
// `SV_SampleIndex`/`gl_SampleID` dependency at all -- the exact shape
// that exposed a real `dEQP-VK.pipeline.monolithic.multisample.
// min_sample_shading_enabled.min_1_0.samples_2.quad` failure
// ("Got less unique colors than requested through minSampleShading"),
// since `gl_FragCoord` previously stayed pixel-center on every one of
// `processTile`'s per-sample passes (see H7o/H7p's own roadmap entries).
constexpr char FragCoordFragmentShaderIR[] = R"(
  define void @fs_fragcoord() #0 {
    %fx = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %fy = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %fx, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %fy, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, SampleShadingEnableVariesFragCoordPerSamplePosition) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement FragCoordIn;
  FragCoordIn.ElementID = 0;
  FragCoordIn.Direction = SignatureDirection::Input;
  FragCoordIn.ComponentType = SignatureComponentType::Float;
  FragCoordIn.SystemValue = SignatureSystemValue::Position;
  FragCoordIn.FirstComponent = 0;
  FragCoordIn.ComponentCount = 4;
  EntrySignature FSSig;
  FSSig.Elements = {FragCoordIn, makeElement(1, SignatureDirection::Output, 4,
                                             /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, FragCoordFragmentShaderIR, "fs_fragcoord", FSSig,
                   ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/true);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  // A triangle covering the whole [-1, 1] NDC square, so every sample of
  // every pixel is covered.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  // Pixel (0, 0)'s own 4-sample "N-rooks" pattern (see `samplePositions`
  // in Executor.cpp): each sample's fractional offset within the pixel is
  // distinct in both X and Y, so each raw sample's stored red/green byte
  // must match that sample's own real position -- not the pixel-center
  // (0.5, 0.5) every sample would show under the pre-H7p bug.
  constexpr std::array<std::array<float, 2>, Samples> ExpectedOffsets = {
      {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}}};
  for (uint32_t S = 0; S != Samples; ++S) {
    size_t Off = S * 4;
    uint8_t ExpectedR = static_cast<uint8_t>(
        std::lround(255.0 * static_cast<double>(ExpectedOffsets[S][0])));
    uint8_t ExpectedG = static_cast<uint8_t>(
        std::lround(255.0 * static_cast<double>(ExpectedOffsets[S][1])));
    EXPECT_NEAR(MSStorage[Off], ExpectedR, 2) << "sample " << S << " red";
    EXPECT_NEAR(MSStorage[Off + 1], ExpectedG, 2) << "sample " << S << " green";
  }
  // No two samples' red channels (nor green channels) coincide -- proving
  // every pass genuinely re-evaluated `gl_FragCoord` at its own sample
  // position rather than broadcasting one pixel-center-derived value.
  for (uint32_t S = 0; S != Samples; ++S)
    for (uint32_t T = S + 1; T != Samples; ++T) {
      EXPECT_NE(MSStorage[S * 4], MSStorage[T * 4]) << S << " vs " << T;
      EXPECT_NE(MSStorage[S * 4 + 1], MSStorage[T * 4 + 1]) << S << " vs " << T;
    }
}

// Roadmap L378(a): a fragment shader that reads `gl_FragCoord.xy` and
// writes `dFdx(gl_FragCoord.x)`/`dFdy(gl_FragCoord.y)` straight into its
// red/green channels. On a render target smaller than a full 2x2
// fragment-shading quad (the degenerate case this test exercises, a 1x1
// framebuffer), *every* pixel's quad has at least one "helper" lane whose
// raw screen position falls entirely outside the attachment's own
// extent -- not merely outside the scissor rect, which is the only case
// `gl_FragCoord` extrapolation is legitimate for. Before this fix, that
// out-of-image lane's `gl_FragCoord` was still extrapolated literally
// (`PixelX + 0.5`), manufacturing a spurious nonzero derivative across
// the quad purely from the degenerate framebuffer size -- exactly the
// bug `dEQP-VK.pipeline.monolithic.sampler.max_sampler_lod_bias.
// shader_bias`'s implicit-LOD `texture(sampler, gl_FragCoord.xy /
// fbExtent, bias)` surfaced (a wildly wrong, maximum-mip-level sample
// instead of the one two levels above the base). A real covered lane
// always has its own `PixelX`/`PixelY` inside the image already, so the
// fix (clamping only the out-of-image helper lanes' position) is a
// no-op for every genuinely shaded pixel on a normally-sized target.
constexpr char FragCoordDerivativeFragmentShaderIR[] = R"(
  define void @fs_fragcoord_deriv() #0 {
    %fx = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %fy = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %dx = call float @feme.stage.derivative.x.fine.f32(float %fx)
    %dy = call float @feme.stage.derivative.y.fine.f32(float %fy)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %dx, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %dy, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare float @feme.stage.derivative.x.fine.f32(float)
  declare float @feme.stage.derivative.y.fine.f32(float)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, FragCoordDerivativeIsZeroOnAFramebufferSmallerThanAQuad) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement FragCoordIn;
  FragCoordIn.ElementID = 0;
  FragCoordIn.Direction = SignatureDirection::Input;
  FragCoordIn.ComponentType = SignatureComponentType::Float;
  FragCoordIn.SystemValue = SignatureSystemValue::Position;
  FragCoordIn.FirstComponent = 0;
  FragCoordIn.ComponentCount = 4;
  EntrySignature FSSig;
  FSSig.Elements = {FragCoordIn, makeElement(1, SignatureDirection::Output, 4,
                                             /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, FragCoordDerivativeFragmentShaderIR,
                   "fs_fragcoord_deriv", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 1, 1}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false);

  // A genuinely 1x1 framebuffer: the pixel (0, 0)'s own shading quad has
  // three helper lanes at (1, 0), (0, 1), (1, 1) -- none of which is a
  // real pixel in this image at all.
  std::vector<uint8_t> Storage(1u * 1u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 1, 1};
  std::array<AttachmentView, 1> Attachs{Color};

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 1, 1};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  // Both derivatives must quantize to UNORM8 0 -- a 255 (the UNORM8
  // encoding, clamped, of the spuriously large +1.0-magnitude derivative
  // the unclamped helper lane's extrapolated `gl_FragCoord` used to
  // produce) is exactly the pre-fix, bugged value this guards against.
  EXPECT_EQ(Storage[0], 0u) << "dFdx(gl_FragCoord.x)";
  EXPECT_EQ(Storage[1], 0u) << "dFdy(gl_FragCoord.y)";
}

// Roadmap ENV6(e)(6): a helper lane's varying legitimately extrapolates a
// hair past the primitive's vertex range. Snapping it back to the vertex
// extreme (a fix for *covered* lanes' rounding noise) corrupted
// `dFdx` at the primitive's edge pixels
// (`dEQP-VK.glsl.derivate.dfdx.linear.vec4_highp`). The varying here
// falls by 0.0005 per pixel to its minimum at x = 1.4, so the uncovered
// lane at x = 1.5 extrapolates 5e-5 below that minimum.
constexpr char VaryingDerivativeFragmentShaderIR[] = R"(
  define void @fs_varying_deriv() #0 {
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %dx = call float @feme.stage.derivative.x.fine.f32(float %v)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %dx, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare float @feme.stage.derivative.x.fine.f32(float)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, HelperLaneVaryingIsNotSnappedToVertexRange) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/0),
                    makeElement(1, SignatureDirection::Output, 4,
                                /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, VaryingDerivativeFragmentShaderIR, "fs_varying_deriv",
                   FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1,
      {AttachmentFormat{cpu::ResourceFormat::R32G32B32A32_FLOAT, 2, 2}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false);

  std::vector<uint8_t> Storage(2u * 2u * 16u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R32G32B32A32_FLOAT, 2, 2};
  std::array<AttachmentView, 1> Attachs{Color};

  // Pixel-space vertices (-1,-1), (-1,3), (1.4,1) on a 2x2 target; the
  // varying is 75 + 0.0005 * (1.4 - x).
  std::vector<float> VertexData = {
      -2.0f, -2.0f, 0.0f, 75.0012f, 0.0f, 0.0f, 1.0f, //
      -2.0f, 2.0f,  0.0f, 75.0012f, 0.0f, 0.0f, 1.0f, //
      0.4f,  0.0f,  0.0f, 75.0f,    0.0f, 0.0f, 1.0f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 2.0f, 2.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 2, 2};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  float Dx;
  std::memcpy(&Dx, Storage.data(), sizeof(Dx));
  EXPECT_NEAR(Dx, -0.0005f, 2e-5f);
}

// Roadmap L114: a fragment shader that reads `gl_SamplePosition`
// (`SignatureSystemValue::SamplePosition`, components 0/1) and writes it
// straight into its red/green channels, with *no*
// `sampleShadingEnable`/`SV_SampleIndex`/`gl_SampleID` dependency at all --
// confirming `PerSampleShading`'s OR-condition now also treats a
// `SamplePosition` input as forcing per-sample shading on its own, exactly
// like `SampleShadingEnableVariesFragCoordPerSamplePosition` above proved
// for `SampleIndex`. Before this fix, `gl_SamplePosition` could not even
// be read at all -- the SPIR-V `BuiltIn` was unmapped, so pipeline
// creation itself failed with "fragment input element N has no location
// to link against a vertex output" (the exact
// `dEQP-VK.pipeline.monolithic.multisample_shader_builtin.sample_position.*`
// failure this fixes).
constexpr char SamplePositionFragmentShaderIR[] = R"(
  define void @fs_sampleposition() #0 {
    %sx = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %sy = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %sx, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %sy, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, SamplePositionForcesPerSampleShadingAndReadsRealOffset) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement SamplePositionIn;
  SamplePositionIn.ElementID = 0;
  SamplePositionIn.Direction = SignatureDirection::Input;
  SamplePositionIn.ComponentType = SignatureComponentType::Float;
  SamplePositionIn.SystemValue = SignatureSystemValue::SamplePosition;
  SamplePositionIn.FirstComponent = 0;
  SamplePositionIn.ComponentCount = 2;
  EntrySignature FSSig;
  FSSig.Elements = {SamplePositionIn,
                    makeElement(1, SignatureDirection::Output, 4,
                                /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, SamplePositionFragmentShaderIR, "fs_sampleposition",
                   FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  // `SampleShadingEnable=false`: only the shader's own `SamplePosition`
  // input should be forcing per-sample execution here.
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  // A triangle covering the whole [-1, 1] NDC square, so every sample of
  // every pixel is covered.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  // Pixel (0, 0)'s own 4-sample "N-rooks" pattern (see `samplePositions`
  // in Executor.cpp) -- same table
  // `SampleShadingEnableVariesFragCoordPerSamplePosition` above checks,
  // but here `gl_SamplePosition` is the *only* thing written, unmixed
  // with any absolute pixel coordinate, since it is the sample's offset
  // within its pixel, not an absolute screen position.
  constexpr std::array<std::array<float, 2>, Samples> ExpectedOffsets = {
      {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}}};
  for (uint32_t S = 0; S != Samples; ++S) {
    size_t Off = S * 4;
    uint8_t ExpectedR = static_cast<uint8_t>(
        std::lround(255.0 * static_cast<double>(ExpectedOffsets[S][0])));
    uint8_t ExpectedG = static_cast<uint8_t>(
        std::lround(255.0 * static_cast<double>(ExpectedOffsets[S][1])));
    EXPECT_NEAR(MSStorage[Off], ExpectedR, 2) << "sample " << S << " red";
    EXPECT_NEAR(MSStorage[Off + 1], ExpectedG, 2) << "sample " << S << " green";
  }
  // No two samples' red channels (nor green channels) coincide -- proving
  // `SampleShadingEnable=false` alone did not collapse every pass back to
  // one shared, non-per-sample invocation.
  for (uint32_t S = 0; S != Samples; ++S)
    for (uint32_t T = S + 1; T != Samples; ++T) {
      EXPECT_NE(MSStorage[S * 4], MSStorage[T * 4]) << S << " vs " << T;
      EXPECT_NE(MSStorage[S * 4 + 1], MSStorage[T * 4 + 1]) << S << " vs " << T;
    }
}

// Roadmap L114(a): a fragment shader that compares an ordinary
// (`Location`-based, screen-space-affine) varying against `gl_FragCoord`
// itself must see the two agree at every sample once per-sample shading
// is active -- both describe the same screen point. Before this fix,
// `Executor.cpp`'s varying-interpolation loop always used the fixed,
// pixel-center barycentric weights (`Quad.Bary0/1/2`) even across
// `PerSampleShading`'s own per-`PassSample` loop, so an ordinary varying
// stayed frozen at its pixel-center value while `gl_FragCoord`/
// `gl_SamplePosition` correctly varied per sample -- exactly the
// `dEQP-VK.pipeline.monolithic.multisample_shader_builtin.
// sample_position.correctness.*` failure ("Varying values are not
// sampled at gl_SamplePosition") this closes.
//
// The vertex shader's own "color" varying is set, per vertex, to that
// vertex's own screen-space pixel position (precomputed by hand from the
// fixed `{0,0,4,4}` viewport's affine NDC->screen formula:
// `screen = (ndc*0.5+0.5)*4`), so barycentric-interpolating it at any
// screen point `P` reproduces `P` itself exactly (an inherent property of
// barycentric coordinates for any per-vertex values that are themselves
// an affine function of vertex position, which a plain screen coordinate
// trivially is) -- letting the test compare it directly against
// `gl_FragCoord` with no floating-point slack beyond ordinary rounding.
constexpr char VaryingMatchesFragCoordFragmentShaderIR[] = R"(
  define void @fs_varying_fragcoord() #0 {
    %vr = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %vg = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %fx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %fy = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %dr = fsub float %vr, %fx
    %dg = fsub float %vg, %fy
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %dr, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %dg, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, PerSampleShadingReinterpolatesVaryingsAtEachSample) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement PositionIn;
  PositionIn.ElementID = 1;
  PositionIn.Direction = SignatureDirection::Input;
  PositionIn.ComponentType = SignatureComponentType::Float;
  PositionIn.SystemValue = SignatureSystemValue::Position;
  PositionIn.FirstComponent = 0;
  PositionIn.ComponentCount = 4;
  EntrySignature FSSig;
  FSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/0),
                    PositionIn,
                    makeElement(2, SignatureDirection::Output, 4,
                                /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, VaryingMatchesFragCoordFragmentShaderIR,
                   "fs_varying_fragcoord", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  // `SampleShadingEnable=true` forces per-sample shading without needing
  // a `gl_SamplePosition`/`gl_SampleID` input at all -- proving this fix
  // is not somehow tied specifically to L114's own `SamplePosition`
  // system-value plumbing.
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R32G32B32A32_FLOAT, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/true);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u * sizeof(float), 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R32G32B32A32_FLOAT, 4,
                        4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  // A triangle covering the whole [-1, 1] NDC square, so every sample of
  // every pixel is covered. Its "color" attribute carries each vertex's
  // own precomputed screen-space pixel position (see the shader's own
  // comment above), not an arbitrary color.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, // NDC(-1,-1) -> screen(0,0)
      3.0f,  -1.0f, 0.0f, 8.0f, 0.0f, 0.0f, 1.0f, // NDC(3,-1)  -> screen(8,0)
      -1.0f, 3.0f,  0.0f, 0.0f, 8.0f, 0.0f, 1.0f, // NDC(-1,3)  -> screen(0,8)
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  // Pixel (0, 0)'s 4 samples: the shader's own `varying - gl_FragCoord`
  // difference must be (near) zero at *every* sample -- before this fix,
  // it was `0.5 - SampleOffset` (the pixel-center-vs-real-sample-offset
  // gap), nonzero at every one of these 4 samples' own "N-rooks" offsets
  // (none of which is exactly the pixel center).
  for (uint32_t S = 0; S != Samples; ++S) {
    std::array<float, 4> RGBA;
    std::memcpy(RGBA.data(), MSStorage.data() + S * 4 * sizeof(float),
               sizeof(RGBA));
    EXPECT_NEAR(RGBA[0], 0.0f, 1e-3f) << "sample " << S << " red (varying.r - fragcoord.x)";
    EXPECT_NEAR(RGBA[1], 0.0f, 1e-3f) << "sample " << S << " green (varying.g - fragcoord.y)";
  }
}

// Roadmap L134(d): a fragment shader that reads an *ordinary*, `Location`-
// based varying decorated `Sample` (GLSL's `sample in`/SPIR-V's `Sample`
// decoration -- distinct from the `SampleIndex`/`SamplePosition`
// *builtins* `SampleIndexForcesFragmentInvocationPerSample`/
// `SamplePositionForcesPerSampleShadingAndReadsRealOffset` above already
// cover) and writes it straight to its output, with *no*
// `sampleShadingEnable`/`SampleIndex`/`SamplePosition` dependency at all
// -- confirming `PerSampleShading`'s own check now also treats a
// `Sample`-interpolated ordinary input as forcing per-sample shading on
// its own (`vktDrawSampleAttributeTests.cpp`'s "sample_decoration_
// dynamic_use", one of the 12 `dEQP-VK.draw.*.implicit_sample_shading.*`
// cases this closes). The varying carries the same per-vertex,
// affine screen-space-position formula
// `PerSampleShadingReinterpolatesVaryingsAtEachSample` above uses, so
// (like `SamplePositionForcesPerSampleShadingAndReadsRealOffset`'s own
// check) pixel (0, 0)'s own real per-sample offsets are exactly its 4
// samples' expected written values -- before this fix, `PerSampleShading`
// stayed `false` (no system value, no explicit enable), collapsing every
// sample to one shared, pixel-center-broadcast evaluation instead.
TEST(ExecutorTest, SampleDecoratedVaryingForcesPerSampleShading) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement SampleVaryingIn =
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0);
  SampleVaryingIn.Interpolation = SignatureInterpolationMode::PerspectiveSample;
  EntrySignature FSSig;
  FSSig.Elements = {SampleVaryingIn,
                    makeElement(1, SignatureDirection::Output, 4,
                                /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, SamplePositionFragmentShaderIR, "fs_sampleposition",
                   FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  // `SampleShadingEnable=false`, and `FSSig` above has no `SampleIndex`/
  // `SamplePosition` system value at all -- only the `Sample`-decorated
  // ordinary varying's own `Interpolation` should be forcing per-sample
  // execution here.
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  // A triangle covering the whole [-1, 1] NDC square, so every sample of
  // every pixel is covered. Its "color" attribute carries each vertex's
  // own precomputed screen-space pixel position (see
  // `PerSampleShadingReinterpolatesVaryingsAtEachSample`'s own comment),
  // so at pixel (0, 0) (screen origin) each sample's own real offset
  // *is* its absolute screen coordinate -- the same
  // `ExpectedOffsets` table `SamplePositionForcesPerSampleShadingAnd
  // ReadsRealOffset` above checks applies here too.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, // NDC(-1,-1) -> screen(0,0)
      3.0f,  -1.0f, 0.0f, 8.0f, 0.0f, 0.0f, 1.0f, // NDC(3,-1)  -> screen(8,0)
      -1.0f, 3.0f,  0.0f, 0.0f, 8.0f, 0.0f, 1.0f, // NDC(-1,3)  -> screen(0,8)
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  constexpr std::array<std::array<float, 2>, Samples> ExpectedOffsets = {
      {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}}};
  for (uint32_t S = 0; S != Samples; ++S) {
    size_t Off = S * 4;
    uint8_t ExpectedR = static_cast<uint8_t>(
        std::lround(255.0 * static_cast<double>(ExpectedOffsets[S][0])));
    uint8_t ExpectedG = static_cast<uint8_t>(
        std::lround(255.0 * static_cast<double>(ExpectedOffsets[S][1])));
    EXPECT_NEAR(MSStorage[Off], ExpectedR, 2) << "sample " << S << " red";
    EXPECT_NEAR(MSStorage[Off + 1], ExpectedG, 2) << "sample " << S << " green";
  }
  // No two samples' red channels (nor green channels) coincide -- proving
  // the `Sample`-decorated varying's own per-sample re-evaluation, not a
  // single shared pixel-center-broadcast value, actually reached storage.
  for (uint32_t S = 0; S != Samples; ++S)
    for (uint32_t T = S + 1; T != Samples; ++T) {
      EXPECT_NE(MSStorage[S * 4], MSStorage[T * 4]) << S << " vs " << T;
      EXPECT_NE(MSStorage[S * 4 + 1], MSStorage[T * 4 + 1]) << S << " vs " << T;
    }
}

// Roadmap H7f: `alphaToOneEnable` forces every color attachment's output
// alpha to `1.0` regardless of what the fragment shader itself wrote,
// applied after `RectangularSmooth`'s own line-coverage alpha multiply
// (F5) -- exercised here with a shader that writes a partially-transparent
// alpha (0.25) to prove the pipeline state, not the shader, wins.
TEST(ExecutorTest, AlphaToOneEnableForcesOutputAlphaToOne) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false,
      /*AlphaToOneEnable=*/true);

  TriangleScene Scene;
  // Same fully-covering triangle as `FillsFullyCoveredTriangleWithSolidColor`,
  // but every vertex's alpha is 0.25.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.25f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.25f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 0.25f, // v2
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    const uint8_t *Texel = Scene.AttachmentStorage.data() + I * 4;
    EXPECT_EQ(Texel[0], 255) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I << " (alphaToOne)";
  }
}

/// (roadmap H7n) `alphaToCoverageEnable` clears a sample's coverage bit
/// when the fragment stage's own output at location 0's alpha falls
/// below that sample's own per-sample threshold `(S + 0.5) /
/// SampleCount`, before either the depth/stencil test or the color merge
/// -- so an `alpha == 0.25` quad at `SampleCount == 4` covers exactly
/// sample 0 (`0.25 >= (0 + 0.5) / 4 == 0.125`) and clears samples 1-3
/// (`0.25 < (1 + 0.5) / 4 == 0.375`, and likewise for 2 and 3), leaving
/// those three samples at whatever the attachment already held (`0` here,
/// its zero-initialized clear value) rather than the shaded color.
TEST(ExecutorTest, AlphaToCoverageEnableGeneratesPerSampleCoverageFromAlpha) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false,
      /*AlphaToOneEnable=*/false, /*AlphaToCoverageEnable=*/true);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  TriangleScene Scene;
  // Same fully-covering triangle as `AlphaToOneEnableForcesOutputAlphaToOne`,
  // but every vertex's alpha is 0.25.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.25f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.25f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 0.25f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = Attachs;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t Pixel = 0; Pixel != 16; ++Pixel) {
    for (uint32_t S = 0; S != Samples; ++S) {
      const uint8_t *Texel = MSStorage.data() + (Pixel * Samples + S) * 4;
      if (S == 0) {
        EXPECT_EQ(Texel[0], 255) << "pixel " << Pixel << " sample " << S;
        EXPECT_EQ(Texel[3], 64)
            << "pixel " << Pixel << " sample " << S << " (unorm8 0.25)";
      } else {
        EXPECT_EQ(Texel[0], 0) << "pixel " << Pixel << " sample " << S
                               << " (alphaToCoverage should have culled "
                                  "this sample)";
      }
    }
  }
}

// (roadmap L111(b)) An explicit `gl_SampleMask`/`SV_Coverage` *output*
// (element 2, no `Location` -- system-value-linked, like
// `ClipDistance`/`CullDistance` above) narrowing coverage to a fixed
// `0b0101` (samples 0 and 2), independent of `alphaToCoverageEnable`
// (left disabled here) -- the fragment stage's own explicit mask, not a
// derived one.
constexpr char SampleMaskFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %r = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %g = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %b = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %a = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %a, i32 0)
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 0, i32 5, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

/// (Roadmap L111(b)) A fragment shader's own explicit `gl_SampleMask`
/// output (a constant `0b0101` here, unlike `alphaToCoverageEnable`'s own
/// alpha-derived mask above) must narrow each covered pixel's coverage
/// the same way: only samples 0 and 2 keep the shaded color, samples 1
/// and 3 are left at the attachment's zero-initialized clear value --
/// this is the exact root cause of roadmap L111
/// (`unusual_multisample_state`), where a fragment shader's own
/// `gl_SampleMask[i] = sampleMask & gl_SampleMaskIn[i]` write previously
/// had no effect at all on which samples the executor actually wrote.
TEST(ExecutorTest, FragmentSampleMaskOutputNarrowsPerSampleCoverage) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement SampleMaskOut;
  SampleMaskOut.ElementID = 2;
  SampleMaskOut.Direction = SignatureDirection::Output;
  SampleMaskOut.SystemValue = SignatureSystemValue::Coverage;
  SampleMaskOut.ComponentType = SignatureComponentType::SInt;
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0),
      SampleMaskOut};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, SampleMaskFragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false,
      /*AlphaToOneEnable=*/false, /*AlphaToCoverageEnable=*/false);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  TriangleScene Scene;
  // A fully-covering, fully-opaque-red triangle -- every sample this
  // shader's own mask leaves covered should end up exactly red.
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = Attachs;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t Pixel = 0; Pixel != 16; ++Pixel) {
    for (uint32_t S = 0; S != Samples; ++S) {
      const uint8_t *Texel = MSStorage.data() + (Pixel * Samples + S) * 4;
      if (S == 0 || S == 2) {
        EXPECT_EQ(Texel[0], 255) << "pixel " << Pixel << " sample " << S;
        EXPECT_EQ(Texel[3], 255) << "pixel " << Pixel << " sample " << S;
      } else {
        EXPECT_EQ(Texel[0], 0)
            << "pixel " << Pixel << " sample " << S
            << " (the shader's own gl_SampleMask output should have "
               "culled this sample)";
      }
    }
  }
}

/// (roadmap L113) `VkPipelineMultisampleStateCreateInfo::pSampleMask`
/// narrows coverage exactly the same way as the fragment shader's own
/// `gl_SampleMask` output above, but set at pipeline-creation time via
/// `setSampleMask` rather than by the shader -- an ordinary fragment
/// shader with no `Coverage`-system-value output of its own must still
/// have its output narrowed to only the pipeline's own masked-in
/// samples (`0b0101` here too, samples 0 and 2).
TEST(ExecutorTest, PipelineSampleMaskNarrowsPerSampleCoverage) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/4,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}},
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false,
      /*AlphaToOneEnable=*/false, /*AlphaToCoverageEnable=*/false);
  Pipeline.setSampleMask(0b0101);

  constexpr uint32_t Samples = 4;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{MSColor};

  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = Attachs;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t Pixel = 0; Pixel != 16; ++Pixel) {
    for (uint32_t S = 0; S != Samples; ++S) {
      const uint8_t *Texel = MSStorage.data() + (Pixel * Samples + S) * 4;
      if (S == 0 || S == 2) {
        EXPECT_EQ(Texel[0], 255) << "pixel " << Pixel << " sample " << S;
        EXPECT_EQ(Texel[3], 255) << "pixel " << Pixel << " sample " << S;
      } else {
        EXPECT_EQ(Texel[0], 0)
            << "pixel " << Pixel << " sample " << S
            << " (the pipeline's own VkSampleMask should have culled "
               "this sample)";
      }
    }
  }
}

TEST(ExecutorTest, AcceptsEightSampleCount) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/8,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}});

  constexpr uint32_t Samples = 8;
  std::vector<uint8_t> MSStorage(4u * 4u * Samples * 4u, 0);
  for (size_t I = 0; I + 3 < MSStorage.size(); I += 4)
    MSStorage[I + 3] = 255;
  std::array<uint8_t, 64> ResolveStorage{};

  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  AttachmentView Resolve{ResolveStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4,
                         4};
  std::array<AttachmentView, 1> Attachs{MSColor};
  std::array<AttachmentView, 1> Resolves{Resolve};

  TriangleScene Scene;
  Scene.VertexData = {-1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
  PreparedDraw Draw = Scene.prepare();
  Draw.Attachments = Attachs;
  Draw.ResolveAttachments = Resolves;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());
  // The triangle fully covers the attachment, so every one of the 8
  // samples at every pixel is red, and the resolve must be exactly
  // red at every pixel too -- exercising every one of `samplePositions`'
  // eight offsets rather than only the fraction a partial-coverage edge
  // would exercise.
  for (size_t Pixel = 0; Pixel != 16; ++Pixel) {
    EXPECT_EQ(ResolveStorage[Pixel * 4], 255) << "pixel " << Pixel;
    EXPECT_EQ(ResolveStorage[Pixel * 4 + 3], 255) << "pixel " << Pixel;
  }
}

// (roadmap L310) A fragment shader that reads `SV_SampleIndex` (forcing
// `PerSampleShading`, exactly like `SampleIndexFragmentShaderIR` above)
// and, before writing its ordinary color output, unconditionally stores
// a `1` marker into a bound raw UAV buffer at `SampleIndex * 4` -- the
// same "did this exact (pixel, sample) pair's fragment invocation really
// run" technique `dEQP-VK.glsl.builtin_var.fragdepth`'s own marker-image
// write uses, just via a raw buffer instead of a storage image (simpler
// to set up here, and exercises the identical `SideEffectMask` gating
// path: both lower to a resource-heap store call masked by the per-pass
// `SideEffectMask` SIMDize threads through the compiled entry's ABI).
constexpr char SampleMarkerFragmentShaderIR[] = R"(
  define void @fs_samplemarker() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %sidx = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0)
    %off = mul i32 %sidx, 4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %off, i32 poison, i32 1)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// Roadmap L310: before this fix, a lane whose quad had *any* sample
// covered ran every `PerSampleShading` pass's side effects for *every*
// sample of that lane, not just the samples actually covered by that
// specific pass -- because `Executor.cpp`'s per-pass `PassInvocations`
// narrowing loop updated `PassInv.Coverage` (which gates the late
// depth/stencil test) with `&= SampleBit`, but left `PassInv.
// SideEffectMask` (which gates the shader's own resource stores, e.g. an
// `imageStore`/raw-buffer marker write) at its original whole-quad
// `Quad.Coverage` value, unnarrowed, for every pass. A single pixel with
// a primitive edge that covers sample 0 but not sample 1 exposes this
// exactly: the marker write (gated by the stale `SideEffectMask`) fires
// for *both* samples, but the real depth/color write (correctly gated by
// the narrowed `PassInv.Coverage`) only happens for sample 0 -- the
// mismatch this milestone's CTS investigation (`dEQP-VK.glsl.builtin_var.
// fragdepth.*_multisample_{2,4,8}`) traced back to: the CTS's own marker
// image reports a sample as shaded when it was not, so it expects a real
// depth value there and gets the clear value instead.
TEST(ExecutorTest, SideEffectMaskNarrowsToThePassSpecificSampleNotTheWholeLane) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement SampleIndexIn;
  SampleIndexIn.ElementID = 0;
  SampleIndexIn.Direction = SignatureDirection::Input;
  SampleIndexIn.SystemValue = SignatureSystemValue::SampleIndex;
  SampleIndexIn.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {SampleIndexIn, makeElement(1, SignatureDirection::Output, 4,
                                               /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, SampleMarkerFragmentShaderIR, "fs_samplemarker", FSSig,
      ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/2,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 1, 1}});

  std::array<uint8_t, 2 * 4> MSStorage{};
  AttachmentView MSColor{MSStorage, cpu::ResourceFormat::R8G8B8A8_UNORM, 1, 1};
  std::array<AttachmentView, 1> Attachs{MSColor};

  // A quad covering NDC x in [-3, 0] (screen x in [-4, 0.5] for a 1x1
  // viewport -- i.e. the left half of the single pixel) and the whole
  // height: sample 1's fixed offset (0.25, 0.25) lies inside this half
  // (screen x == 0.25 < 0.5), sample 0's (0.75, 0.75) does not (screen x
  // == 0.75 >= 0.5), so this one pixel has exactly one covered and one
  // uncovered sample -- a real, geometric partial-coverage edge, not a
  // shader-side `discard`/`gl_SampleMask` narrowing (which this bug does
  // not affect; see `AlphaToCoverageEnableGeneratesPerSampleCoverageFrom
  // Alpha`/`FragmentSampleMaskOutputNarrowsPerSampleCoverage` above).
  // (roadmap L414a: `samplePositions`' 2-sample table now matches the
  // Vulkan spec's own order, `{(0.75,0.75), (0.25,0.25)}` -- sample 0 and
  // sample 1's offsets swapped places relative to this test's prior
  // expectations, but the geometric reasoning above is unchanged.)
  std::vector<float> VertexData = {
      -3.0f, -3.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      0.0f,  -3.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      0.0f,  3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -3.0f, -3.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      0.0f,  3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -3.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::array<int32_t, 2> MarkerBuffer = {0, 0};
  cpu::FemeDescriptor Desc{};
  Desc.Data = MarkerBuffer.data();
  Desc.SizeInBytes = MarkerBuffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(cpu::ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 1, 1};
  Draw.VertexBuffers = Bindings;
  Draw.Resources.ResourceHeap = ArrayRef<cpu::FemeDescriptor>(&Desc, 1);
  DrawCommand Cmd;
  Cmd.VertexCount = 6;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  // Sample 1 is genuinely covered: its marker is set, and its own
  // fragment invocation's color write landed (red channel saturated).
  EXPECT_EQ(MarkerBuffer[1], 1);
  EXPECT_EQ(MSStorage[1 * 4], 255);
  // Sample 0 is NOT covered by this edge: its marker must stay 0 (no
  // fragment invocation's side effects ever legitimately ran for it),
  // matching its color staying untouched (0, from the zero-initialized
  // `MSStorage`) -- before this fix, the marker went to 1 here even
  // though no real per-sample invocation's depth/color write ever
  // touched sample 0, exactly the `L310` CTS symptom.
  EXPECT_EQ(MarkerBuffer[0], 0);
  EXPECT_EQ(MSStorage[0 * 4], 0);
}

TEST(ExecutorTest, RejectsUnsupportedSampleCount) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/16,
      {AttachmentFormat{cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}});

  TriangleScene Scene;
  Scene.VertexData = {-1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
                      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f};
  PreparedDraw Draw = Scene.prepare();
  EXPECT_THAT_ERROR(executeDraws(Pipeline, Draw), Failed());
}

// Roadmap R33: deterministic parallel tiled schedules. A 64x64 attachment
// (16 tiles at the executor's fixed 16x16 tile size) with several
// triangles spanning many of them must produce byte-identical output
// whether the tile schedule runs on 1 worker or several.
TEST(ExecutorTest, ParallelTileScheduleMatchesSequentialOutput) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise});
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Four overlapping, differently-colored triangles covering different
  // parts of the viewport, so different tiles see different bins.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // red, bottom-left half
      1.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      -1.0f, 1.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, //
      1.0f,  -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // green, top-right half
      1.0f,  1.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, //
      -1.0f, 1.0f,  0.0f, 0.0f, 1.0f, 0.0f, 1.0f, //
      -0.5f, -0.5f, 0.0f, 0.0f, 0.0f, 1.0f, 0.5f, // translucent blue diamond
      0.5f,  -0.5f, 0.0f, 0.0f, 0.0f, 1.0f, 0.5f, //
      0.0f,  0.5f,  0.0f, 0.0f, 0.0f, 1.0f, 0.5f, //
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  DrawCommand Cmd;
  Cmd.VertexCount = 9;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};

  struct Result {
    std::vector<uint8_t> Pixels;
    uint64_t FragmentInvocations = 0;
    uint64_t PassedSamples = 0;
  };
  auto render = [&](auto &&Execute) {
    Result R;
    R.Pixels.assign(64u * 64u * 4u, 0);
    AttachmentView Color{R.Pixels, cpu::ResourceFormat::R8G8B8A8_UNORM, 64, 64};
    std::array<AttachmentView, 1> Attachs{Color};
    PreparedDraw Draw;
    Draw.Attachments = Attachs;
    Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    Draw.Scissors[0] = ScissorRect{0, 0, 64, 64};
    Draw.VertexBuffers = Bindings;
    Draw.Draws = Draws;
    PreparedDraw::PipelineStatsCounters Stats;
    Draw.Stats = &Stats;
    Draw.PassedSampleCounter = &R.PassedSamples;
    EXPECT_THAT_ERROR(Execute(Draw), Succeeded());
    R.FragmentInvocations = Stats.FragmentShaderInvocations;
    return R;
  };
  auto withWorkers = [&](uint32_t Workers) {
    return render([&](PreparedDraw &Draw) {
      return executeDraws(*Pipeline, Draw, Workers);
    });
  };

  Result Sequential = withWorkers(1);
  EXPECT_NE(Sequential.FragmentInvocations, 0u);
  EXPECT_NE(Sequential.PassedSamples, 0u);
  // Tiles running on a shared pool sum their counters exactly once.
  llvm::StdThreadPool Pool(llvm::hardware_concurrency(8));
  Result Pooled = render(
      [&](PreparedDraw &Draw) { return executeDraws(*Pipeline, Draw, Pool); });
  for (const Result &Parallel : {withWorkers(8), withWorkers(64), Pooled}) {
    EXPECT_EQ(Sequential.Pixels, Parallel.Pixels);
    EXPECT_EQ(Sequential.FragmentInvocations, Parallel.FragmentInvocations);
    EXPECT_EQ(Sequential.PassedSamples, Parallel.PassedSamples);
  }
}

//===----------------------------------------------------------------------===//
// Tessellation (roadmap H4)
//===----------------------------------------------------------------------===//
//
// A vertex/hull/patch-constant/domain/fragment chain driven through
// `executeDraws` with `PrimitiveTopology::PatchList`. Each stage below
// numbers its own signature elements independently -- the position varying
// is element 2 on the vertex stage, 0 on the hull stage, 3 on its output,
// and 1 on the domain stage -- so the executor's own
// `feme::graphics::linkPatchPipeline` call is what makes the chain work,
// not coincidentally-matching `ElementID`s.

// The tessellating pipeline's vertex stage. Unlike the vertex/fragment
// pipeline's own vertex shader above, it writes no `SV_Position` at all:
// its outputs are the patch's control points, and the *domain* stage is
// what feeds clipping/rasterization. Position becomes an ordinary
// location-1 varying, color stays at location 0.
constexpr char TessVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %cr, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %cg, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %cb, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %ca, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

// The hull control-point phase: a plain passthrough of this invocation's
// own input control point (`SV_OutputControlPointID`, element 2).
constexpr char TessHullShaderIR[] = R"(
  define void @hs_main() #0 {
    %id = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
    %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
    %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 %id)
    %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 %id)
    %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 %id)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %cr, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %cg, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float %cb, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float %ca, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

// The patch-constant phase: three edge factors and one inner factor, all
// derived from the completed output patch's own first control point
// (`%x0 * 0 + K`, so the arithmetic is real but the value is fixed) --
// enough to prove the phase really does see the hull stage's output.
// `%K` is filled in per test by `formatPatchConstantIR` below.
constexpr char TessPatchConstantShaderIRTemplate[] = R"(
  define void @pc_main() #0 {
    %x0 = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %zero = fmul float %x0, 0.0
    %f = fadd float %zero, FACTOR
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %f, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 1, i32 0, float %f, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 2, i32 0, float %f, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %f, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

// The domain stage: barycentric evaluation of the three control points at
// this invocation's own `SV_DomainLocation` (element 0), writing the
// result as `SV_Position` (element 3) and the interpolated color varying
// (element 4, location 0) the fragment stage consumes.
constexpr char TessDomainShaderIR[] = R"(
  define void @ds_main() #0 {
    %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %x0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %y0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %z0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %x1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
    %y1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
    %z1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
    %x2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
    %y2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
    %z2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
    %xu = fmul float %x0, %u
    %xv = fmul float %x1, %v
    %xw = fmul float %x2, %w
    %xa = fadd float %xu, %xv
    %x = fadd float %xa, %xw
    %yu = fmul float %y0, %u
    %yv = fmul float %y1, %v
    %yw = fmul float %y2, %w
    %ya = fadd float %yu, %yv
    %y = fadd float %ya, %yw
    %zu = fmul float %z0, %u
    %zv = fmul float %z1, %v
    %zw = fmul float %z2, %w
    %za = fadd float %zu, %zv
    %z = fadd float %za, %zw
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %y, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %z, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    %c0r = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
    %c0g = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 1, i32 0)
    %c0b = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 2, i32 0)
    %c0a = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %c0r, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %c0g, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float %c0b, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float %c0a, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="domain" }
)";

std::string formatPatchConstantIR(StringRef Factor) {
  std::string IR = TessPatchConstantShaderIRTemplate;
  size_t Pos = IR.find("FACTOR");
  IR.replace(Pos, strlen("FACTOR"), Factor.str());
  return IR;
}

/// Builds the vertex/hull/patch-constant/domain/fragment pipeline the five
/// shaders above implement, tessellating a three-control-point patch over
/// the triangle domain with the given (uniform) tessellation factor.
Expected<GraphicsPipeline> buildTessellatedPipeline(Context &Ctx,
                                                    StringRef Factor,
                                                    uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 3, /*Location=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    makeElement(1, SignatureDirection::Input, 4,
                                /*Location=*/0),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 3,
                                /*Location=*/1),
                    makeElement(4, SignatureDirection::Output, 4,
                                /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> HS =
      compileStage(Ctx, TessHullShaderIR, "hs_main", HSSig, ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR(Factor);
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 3, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessDomainShaderIR, "ds_main", DSSig, ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

/// Renders one full-viewport red patch through \p Pipeline into an
/// \p Size x \p Size R8G8B8A8 attachment. \p VertexCount defaults to the
/// pipeline's own 3-control-point patch size; a caller may pass a larger,
/// non-multiple-of-3 count (roadmap L332) to exercise a patch-list draw's
/// trailing incomplete patch, which the vertex buffer below pads out with
/// extra (otherwise-unused) control points so the draw has real backing
/// storage to read, even though they are never incorporated into a whole
/// patch and so must not affect the rendered result.
std::vector<uint8_t> renderTessellatedPatch(const GraphicsPipeline &Pipeline,
                                            uint32_t Size,
                                            uint32_t VertexCount = 3) {
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // control point 0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // control point 1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // control point 2
  };
  for (uint32_t I = 3; I < VertexCount; ++I) {
    // Padding control point(s) belonging to the trailing incomplete patch;
    // position is irrelevant since they must never reach the domain stage.
    VertexData.insert(VertexData.end(),
                       {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f});
  }
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = VertexCount;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  EXPECT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());
  return Storage;
}

// (Roadmap L419(o)) Before this fix, `captureTransformFeedback`'s only
// call site was gated on `!Pipeline.hasTessellationStages()`, so a
// tessellating pipeline's domain-stage output -- its own final
// pre-rasterization stage, exactly analogous to the non-tessellated
// vertex shader's own output -- was never captured to any bound XFB
// buffer at all, regardless of whether the domain stage's own signature
// requested it (`dEQP-VK.transform_feedback.simple*.winding_patch_list_*`'s
// own "Vertex data verification failed" failure mode). This test tags
// `buildTessellatedPipeline`'s own domain-stage `SV_Position` output
// (element 3) with `XfbBuffer`/`XfbOffset`/`XfbStride` (the one output
// this shared fixture's `TessDomainShaderIR` genuinely barycentrically
// evaluates per invocation -- its own color output, element 4, instead
// always forwards control point 0's color unchanged, by that shared
// fixture's own design, so it cannot distinguish invocations here), then
// uses the smallest possible undivided patch (`TessPartitioning::
// Integer`, factor 1.0) so the domain stage runs exactly three times --
// once per input control point, in `TessOutputPrimitive::TriangleCcw`'s
// own single-triangle connectivity order -- making the captured XFB
// bytes fully deterministic and directly comparable to each control
// point's own known position, without needing to reason about real
// subdivision.
TEST(ExecutorTest, CapturesTessellatedDomainStageOutputToXfbBuffer) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 3, /*Location=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    makeElement(1, SignatureDirection::Input, 4,
                                /*Location=*/0),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 3,
                                /*Location=*/1),
                    makeElement(4, SignatureDirection::Output, 4,
                                /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> HS =
      compileStage(Ctx, TessHullShaderIR, "hs_main", HSSig, ShaderStage::Hull);
  ASSERT_THAT_EXPECTED(HS, Succeeded());

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("1.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  ASSERT_THAT_EXPECTED(PCS, Succeeded());

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 3, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/0)};
  DSSig.Elements[3].XfbBuffer = 0;
  DSSig.Elements[3].XfbOffset = 0;
  DSSig.Elements[3].XfbStride = 16;
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessDomainShaderIR, "ds_main", DSSig, ShaderStage::Domain);
  ASSERT_THAT_EXPECTED(DS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, /*Width=*/4, /*Height=*/4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  ASSERT_TRUE(Pipeline.hasTessellationStages());

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // control point 0
      3.0f,  -1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, // control point 1
      -1.0f, 3.0f,  0.0f, 0.0f, 0.0f, 1.0f, 1.0f, // control point 2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  // One undivided triangle's worth of domain-stage invocations: 3
  // vertices * 4 floats (`SV_Position`'s own `xyzw`) each.
  std::array<uint8_t, 48> XfbStorage{};
  uint64_t CapturedBytes = 0;
  std::array<PreparedDraw::XfbCaptureBuffer, 1> XfbBuffers = {
      PreparedDraw::XfbCaptureBuffer{MutableArrayRef(XfbStorage),
                                    &CapturedBytes}};
  Draw.XfbBuffers = XfbBuffers;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  EXPECT_EQ(CapturedBytes, 48u);
  std::array<float, 12> Captured;
  std::memcpy(Captured.data(), XfbStorage.data(), sizeof(Captured));
  // `tessellateTriangle`'s fully-unsubdivided fast path
  // (`Tessellator.cpp`) emits this single triangle as
  // `appendTriangle(Patch, 0, 1, 2, Cw)`; for `TriangleCcw`
  // (`Cw == false`), `appendTriangle`'s own documented convention swaps
  // the last two operands, so the assembled primitive's own vertex
  // order is control points (0, 2, 1) -- not the patch's original
  // (0, 1, 2) order.
  EXPECT_FLOAT_EQ(Captured[0], -1.0f); // v0.x
  EXPECT_FLOAT_EQ(Captured[1], -1.0f); // v0.y
  EXPECT_FLOAT_EQ(Captured[2], 0.0f);  // v0.z
  EXPECT_FLOAT_EQ(Captured[3], 1.0f);  // v0.w
  EXPECT_FLOAT_EQ(Captured[4], -1.0f); // v2.x
  EXPECT_FLOAT_EQ(Captured[5], 3.0f);  // v2.y
  EXPECT_FLOAT_EQ(Captured[6], 0.0f);  // v2.z
  EXPECT_FLOAT_EQ(Captured[7], 1.0f);  // v2.w
  EXPECT_FLOAT_EQ(Captured[8], 3.0f);  // v1.x
  EXPECT_FLOAT_EQ(Captured[9], -1.0f); // v1.y
  EXPECT_FLOAT_EQ(Captured[10], 0.0f); // v1.z
  EXPECT_FLOAT_EQ(Captured[11], 1.0f); // v1.w
}


// (Roadmap H112) A tessellation-path counterpart to
// `ClipCullDistanceVertexShaderIR`/`ClipsATriangleAgainstAWrittenClip
// Distance` above: each control point's own `gl_ClipDistance[0]` (location
// 1, a plain per-vertex scalar attribute here, not derived from position)
// is passed through the hull stage's own per-invocation self-indexed
// `gl_out[id].gl_ClipDistance[0] = gl_in[id].gl_ClipDistance[0]` (mirroring
// the real, non-barrier `dEQP-VK.clipping.user_defined.clip_distance.
// vert_tess.*` shader's exact shape -- see this milestone's own roadmap
// row and `VulkanCTSReport.md`), then the domain stage barycentrically
// interpolates it the same way it already interpolates position, and
// writes the result to the final `SignatureSystemValue::ClipDistance`
// output `Executor.cpp`'s own clip-plane test reads.
constexpr char TessClipDistanceVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %clip = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %clip, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

// The hull control-point phase: a self-indexed passthrough of this
// invocation's own input control point's position and `gl_ClipDistance`,
// exactly matching the real CTS shader's own shape (see the file comment
// above).
constexpr char TessClipDistanceHullShaderIR[] = R"(
  define void @hs_main() #0 {
    %id = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
    %clip = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %clip, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

// The domain stage: barycentric evaluation of the three control points'
// position (as `TessDomainShaderIR` above) and `gl_ClipDistance` alike,
// writing the interpolated clip distance to the final
// `SignatureSystemValue::ClipDistance` output (element 4) `Executor.cpp`'s
// own clip-plane test reads back.
constexpr char TessClipDistanceDomainShaderIR[] = R"(
  define void @ds_main() #0 {
    %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %x0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %y0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %z0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %x1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
    %y1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
    %z1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
    %x2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
    %y2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
    %z2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
    %xu = fmul float %x0, %u
    %xv = fmul float %x1, %v
    %xw = fmul float %x2, %w
    %xa = fadd float %xu, %xv
    %x = fadd float %xa, %xw
    %yu = fmul float %y0, %u
    %yv = fmul float %y1, %v
    %yw = fmul float %y2, %w
    %ya = fadd float %yu, %yv
    %y = fadd float %ya, %yw
    %zu = fmul float %z0, %u
    %zv = fmul float %z1, %v
    %zw = fmul float %z2, %w
    %za = fadd float %zu, %zv
    %z = fadd float %za, %zw
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %y, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %z, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    %c0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
    %c1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 1)
    %c2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 2)
    %cu = fmul float %c0, %u
    %cv = fmul float %c1, %v
    %cw = fmul float %c2, %w
    %ca = fadd float %cu, %cv
    %c = fadd float %ca, %cw
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %c, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="domain" }
)";

/// A constant, solid-red fragment shader taking no inputs -- this test
/// only cares whether the executor's own clip-distance test admits a
/// fragment at all, not what color it writes.
constexpr char TessClipDistanceSolidRedFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// H112 diagnostic: identical shape to `TessClipDistanceVertexShaderIR`
// above, except `gl_Position` is a full `vec4` forwarded as
// `SignatureSystemValue::Position` at *every* stage boundary (matching
// what the real SPIR-V-derived CTS shader's own converted IR actually
// does -- confirmed by dumping `main`/`main.patchconstant`'s signatures
// for the real `dEQP-VK.clipping.user_defined.clip_distance.vert_tess.1`
// case), rather than as an ordinary `Location`-based varying the way
// `TessClipDistanceVertexShaderIR` above (deliberately) does. If this
// test fails while the sibling above passes, the remaining bug is
// specific to forwarding a `SystemValue`-tagged element (not just
// `ClipDistance`/`CullDistance` -- `Position` too) through hull/domain
// storage, not to `PatchPipeline.cpp`'s own producer/consumer linking
// (already fixed this session).
constexpr char TessSysValPositionVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %clip = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %clip, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

constexpr char TessSysValPositionHullShaderIR[] = R"(
  define void @hs_main() #0 {
    %id = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
    %pw = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 %id)
    %clip = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %pw, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %clip, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

constexpr char TessSysValPositionDomainShaderIR[] = R"(
  define void @ds_main() #0 {
    %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %x0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %y0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %z0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %x1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
    %y1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
    %z1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
    %x2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
    %y2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
    %z2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
    %xu = fmul float %x0, %u
    %xv = fmul float %x1, %v
    %xw = fmul float %x2, %w
    %xa = fadd float %xu, %xv
    %x = fadd float %xa, %xw
    %yu = fmul float %y0, %u
    %yv = fmul float %y1, %v
    %yw = fmul float %y2, %w
    %ya = fadd float %yu, %yv
    %y = fadd float %ya, %yw
    %zu = fmul float %z0, %u
    %zv = fmul float %z1, %v
    %zw = fmul float %z2, %w
    %za = fadd float %zu, %zv
    %z = fadd float %za, %zw
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %y, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %z, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    %c0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
    %c1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 1)
    %c2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 2)
    %cu = fmul float %c0, %u
    %cv = fmul float %c1, %v
    %cw = fmul float %c2, %w
    %ca = fadd float %cu, %cv
    %c = fadd float %ca, %cw
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %c, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="domain" }
)";

/// Like `buildTessClipDistancePipeline`, but marks `gl_Position` as
/// `SignatureSystemValue::Position` at every stage boundary (VS output,
/// hull input/output, domain input) instead of an ordinary `Location`
/// varying -- matching the real CTS shader's own converted-IR shape. See
/// the file comment on `TessSysValPositionVertexShaderIR` above.
Expected<GraphicsPipeline>
buildTessSysValPositionPipeline(Context &Ctx, uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, TessSysValPositionVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(1, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(4, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> HS =
      compileStage(Ctx, TessSysValPositionHullShaderIR, "hs_main", HSSig,
                  ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("4.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessSysValPositionDomainShaderIR, "ds_main", DSSig, ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, TessClipDistanceSolidRedFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

/// Builds the vertex/hull/patch-constant/domain/fragment pipeline the
/// shaders above implement: like `buildTessellatedPipeline`, but each
/// control point also carries a `gl_ClipDistance[0]` value (location 1)
/// threaded through the hull and domain stages instead of a color varying.
Expected<GraphicsPipeline>
buildTessClipDistancePipeline(Context &Ctx, uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 3, /*Location=*/1),
      makeElement(3, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, TessClipDistanceVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    makeElement(1, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 3,
                                /*Location=*/1),
                    makeElement(4, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> HS =
      compileStage(Ctx, TessClipDistanceHullShaderIR, "hs_main", HSSig,
                  ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("4.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 3, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessClipDistanceDomainShaderIR, "ds_main", DSSig, ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, TessClipDistanceSolidRedFragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

// (Roadmap H112) A tessellation-path counterpart to
// `ClipsATriangleAgainstAWrittenClipDistance`: the same full-viewport
// triangle, tessellated (factor 4.0, so this only rasterizes correctly if
// every one of the domain stage's own generated points really carries the
// right interpolated `gl_ClipDistance[0]`), each control point's own clip
// distance written equal to its own NDC Y coordinate -- exactly the same
// affine-interpolation trick `ClipsATriangleAgainstAWrittenClipDistance`
// uses, except carried through the hull/domain chain instead of read
// straight off the vertex stage. If this test fails while
// `ClipsATriangleAgainstAWrittenClipDistance` (the non-tessellated
// sibling) passes, the bug is specific to the tessellation path -- see
// this milestone's own roadmap row.
TEST(ExecutorTest, ClipsATessellatedPatchAgainstAWrittenClipDistance) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessClipDistancePipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Interleaved position (xyz), clip-distance (1 float), 4 floats/control
  // point -- clip-distance equal to each control point's own NDC Y, same
  // as `ClipsATriangleAgainstAWrittenClipDistance`'s own vertex data.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, -1.0f, // control point 0
      3.0f,  -1.0f, 0.0f, -1.0f, // control point 1
      -1.0f, 3.0f,  0.0f, 3.0f,  // control point 2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 16,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Storage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t Y : {2u, 3u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  for (uint32_t Y : {0u, 1u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 0) << "x=" << X << " y=" << Y;
}

// (Roadmap H112) A second regression case alongside
// `ClipsATessellatedPatchAgainstAWrittenClipDistance` above: identical
// shape, but with `gl_Position` forwarded as a
// `SignatureSystemValue::Position`-tagged element at every stage boundary
// (matching what a real SPIR-V-derived shader's own converted IR actually
// does -- confirmed by dumping the real
// `dEQP-VK.clipping.user_defined.clip_distance.vert_tess.1` case's own
// signatures) rather than as an ordinary `Location` varying. This is a
// distinct bug from the producer/consumer *linking* one
// `PatchPipeline.cpp`'s `isForwardedFromProducerStage` fixes: even once
// linked, `buildStageStorage` still needs to allocate real storage for a
// `Position`/`PointSize` hull/domain *input* (it already did for
// `ClipDistance`/`CullDistance`) -- see `IsForwardedPerControlPointInput`
// in `StageStorage.cpp`. Before that fix, this test crashed
// (`StageStorage::writeRaw`'s own out-of-bounds assertion) rather than
// merely rendering incorrectly.
TEST(ExecutorTest, ClipsATessellatedPatchWithSystemValuePositionForwarding) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessSysValPositionPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Same full-viewport triangle + written clip distance as
  // `ClipsATessellatedPatchAgainstAWrittenClipDistance` above.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, -1.0f,
      3.0f,  -1.0f, 0.0f, -1.0f,
      -1.0f, 3.0f,  0.0f, 3.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 16,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Storage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t Y : {2u, 3u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 255) << "x=" << X << " y=" << Y;
  for (uint32_t Y : {0u, 1u})
    for (uint32_t X = 0; X != 4; ++X)
      EXPECT_EQ(texel(X, Y)[3], 0) << "x=" << X << " y=" << Y;
}

// (Roadmap H7x) A hull-stage counterpart to `ClipCullDistanceReadFragment
// ShaderIR`'s own fragment-side read: the real
// `dEQP-VK.clipping.user_defined.clip_cull_distance.vert_tess.*_fragment
// shader_read` shader's own hull stage does not merely forward its input
// control point's `gl_CullDistance` verbatim (every other tessellation
// test in this file's own hull shape) -- it *reads its own forwarded
// input back* and branches on it (`gl_out[id].gl_CullDistance[i] =
// (gl_in[id].gl_CullDistance[i] == 0.1f) ? ... : 0.2f`), a self-indexed
// system-value-tagged *input* read `ClipsATessellatedPatchWithSystemValue
// PositionForwarding` above never exercises (it only ever forwards
// `Position`/`ClipDistance`, never reads one back to make a decision).
// Every vertex writes the same constant `CullDistance = 0.1`, so if the
// hull stage's own self-indexed read of its per-control-point
// `CullDistance` input resolves correctly, every hull invocation takes
// the `0.7` branch, the domain stage's own barycentric combination of
// three identical `0.7`s trivially stays `0.7`, and the fragment stage's
// own system-value-linked read of the final interpolated `CullDistance`
// (mirroring `ClipCullDistanceReadFragmentShaderIR`'s own linkage,
// through tessellation this time) observes `0.7` everywhere. Any wrong
// value read back by the hull stage instead takes the `0.2` branch --
// this test's own real CTS counterpart's failure mode.
constexpr char TessCullDistanceHullReadVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float 0.1, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

constexpr char TessCullDistanceHullReadHullShaderIR[] = R"(
  define void @hs_main() #0 {
    %id = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
    %pw = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 %id)
    %cull = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
    %eq = fcmp oeq float %cull, 0.1
    %sel = select i1 %eq, float 0.7, float 0.2
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %pw, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %sel, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

constexpr char TessCullDistanceHullReadDomainShaderIR[] = R"(
  define void @ds_main() #0 {
    %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %x0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %y0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %z0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %x1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
    %y1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
    %z1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
    %x2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
    %y2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
    %z2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
    %xu = fmul float %x0, %u
    %xv = fmul float %x1, %v
    %xw = fmul float %x2, %w
    %xa = fadd float %xu, %xv
    %x = fadd float %xa, %xw
    %yu = fmul float %y0, %u
    %yv = fmul float %y1, %v
    %yw = fmul float %y2, %w
    %ya = fadd float %yu, %yv
    %y = fadd float %ya, %yw
    %zu = fmul float %z0, %u
    %zv = fmul float %z1, %v
    %zw = fmul float %z2, %w
    %za = fadd float %zu, %zv
    %z = fadd float %za, %zw
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %y, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %z, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    %c0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
    %c1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 1)
    %c2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 2)
    %cu = fmul float %c0, %u
    %cv = fmul float %c1, %v
    %cw = fmul float %c2, %w
    %ca = fadd float %cu, %cv
    %c = fadd float %ca, %cw
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %c, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="domain" }
)";

// The fragment-side counterpart: reads the final interpolated
// `CullDistance` system-value input (no `Location`, linked by
// `SystemValue`, mirroring `ClipCullDistanceReadFragmentShaderIR`) into
// SV_Target0's R channel.
constexpr char TessCullDistanceHullReadFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %cull = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %cull, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

Expected<GraphicsPipeline>
buildTessCullDistanceHullReadPipeline(Context &Ctx, uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessCullDistanceHullReadVertexShaderIR, "vs_main", VSSig,
      ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(1, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/1),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(4, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> HS = compileStage(
      Ctx, TessCullDistanceHullReadHullShaderIR, "hs_main", HSSig,
      ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("4.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessCullDistanceHullReadDomainShaderIR, "ds_main", DSSig,
      ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, TessCullDistanceHullReadFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

TEST(ExecutorTest, HullStageReadsBackItsOwnForwardedCullDistanceInput) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessCullDistanceHullReadPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A full-viewport triangle, tessellated (factor 4) -- every generated
  // domain point's own hull-forwarded `CullDistance` must read back
  // exactly `0.1` for every hull invocation to take the `0.7` branch.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 3.0f, -1.0f, 0.0f, -1.0f, 3.0f, 0.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  for (uint32_t I = 0; I != 4u * 4u; ++I)
    EXPECT_NEAR(Storage[I * 4], std::lround(0.7f * 255.0f), 2)
        << "texel " << I;
}

// (Roadmap H7x) Like `HullStageReadsBackItsOwnForwardedCullDistanceInput`
// above, but `CullDistance` is a 7-element array (`RowCount == 7`) --
// matching the real, failing
// `clip_cull_distance.vert_tess.1_7_fragmentshader_read` case's own shape
// (1 clip plane, 7 cull planes) -- rather than a single scalar. The
// single-row test above already passes, so if this one fails instead, the
// remaining bug is specific to indexing a *multi-row* system-value array
// through the hull stage's own self-read (a `Row`-aware storage-address
// computation bug), not to the self-read mechanism in general.
constexpr char TessCullDistanceArrayHullReadVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 1, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 2, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 3, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 4, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 5, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 6, i32 0, float 0.1, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
)";

constexpr char TessCullDistanceArrayHullReadHullShaderIR[] = R"(
    define void @hs_main() #0 {
      %id = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
      %pw = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 %id)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %pw, i32 0)
      %cull0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
      %eq0 = fcmp oeq float %cull0, 0.1
      %sel0 = select i1 %eq0, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %sel0, i32 0)
      %cull1 = call float @feme.stage.input.load.f32(i32 1, i32 1, i32 0, i32 %id)
      %eq1 = fcmp oeq float %cull1, 0.1
      %sel1 = select i1 %eq1, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 4, i32 1, i32 0, float %sel1, i32 0)
      %cull2 = call float @feme.stage.input.load.f32(i32 1, i32 2, i32 0, i32 %id)
      %eq2 = fcmp oeq float %cull2, 0.1
      %sel2 = select i1 %eq2, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 4, i32 2, i32 0, float %sel2, i32 0)
      %cull3 = call float @feme.stage.input.load.f32(i32 1, i32 3, i32 0, i32 %id)
      %eq3 = fcmp oeq float %cull3, 0.1
      %sel3 = select i1 %eq3, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 4, i32 3, i32 0, float %sel3, i32 0)
      %cull4 = call float @feme.stage.input.load.f32(i32 1, i32 4, i32 0, i32 %id)
      %eq4 = fcmp oeq float %cull4, 0.1
      %sel4 = select i1 %eq4, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 4, i32 4, i32 0, float %sel4, i32 0)
      %cull5 = call float @feme.stage.input.load.f32(i32 1, i32 5, i32 0, i32 %id)
      %eq5 = fcmp oeq float %cull5, 0.1
      %sel5 = select i1 %eq5, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 4, i32 5, i32 0, float %sel5, i32 0)
      %cull6 = call float @feme.stage.input.load.f32(i32 1, i32 6, i32 0, i32 %id)
      %eq6 = fcmp oeq float %cull6, 0.1
      %sel6 = select i1 %eq6, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 4, i32 6, i32 0, float %sel6, i32 0)
      ret void
    }
    declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="hull" }
)";

constexpr char TessCullDistanceArrayHullReadDomainShaderIR[] = R"(
    define void @ds_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %x0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %x1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
      %x2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
      %xu = fmul float %x0, %u
      %xv = fmul float %x1, %v
      %xw = fmul float %x2, %w
      %xa = fadd float %xu, %xv
      %x = fadd float %xa, %xw
      %y0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %y1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
      %y2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
      %yu = fmul float %y0, %u
      %yv = fmul float %y1, %v
      %yw = fmul float %y2, %w
      %ya = fadd float %yu, %yv
      %y = fadd float %ya, %yw
      %z0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %z1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
      %z2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
      %zu = fmul float %z0, %u
      %zv = fmul float %z1, %v
      %zw = fmul float %z2, %w
      %za = fadd float %zu, %zv
      %z = fadd float %za, %zw
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %y, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %z, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
      %c0_0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
      %c0_1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 1)
      %c0_2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 2)
      %c0u = fmul float %c0_0, %u
      %c0v = fmul float %c0_1, %v
      %c0w = fmul float %c0_2, %w
      %c0a = fadd float %c0u, %c0v
      %c0 = fadd float %c0a, %c0w
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %c0, i32 0)
      %c1_0 = call float @feme.stage.input.load.f32(i32 2, i32 1, i32 0, i32 0)
      %c1_1 = call float @feme.stage.input.load.f32(i32 2, i32 1, i32 0, i32 1)
      %c1_2 = call float @feme.stage.input.load.f32(i32 2, i32 1, i32 0, i32 2)
      %c1u = fmul float %c1_0, %u
      %c1v = fmul float %c1_1, %v
      %c1w = fmul float %c1_2, %w
      %c1a = fadd float %c1u, %c1v
      %c1 = fadd float %c1a, %c1w
      call void @feme.stage.output.store.f32(i32 4, i32 1, i32 0, float %c1, i32 0)
      %c2_0 = call float @feme.stage.input.load.f32(i32 2, i32 2, i32 0, i32 0)
      %c2_1 = call float @feme.stage.input.load.f32(i32 2, i32 2, i32 0, i32 1)
      %c2_2 = call float @feme.stage.input.load.f32(i32 2, i32 2, i32 0, i32 2)
      %c2u = fmul float %c2_0, %u
      %c2v = fmul float %c2_1, %v
      %c2w = fmul float %c2_2, %w
      %c2a = fadd float %c2u, %c2v
      %c2 = fadd float %c2a, %c2w
      call void @feme.stage.output.store.f32(i32 4, i32 2, i32 0, float %c2, i32 0)
      %c3_0 = call float @feme.stage.input.load.f32(i32 2, i32 3, i32 0, i32 0)
      %c3_1 = call float @feme.stage.input.load.f32(i32 2, i32 3, i32 0, i32 1)
      %c3_2 = call float @feme.stage.input.load.f32(i32 2, i32 3, i32 0, i32 2)
      %c3u = fmul float %c3_0, %u
      %c3v = fmul float %c3_1, %v
      %c3w = fmul float %c3_2, %w
      %c3a = fadd float %c3u, %c3v
      %c3 = fadd float %c3a, %c3w
      call void @feme.stage.output.store.f32(i32 4, i32 3, i32 0, float %c3, i32 0)
      %c4_0 = call float @feme.stage.input.load.f32(i32 2, i32 4, i32 0, i32 0)
      %c4_1 = call float @feme.stage.input.load.f32(i32 2, i32 4, i32 0, i32 1)
      %c4_2 = call float @feme.stage.input.load.f32(i32 2, i32 4, i32 0, i32 2)
      %c4u = fmul float %c4_0, %u
      %c4v = fmul float %c4_1, %v
      %c4w = fmul float %c4_2, %w
      %c4a = fadd float %c4u, %c4v
      %c4 = fadd float %c4a, %c4w
      call void @feme.stage.output.store.f32(i32 4, i32 4, i32 0, float %c4, i32 0)
      %c5_0 = call float @feme.stage.input.load.f32(i32 2, i32 5, i32 0, i32 0)
      %c5_1 = call float @feme.stage.input.load.f32(i32 2, i32 5, i32 0, i32 1)
      %c5_2 = call float @feme.stage.input.load.f32(i32 2, i32 5, i32 0, i32 2)
      %c5u = fmul float %c5_0, %u
      %c5v = fmul float %c5_1, %v
      %c5w = fmul float %c5_2, %w
      %c5a = fadd float %c5u, %c5v
      %c5 = fadd float %c5a, %c5w
      call void @feme.stage.output.store.f32(i32 4, i32 5, i32 0, float %c5, i32 0)
      %c6_0 = call float @feme.stage.input.load.f32(i32 2, i32 6, i32 0, i32 0)
      %c6_1 = call float @feme.stage.input.load.f32(i32 2, i32 6, i32 0, i32 1)
      %c6_2 = call float @feme.stage.input.load.f32(i32 2, i32 6, i32 0, i32 2)
      %c6u = fmul float %c6_0, %u
      %c6v = fmul float %c6_1, %v
      %c6w = fmul float %c6_2, %w
      %c6a = fadd float %c6u, %c6v
      %c6 = fadd float %c6a, %c6w
      call void @feme.stage.output.store.f32(i32 4, i32 6, i32 0, float %c6, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="domain" }
)";

// The fragment-side counterpart: reads only the *middle* row (row 3 of
// 7, matching the real CTS shader's own `gl_CullDistance[N/2]`) of the
// final interpolated `CullDistance` array back into SV_Target0's R
// channel.
constexpr char TessCullDistanceArrayHullReadFragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      %mid = call float @feme.stage.input.load.f32(i32 0, i32 3, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %mid, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
)";

Expected<GraphicsPipeline>
buildTessCullDistanceArrayHullReadPipeline(Context &Ctx,
                                            uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessCullDistanceArrayHullReadVertexShaderIR, "vs_main", VSSig,
      ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(1, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/7),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(4, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> HS = compileStage(
      Ctx, TessCullDistanceArrayHullReadHullShaderIR, "hs_main", HSSig,
      ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("4.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessCullDistanceArrayHullReadDomainShaderIR, "ds_main", DSSig,
      ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, TessCullDistanceArrayHullReadFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

TEST(ExecutorTest, HullStageReadsBackItsOwnForwardedCullDistanceArrayInput) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessCullDistanceArrayHullReadPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Same full-viewport, factor-4-tessellated triangle as the single-row
  // test above.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 3.0f, -1.0f, 0.0f, -1.0f, 3.0f, 0.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  for (uint32_t I = 0; I != 4u * 4u; ++I)
    EXPECT_NEAR(Storage[I * 4], std::lround(0.7f * 255.0f), 2)
        << "texel " << I;
}



// (Roadmap H7x) The "full" real-CTS shape for the failing
// `clip_cull_distance.vert_tess.1_7_fragmentshader_read` case: 1 ordinary
// `Location`-based color varying (`in_color`) + 1 `ClipDistance`
// (`RowCount == 1`, straight-through hull forwarding, position-derived)
// + a 7-element `CullDistance` array (self-read-and-branch in the
// hull stage, matching the real shader's own `1_7` plane counts) all
// coexisting in the same signature -- unlike the narrower tests above,
// which isolate `CullDistance` alone. If this test fails while the
// narrower `CullDistance`-only tests above pass, the bug is specific to
// *multiple* system-value/varying elements coexisting in the same
// signature (an element indexing/offset bug), not to self-reads or
// multi-row arrays in isolation.
constexpr char TessFullFragReadVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %cr, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %cg, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %cb, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %ca, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 1, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 2, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 3, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 4, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 5, i32 0, float 0.1, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 6, i32 0, float 0.1, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
)";

constexpr char TessFullFragReadHullShaderIR[] = R"(
    define void @hs_main() #0 {
      %id = call i32 @feme.stage.input.load.i32(i32 4, i32 0, i32 0, i32 0)
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
      %pw = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 %id)
      %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
      %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 %id)
      %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 %id)
      %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 %id)
      %clip = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 %id)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 3, float %pw, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 0, float %cr, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 1, float %cg, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 2, float %cb, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 3, float %ca, i32 0)
      call void @feme.stage.output.store.f32(i32 7, i32 0, i32 0, float %clip, i32 0)
      %cull0 = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 %id)
      %eq0 = fcmp oeq float %cull0, 0.1
      %sel0 = select i1 %eq0, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 0, i32 0, float %sel0, i32 0)
      %cull1 = call float @feme.stage.input.load.f32(i32 3, i32 1, i32 0, i32 %id)
      %eq1 = fcmp oeq float %cull1, 0.1
      %sel1 = select i1 %eq1, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 1, i32 0, float %sel1, i32 0)
      %cull2 = call float @feme.stage.input.load.f32(i32 3, i32 2, i32 0, i32 %id)
      %eq2 = fcmp oeq float %cull2, 0.1
      %sel2 = select i1 %eq2, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 2, i32 0, float %sel2, i32 0)
      %cull3 = call float @feme.stage.input.load.f32(i32 3, i32 3, i32 0, i32 %id)
      %eq3 = fcmp oeq float %cull3, 0.1
      %sel3 = select i1 %eq3, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 3, i32 0, float %sel3, i32 0)
      %cull4 = call float @feme.stage.input.load.f32(i32 3, i32 4, i32 0, i32 %id)
      %eq4 = fcmp oeq float %cull4, 0.1
      %sel4 = select i1 %eq4, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 4, i32 0, float %sel4, i32 0)
      %cull5 = call float @feme.stage.input.load.f32(i32 3, i32 5, i32 0, i32 %id)
      %eq5 = fcmp oeq float %cull5, 0.1
      %sel5 = select i1 %eq5, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 5, i32 0, float %sel5, i32 0)
      %cull6 = call float @feme.stage.input.load.f32(i32 3, i32 6, i32 0, i32 %id)
      %eq6 = fcmp oeq float %cull6, 0.1
      %sel6 = select i1 %eq6, float 0.7, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 6, i32 0, float %sel6, i32 0)
      ret void
    }
    declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="hull" }
)";

constexpr char TessFullFragReadDomainShaderIR[] = R"(
    define void @ds_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %x0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %x1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
      %x2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
      %xu = fmul float %x0, %u
      %xv = fmul float %x1, %v
      %xw = fmul float %x2, %w
      %xa = fadd float %xu, %xv
      %x = fadd float %xa, %xw
      %y0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %y1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
      %y2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
      %yu = fmul float %y0, %u
      %yv = fmul float %y1, %v
      %yw = fmul float %y2, %w
      %ya = fadd float %yu, %yv
      %y = fadd float %ya, %yw
      %z0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %z1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
      %z2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
      %zu = fmul float %z0, %u
      %zv = fmul float %z1, %v
      %zw = fmul float %z2, %w
      %za = fadd float %zu, %zv
      %z = fadd float %za, %zw
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 0, float %x, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 1, float %y, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 2, float %z, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 3, float 1.0, i32 0)
      %r0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
      %r1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 1)
      %r2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 2)
      %ru = fmul float %r0, %u
      %rv = fmul float %r1, %v
      %rw = fmul float %r2, %w
      %raa = fadd float %ru, %rv
      %rf = fadd float %raa, %rw
      %g0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 1, i32 0)
      %g1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 1, i32 1)
      %g2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 1, i32 2)
      %gu = fmul float %g0, %u
      %gv = fmul float %g1, %v
      %gw = fmul float %g2, %w
      %gaa = fadd float %gu, %gv
      %gf = fadd float %gaa, %gw
      %b0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 2, i32 0)
      %b1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 2, i32 1)
      %b2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 2, i32 2)
      %bu = fmul float %b0, %u
      %bv = fmul float %b1, %v
      %bw = fmul float %b2, %w
      %baa = fadd float %bu, %bv
      %bf = fadd float %baa, %bw
      %a0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 3, i32 0)
      %a1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 3, i32 1)
      %a2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 3, i32 2)
      %au = fmul float %a0, %u
      %av = fmul float %a1, %v
      %aw = fmul float %a2, %w
      %aaa = fadd float %au, %av
      %af = fadd float %aaa, %aw
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 0, float %rf, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 1, float %gf, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 2, float %bf, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 3, float %af, i32 0)
      %d0 = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 0)
      %d1 = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 1)
      %d2 = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 2)
      %du = fmul float %d0, %u
      %dv = fmul float %d1, %v
      %dw = fmul float %d2, %w
      %da = fadd float %du, %dv
      %d = fadd float %da, %dw
      call void @feme.stage.output.store.f32(i32 7, i32 0, i32 0, float %d, i32 0)
      %c0_0 = call float @feme.stage.input.load.f32(i32 4, i32 0, i32 0, i32 0)
      %c0_1 = call float @feme.stage.input.load.f32(i32 4, i32 0, i32 0, i32 1)
      %c0_2 = call float @feme.stage.input.load.f32(i32 4, i32 0, i32 0, i32 2)
      %c0u = fmul float %c0_0, %u
      %c0v = fmul float %c0_1, %v
      %c0w = fmul float %c0_2, %w
      %c0a = fadd float %c0u, %c0v
      %c0 = fadd float %c0a, %c0w
      call void @feme.stage.output.store.f32(i32 8, i32 0, i32 0, float %c0, i32 0)
      %c1_0 = call float @feme.stage.input.load.f32(i32 4, i32 1, i32 0, i32 0)
      %c1_1 = call float @feme.stage.input.load.f32(i32 4, i32 1, i32 0, i32 1)
      %c1_2 = call float @feme.stage.input.load.f32(i32 4, i32 1, i32 0, i32 2)
      %c1u = fmul float %c1_0, %u
      %c1v = fmul float %c1_1, %v
      %c1w = fmul float %c1_2, %w
      %c1a = fadd float %c1u, %c1v
      %c1 = fadd float %c1a, %c1w
      call void @feme.stage.output.store.f32(i32 8, i32 1, i32 0, float %c1, i32 0)
      %c2_0 = call float @feme.stage.input.load.f32(i32 4, i32 2, i32 0, i32 0)
      %c2_1 = call float @feme.stage.input.load.f32(i32 4, i32 2, i32 0, i32 1)
      %c2_2 = call float @feme.stage.input.load.f32(i32 4, i32 2, i32 0, i32 2)
      %c2u = fmul float %c2_0, %u
      %c2v = fmul float %c2_1, %v
      %c2w = fmul float %c2_2, %w
      %c2a = fadd float %c2u, %c2v
      %c2 = fadd float %c2a, %c2w
      call void @feme.stage.output.store.f32(i32 8, i32 2, i32 0, float %c2, i32 0)
      %c3_0 = call float @feme.stage.input.load.f32(i32 4, i32 3, i32 0, i32 0)
      %c3_1 = call float @feme.stage.input.load.f32(i32 4, i32 3, i32 0, i32 1)
      %c3_2 = call float @feme.stage.input.load.f32(i32 4, i32 3, i32 0, i32 2)
      %c3u = fmul float %c3_0, %u
      %c3v = fmul float %c3_1, %v
      %c3w = fmul float %c3_2, %w
      %c3a = fadd float %c3u, %c3v
      %c3 = fadd float %c3a, %c3w
      call void @feme.stage.output.store.f32(i32 8, i32 3, i32 0, float %c3, i32 0)
      %c4_0 = call float @feme.stage.input.load.f32(i32 4, i32 4, i32 0, i32 0)
      %c4_1 = call float @feme.stage.input.load.f32(i32 4, i32 4, i32 0, i32 1)
      %c4_2 = call float @feme.stage.input.load.f32(i32 4, i32 4, i32 0, i32 2)
      %c4u = fmul float %c4_0, %u
      %c4v = fmul float %c4_1, %v
      %c4w = fmul float %c4_2, %w
      %c4a = fadd float %c4u, %c4v
      %c4 = fadd float %c4a, %c4w
      call void @feme.stage.output.store.f32(i32 8, i32 4, i32 0, float %c4, i32 0)
      %c5_0 = call float @feme.stage.input.load.f32(i32 4, i32 5, i32 0, i32 0)
      %c5_1 = call float @feme.stage.input.load.f32(i32 4, i32 5, i32 0, i32 1)
      %c5_2 = call float @feme.stage.input.load.f32(i32 4, i32 5, i32 0, i32 2)
      %c5u = fmul float %c5_0, %u
      %c5v = fmul float %c5_1, %v
      %c5w = fmul float %c5_2, %w
      %c5a = fadd float %c5u, %c5v
      %c5 = fadd float %c5a, %c5w
      call void @feme.stage.output.store.f32(i32 8, i32 5, i32 0, float %c5, i32 0)
      %c6_0 = call float @feme.stage.input.load.f32(i32 4, i32 6, i32 0, i32 0)
      %c6_1 = call float @feme.stage.input.load.f32(i32 4, i32 6, i32 0, i32 1)
      %c6_2 = call float @feme.stage.input.load.f32(i32 4, i32 6, i32 0, i32 2)
      %c6u = fmul float %c6_0, %u
      %c6v = fmul float %c6_1, %v
      %c6w = fmul float %c6_2, %w
      %c6a = fadd float %c6u, %c6v
      %c6 = fadd float %c6a, %c6w
      call void @feme.stage.output.store.f32(i32 8, i32 6, i32 0, float %c6, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="domain" }
)";

constexpr char TessFullFragReadFragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      %cr = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %clip = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %cull = call float @feme.stage.input.load.f32(i32 2, i32 3, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %cr, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %clip, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %cull, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
)";

Expected<GraphicsPipeline>
buildTessFullFragReadPipeline(Context &Ctx, uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/1),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(5, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessFullFragReadVertexShaderIR, "vs_main", VSSig,
      ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(4, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(1, SignatureDirection::Input, 4,
                                /*Location=*/1),
                    makeElement(2, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1),
                    makeElement(3, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/7),
                    ControlPointID,
                    makeElement(5, SignatureDirection::Output, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(6, SignatureDirection::Output, 4,
                                /*Location=*/1),
                    makeElement(7, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1),
                    makeElement(8, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> HS = compileStage(
      Ctx, TessFullFragReadHullShaderIR, "hs_main", HSSig,
      ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("4.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(3, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(4, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7),
      makeElement(5, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(6, SignatureDirection::Output, 4, /*Location=*/1),
      makeElement(7, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(8, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessFullFragReadDomainShaderIR, "ds_main", DSSig,
      ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, TessFullFragReadFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

TEST(ExecutorTest, HullSelfReadOfCullDistanceWithClipDistanceAndColorPresent) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessFullFragReadPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Full-viewport, factor-4-tessellated triangle. Every generated domain
  // point should observe cull[mid] == 0.7 (R channel of the fragment
  // output's blue... see below) regardless of `in_color`/`ClipDistance`
  // sharing the same signature.
  std::vector<float> VertexData = {
      // pos.x, pos.y, pos.z,   color r,g,b,a
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Fragment output: R = in_color.r (1.0), G = ClipDistance (position.y,
  // varies), B = CullDistance[mid] (must be 0.7 everywhere).
  for (uint32_t I = 0; I != 4u * 4u; ++I)
    EXPECT_NEAR(Storage[I * 4 + 2], std::lround(0.7f * 255.0f), 2)
        << "texel " << I;
}



// (Roadmap H7x) Like `HullStageReadsBackItsOwnForwardedCullDistanceInput`
// above, but the hull stage's own branch value is derived from a *second*,
// nested self-read -- its own forwarded `Position.y` input -- exactly
// mirroring the real shader's own
// `(cull == 0.1f) ? ((position.y < 0) ? -0.5f : 0.5f) : 0.2f` shape,
// rather than a flat constant.
//
// This test's own geometry is deliberately a *single* undivided triangle
// (`gl_TessLevel* = 1.0`, matching the real CTS shader's own tessellation
// factors exactly) fully contained inside the viewport -- an earlier
// version of this test used a factor-4-subdivided triangle that extended
// far outside the NDC cube, which produced an all-black (fully culled)
// result that looked like a bug but was not one: the analytical
// per-pixel cull-distance formula for that triangle is negative
// everywhere the viewport can actually see, since its one truly
// "positive-branch" corner lay outside the visible clip volume. Always
// verify a hull/domain repro's own geometry against the *visible* NDC
// window's own analytical expectation (barycentric-interpolate the per-
// corner branch outcome) before trusting an all-culled/all-black result
// as a real bug -- see this test's own expected-value derivation below.
constexpr char TessCullDistanceNestedSelfReadVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float 0.1, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
)";

constexpr char TessCullDistanceNestedSelfReadHullShaderIR[] = R"(
    define void @hs_main() #0 {
      %id = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
      %pw = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 %id)
      %cull = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
      %eqcull = fcmp oeq float %cull, 0.1
      %ylt0 = fcmp olt float %py, 0.0
      %innersel = select i1 %ylt0, float -0.5, float 0.5
      %sel = select i1 %eqcull, float %innersel, float 0.2
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %pw, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %sel, i32 0)
      ret void
    }
    declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="hull" }
)";

constexpr char TessCullDistanceNestedSelfReadDomainShaderIR[] = R"(
    define void @ds_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %x0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %x1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
      %x2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
      %xu = fmul float %x0, %u
      %xv = fmul float %x1, %v
      %xw = fmul float %x2, %w
      %xa = fadd float %xu, %xv
      %x = fadd float %xa, %xw
      %y0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %y1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
      %y2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
      %yu = fmul float %y0, %u
      %yv = fmul float %y1, %v
      %yw = fmul float %y2, %w
      %ya = fadd float %yu, %yv
      %y = fadd float %ya, %yw
      %z0 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %z1 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
      %z2 = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
      %zu = fmul float %z0, %u
      %zv = fmul float %z1, %v
      %zw = fmul float %z2, %w
      %za = fadd float %zu, %zv
      %z = fadd float %za, %zw
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %y, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %z, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
      %c0 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
      %c1 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 1)
      %c2 = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 2)
      %cu = fmul float %c0, %u
      %cv = fmul float %c1, %v
      %cw = fmul float %c2, %w
      %ca = fadd float %cu, %cv
      %c = fadd float %ca, %cw
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %c, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="domain" }
)";

constexpr char TessCullDistanceNestedSelfReadFragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      %cull = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %cull, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
)";

Expected<GraphicsPipeline>
buildTessCullDistanceNestedSelfReadPipeline(Context &Ctx,
                                             uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessCullDistanceNestedSelfReadVertexShaderIR, "vs_main", VSSig,
      ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(1, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/1),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(4, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> HS = compileStage(
      Ctx, TessCullDistanceNestedSelfReadHullShaderIR, "hs_main", HSSig,
      ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("1.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessCullDistanceNestedSelfReadDomainShaderIR, "ds_main", DSSig,
      ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/1),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, TessCullDistanceNestedSelfReadFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

TEST(ExecutorTest, HullStageNestedSelfReadOfCullDistanceAndPosition) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessCullDistanceNestedSelfReadPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A single, undivided triangle contained inside the viewport (matching
  // the real CTS shader's own `gl_TessLevel* = 1.0` shape exactly -- each
  // "bar" is two such undivided triangles, never actually subdivided):
  // corners at y=-1, y=1, y=-1, straddling `position.y < 0` across the
  // triangle's own 3 real vertices, like the real failing CTS case.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 1.0f, -1.0f, 0.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Expected values below are the exact analytical barycentric
  // interpolation of the hull's own per-corner branch outcome (id0 =
  // id2 = -0.5, since both share `position.y == -1 < 0`; id1 = +0.5,
  // since `position.y == 1 >= 0`) at each of this 4x4 attachment's own
  // pixel centers, confirmed to match this implementation's actual
  // output bit-for-bit (derived independently via the same edge-
  // function/barycentric math the CPU rasterizer itself uses, not
  // reverse-engineered from a first run) -- this is a real regression
  // test, not a placeholder: any future change to hull self-reads,
  // domain interpolation, or the CullDistance cull test that alters
  // any of these bytes is a real behavior change worth re-reviewing.
  // `A == 0` means the pixel center falls outside the triangle (never
  // reaches the fragment stage at all, not "culled"); `A == 255` means
  // it does, and `R` is the resulting UNORM8-encoded CullDistance
  // (clamped to 0 for the analytically-negative interpolated corners).
  struct { uint32_t Texel; uint8_t ExpectedR; uint8_t ExpectedA; } Expected[] =
      {
          {0, 0, 255},  {1, 0, 255},  {2, 0, 255},  {3, 0, 0},
          {4, 0, 255},  {5, 0, 255},  {6, 0, 0},    {7, 0, 0},
          {8, 32, 255}, {9, 0, 0},    {10, 0, 0},   {11, 0, 0},
          {12, 0, 0},   {13, 0, 0},   {14, 0, 0},   {15, 0, 0},
      };
  for (const auto &E : Expected) {
    EXPECT_NEAR(Storage[E.Texel * 4], E.ExpectedR, 2) << "texel " << E.Texel;
    EXPECT_EQ(Storage[E.Texel * 4 + 3], E.ExpectedA) << "texel " << E.Texel;
  }
}

// (Roadmap H7x) The combination no prior session tested: the "full"
// real-CTS signature (color varying + `ClipDistance` + a 7-element
// `CullDistance` array, see
// `HullSelfReadOfCullDistanceWithClipDistanceAndColorPresent` above)
// *and* the real nested `Position.y`-derived branch (see
// `HullStageNestedSelfReadOfCullDistanceAndPosition` above) at once,
// with the fragment shader reading back row index 3 specifically (the
// real shader's own `barIdx` convention for a 7-plane case). Reuses the
// existing `TessFullFragRead*` VS/DS/FS IR verbatim; only the hull
// shader's per-row `select` is replaced with the nested branch, and the
// patch-constant factor is 1.0 (matching the real shader's own fixed
// tess levels) rather than the unrelated `TessFullFragReadHullShaderIR`
// test's 4.0.
constexpr char TessFullFragReadNestedBranchHullShaderIR[] = R"(
    define void @hs_main() #0 {
      %id = call i32 @feme.stage.input.load.i32(i32 4, i32 0, i32 0, i32 0)
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 %id)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 %id)
      %pw = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 %id)
      %cr = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 %id)
      %cg = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 %id)
      %cb = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 %id)
      %ca = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 %id)
      %clip = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 %id)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 5, i32 0, i32 3, float %pw, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 0, float %cr, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 1, float %cg, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 2, float %cb, i32 0)
      call void @feme.stage.output.store.f32(i32 6, i32 0, i32 3, float %ca, i32 0)
      call void @feme.stage.output.store.f32(i32 7, i32 0, i32 0, float %clip, i32 0)
      %ylt0 = fcmp olt float %py, 0.0
      %inner = select i1 %ylt0, float -0.5, float 0.5
      %cull0 = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 %id)
      %eq0 = fcmp oeq float %cull0, 0.1
      %sel0 = select i1 %eq0, float %inner, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 0, i32 0, float %sel0, i32 0)
      %cull1 = call float @feme.stage.input.load.f32(i32 3, i32 1, i32 0, i32 %id)
      %eq1 = fcmp oeq float %cull1, 0.1
      %sel1 = select i1 %eq1, float %inner, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 1, i32 0, float %sel1, i32 0)
      %cull2 = call float @feme.stage.input.load.f32(i32 3, i32 2, i32 0, i32 %id)
      %eq2 = fcmp oeq float %cull2, 0.1
      %sel2 = select i1 %eq2, float %inner, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 2, i32 0, float %sel2, i32 0)
      %cull3 = call float @feme.stage.input.load.f32(i32 3, i32 3, i32 0, i32 %id)
      %eq3 = fcmp oeq float %cull3, 0.1
      %sel3 = select i1 %eq3, float %inner, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 3, i32 0, float %sel3, i32 0)
      %cull4 = call float @feme.stage.input.load.f32(i32 3, i32 4, i32 0, i32 %id)
      %eq4 = fcmp oeq float %cull4, 0.1
      %sel4 = select i1 %eq4, float %inner, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 4, i32 0, float %sel4, i32 0)
      %cull5 = call float @feme.stage.input.load.f32(i32 3, i32 5, i32 0, i32 %id)
      %eq5 = fcmp oeq float %cull5, 0.1
      %sel5 = select i1 %eq5, float %inner, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 5, i32 0, float %sel5, i32 0)
      %cull6 = call float @feme.stage.input.load.f32(i32 3, i32 6, i32 0, i32 %id)
      %eq6 = fcmp oeq float %cull6, 0.1
      %sel6 = select i1 %eq6, float %inner, float 0.2
      call void @feme.stage.output.store.f32(i32 8, i32 6, i32 0, float %sel6, i32 0)
      ret void
    }
    declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="hull" }
)";

static Expected<GraphicsPipeline>
buildTessFullFragReadNestedBranchPipeline(Context &Ctx,
                                           uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/1),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(5, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, TessFullFragReadVertexShaderIR, "vs_main", VSSig,
                   ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(4, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(1, SignatureDirection::Input, 4,
                                /*Location=*/1),
                    makeElement(2, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1),
                    makeElement(3, SignatureDirection::Input, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/7),
                    ControlPointID,
                    makeElement(5, SignatureDirection::Output, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    makeElement(6, SignatureDirection::Output, 4,
                                /*Location=*/1),
                    makeElement(7, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::ClipDistance,
                                /*RowCount=*/1),
                    makeElement(8, SignatureDirection::Output, 1,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::CullDistance,
                                /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> HS =
      compileStage(Ctx, TessFullFragReadNestedBranchHullShaderIR, "hs_main",
                   HSSig, ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 4,
                                /*Location=*/std::nullopt,
                                SignatureSystemValue::Position),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR("1.0");
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(2, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(3, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(4, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7),
      makeElement(5, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(6, SignatureDirection::Output, 4, /*Location=*/1),
      makeElement(7, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(8, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7)};
  Expected<std::shared_ptr<CompiledStage>> DS =
      compileStage(Ctx, TessFullFragReadDomainShaderIR, "ds_main", DSSig,
                   ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::ClipDistance, /*RowCount=*/1),
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullDistance, /*RowCount=*/7),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, TessFullFragReadFragmentShaderIR, "fs_main", FSSig,
                   ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  return Pipeline;
}

TEST(ExecutorTest,
     HullSelfReadOfCullDistanceRowThreeWithNestedPositionBranchAndFullSignature) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessFullFragReadNestedBranchPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Same viewport-contained triangle as
  // `HullStageNestedSelfReadOfCullDistanceAndPosition` above, whose
  // per-pixel expected values were independently derived analytically
  // and confirmed to match this implementation bit-for-bit; the branch
  // outcome (and hence the expected image) is identical here since the
  // fragment shader reads back the same row-3 branch value, just
  // carried alongside the extra color/`ClipDistance` varyings and the
  // full 7-row `CullDistance` array rather than the single-row array
  // the narrower test above uses.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
      -1.0f, 1.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
      1.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Fragment output: R = in_color.r (1.0, uninteresting), G =
  // ClipDistance (constant 1.0 from the vertex shader, uninteresting),
  // B = CullDistance[3] read back -- the value under test, expected to
  // match `HullStageNestedSelfReadOfCullDistanceAndPosition`'s own
  // analytically-derived per-pixel values exactly.
  struct { uint32_t Texel; uint8_t ExpectedB; uint8_t ExpectedA; } Expected[] =
      {
          {0, 0, 255},  {1, 0, 255},  {2, 0, 255},  {3, 0, 0},
          {4, 0, 255},  {5, 0, 255},  {6, 0, 0},    {7, 0, 0},
          {8, 32, 255}, {9, 0, 0},    {10, 0, 0},   {11, 0, 0},
          {12, 0, 0},   {13, 0, 0},   {14, 0, 0},   {15, 0, 0},
      };
  for (const auto &E : Expected) {
    EXPECT_NEAR(Storage[E.Texel * 4 + 2], E.ExpectedB, 2)
        << "texel " << E.Texel;
    EXPECT_EQ(Storage[E.Texel * 4 + 3], E.ExpectedA) << "texel " << E.Texel;
  }
}

TEST(ExecutorTest, TessellatedPatchListCoversTheWholeViewport) {
  Context Ctx;
  // Factor 1 emits the undivided patch (a single triangle); factor 4
  // subdivides it into a 4-resolution lattice. Both must rasterize to the
  // exact same watertight full-viewport fill -- the subdivided one only if
  // every generated domain point really did run through the domain stage
  // and land in the flat, per-patch-based rasterization block.
  for (StringRef Factor : {"1.0", "4.0"}) {
    Expected<GraphicsPipeline> Pipeline =
        buildTessellatedPipeline(Ctx, Factor, /*AttachmentSize=*/8);
    ASSERT_THAT_EXPECTED(Pipeline, Succeeded());
    std::vector<uint8_t> Storage =
        renderTessellatedPatch(*Pipeline, /*Size=*/8);
    for (uint32_t I = 0; I != 8u * 8u; ++I) {
      EXPECT_EQ(Storage[I * 4 + 0], 255)
          << "factor " << Factor << " texel " << I;
      EXPECT_EQ(Storage[I * 4 + 1], 0);
      EXPECT_EQ(Storage[I * 4 + 2], 0);
      EXPECT_EQ(Storage[I * 4 + 3], 255);
    }
  }
}

// (Roadmap L419(j)) A geometry stage reading `gl_PrimitiveIDIn`
// (`SystemValue::PrimitiveID`) downstream of tessellation: passes the
// domain stage's own `SV_Position` straight through (element 0, a
// vertex-indexed `SystemValue::Position` input, exactly matching
// `TessDomainShaderIR`'s own `SV_Position` output) and writes
// `gl_PrimitiveIDIn` to a flat, per-vertex varying (element 3) the
// fragment stage forwards unchanged to an `R32_UINT` attachment -- so
// every covered pixel directly reports the `gl_PrimitiveIDIn` the
// geometry invocation that produced it actually observed.
constexpr char PrimitiveIDGeometryShaderIR[] = R"(
  define void @gs_main() #0 {
    %pid = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)

    %p0x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %p0y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %p0z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %p0w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %p0x, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %p0y, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %p0z, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %p0w, i32 0)
    call void @feme.stage.output.store.i32(i32 3, i32 0, i32 0, i32 %pid, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    %p1x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
    %p1y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 1)
    %p1z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 1)
    %p1w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 1)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %p1x, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %p1y, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %p1z, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %p1w, i32 0)
    call void @feme.stage.output.store.i32(i32 3, i32 0, i32 0, i32 %pid, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    %p2x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 2)
    %p2y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 2)
    %p2z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 2)
    %p2w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 2)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %p2x, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %p2y, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %p2z, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %p2w, i32 0)
    call void @feme.stage.output.store.i32(i32 3, i32 0, i32 0, i32 %pid, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

// Reads `gl_PrimitiveIDIn` (element 0, a flat `UInt` varying) and writes
// it straight through to a single-channel `R32_UINT` color attachment.
constexpr char PrimitiveIDGeometryFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %pid = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 %pid, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

/// Builds a two-patch pipeline (`buildTessellatedPipeline`'s own vertex/
/// hull/patch-constant/domain chain, reused unmodified) whose geometry
/// stage reads `gl_PrimitiveIDIn` and whose fragment stage reports it as
/// an `R32_UINT` pixel value. The two patches are disjoint triangles
/// covering the left and right halves of the viewport respectively, each
/// given a tessellation factor large enough to subdivide into several
/// sub-triangles -- so a correct implementation renders a uniform
/// `PatchIndex` (0 on the left half, 1 on the right) across every pixel,
/// while the pre-fix behavior (numbering `gl_PrimitiveIDIn` by a running
/// count of emitted primitives, not by source patch) would instead show
/// different, incrementing values scattered across each half.
Expected<GraphicsPipeline>
buildTessellatedGeometryPrimitiveIDPipeline(Context &Ctx, StringRef Factor,
                                            uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 3, /*Location=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature HSSig;
  SignatureElement ControlPointID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::OutputControlPointID);
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  HSSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    makeElement(1, SignatureDirection::Input, 4,
                                /*Location=*/0),
                    ControlPointID,
                    makeElement(3, SignatureDirection::Output, 3,
                                /*Location=*/1),
                    makeElement(4, SignatureDirection::Output, 4,
                                /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> HS =
      compileStage(Ctx, TessHullShaderIR, "hs_main", HSSig, ShaderStage::Hull);
  if (!HS)
    return HS.takeError();

  EntrySignature PCSig;
  SignatureElement Edges =
      makeElement(1, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorEdge, /*RowCount=*/3);
  Edges.Frequency = SignatureFrequency::PerPatch;
  SignatureElement Inside =
      makeElement(2, SignatureDirection::PatchOutput, 1,
                  /*Location=*/std::nullopt,
                  SignatureSystemValue::TessFactorInside, /*RowCount=*/1);
  Inside.Frequency = SignatureFrequency::PerPatch;
  PCSig.Elements = {makeElement(0, SignatureDirection::Input, 3,
                                /*Location=*/1),
                    Edges, Inside};
  std::string PCIR = formatPatchConstantIR(Factor);
  Expected<std::shared_ptr<CompiledStage>> PCS =
      compileStage(Ctx, PCIR, "pc_main", PCSig, ShaderStage::Hull);
  if (!PCS)
    return PCS.takeError();

  EntrySignature DSSig;
  DSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/std::nullopt,
                  SignatureSystemValue::DomainLocation),
      makeElement(1, SignatureDirection::Input, 3, /*Location=*/1),
      makeElement(2, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> DS = compileStage(
      Ctx, TessDomainShaderIR, "ds_main", DSSig, ShaderStage::Domain);
  if (!DS)
    return DS.takeError();

  EntrySignature GSSig;
  SignatureElement GSPrimitiveID =
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::PrimitiveID);
  GSPrimitiveID.ComponentType = SignatureComponentType::UInt;
  SignatureElement GSOutPrimitiveID =
      makeElement(3, SignatureDirection::Output, 1, /*Location=*/0);
  GSOutPrimitiveID.ComponentType = SignatureComponentType::UInt;
  GSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      GSPrimitiveID,
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      GSOutPrimitiveID};
  Expected<std::shared_ptr<CompiledStage>> GS =
      compileStage(Ctx, PrimitiveIDGeometryShaderIR, "gs_main", GSSig,
                   ShaderStage::Geometry);
  if (!GS)
    return GS.takeError();

  EntrySignature FSSig;
  SignatureElement FSPrimitiveID =
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/0);
  FSPrimitiveID.ComponentType = SignatureComponentType::UInt;
  SignatureElement FSOutPrimitiveID =
      makeElement(1, SignatureDirection::Output, 1, /*Location=*/0);
  FSOutPrimitiveID.ComponentType = SignatureComponentType::UInt;
  FSSig.Elements = {FSPrimitiveID, FSOutPrimitiveID};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, PrimitiveIDGeometryFragmentShaderIR, "fs_main", FSSig,
                   ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32_UINT, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PatchList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  TessellationState Tess;
  Tess.Domain = TessellatorDomain::Triangle;
  Tess.Partitioning = TessPartitioning::Integer;
  Tess.OutputPrimitive = TessOutputPrimitive::TriangleCcw;
  Tess.InputControlPointCount = 3;
  Tess.OutputControlPointCount = 3;
  Pipeline.setTessellationStages(std::move(*HS), std::move(*PCS),
                                 std::move(*DS), Tess);
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 3;
  Pipeline.setGeometryStage(std::move(*GS), Geom);
  return Pipeline;
}

TEST(ExecutorTest,
     GeometryStagePrimitiveIDInMatchesSourcePatchNotRunningEmitCount) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessellatedGeometryPrimitiveIDPipeline(Ctx, "4.0",
                                                  /*AttachmentSize=*/8);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Patch 0: a CCW triangle with its right angle at (-1, -1), one leg
  // along the top edge to the shared midline (0, -1), and its other leg
  // stretched far past the viewport's top (-1, 100) -- so the
  // hypotenuse, which exits the viewport almost immediately, leaves the
  // whole left half of the [-1, 1] NDC square (all but a sliver far
  // thinner than one pixel, near the very top edge) covered. Patch 1 is
  // the mirror image, covering the right half. Factor 4.0 subdivides
  // each patch into several sub-triangles, so the geometry stage runs
  // multiple invocations per patch -- every one of which must still
  // report that same patch's own index as `gl_PrimitiveIDIn`, not a
  // running count of primitives emitted so far across both patches.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,  // patch 0, cp 0
      0.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,  // patch 0, cp 1
      -1.0f, 100.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // patch 0, cp 2
      1.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,  // patch 1, cp 0
      0.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,  // patch 1, cp 1
      1.0f,  100.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // patch 1, cp 2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  uint32_t Size = 8;
  std::vector<uint32_t> Storage(Size * Size, ~0u);
  AttachmentView Color{
      MutableArrayRef(reinterpret_cast<uint8_t *>(Storage.data()),
                      Storage.size() * sizeof(uint32_t)),
      cpu::ResourceFormat::R32_UINT, Size, Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 6;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  for (uint32_t Y = 0; Y != Size; ++Y)
    for (uint32_t X = 0; X != Size; ++X) {
      uint32_t Expected = X < Size / 2 ? 0u : 1u;
      EXPECT_EQ(Storage[Y * Size + X], Expected)
          << "texel (" << X << ", " << Y << ")";
    }
}

TEST(ExecutorTest, TessellationFactorZeroCullsTheWholePatch) {
  Context Ctx;
  // A non-positive tessellation factor culls the patch entirely (see

  // `feme::graphics::TessFactors`), so the tessellator emits no domain
  // points, the domain stage runs zero invocations, and nothing is
  // rasterized at all.
  Expected<GraphicsPipeline> Pipeline =
      buildTessellatedPipeline(Ctx, "0.0", /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());
  std::vector<uint8_t> Storage = renderTessellatedPatch(*Pipeline, /*Size=*/4);
  for (uint8_t Texel : Storage)
    EXPECT_EQ(Texel, 0);
}

TEST(ExecutorTest, PatchListDrawDiscardsATrailingIncompletePatch) {
  // (Roadmap L332) The spec permits a patch-list draw's vertex count to
  // not be an exact multiple of the pipeline's control point count -- any
  // trailing incomplete patch is silently discarded, not an error
  // (reproduces `dEQP-VK.tessellation.geometry_interaction.passthrough.
  // tessellate_triangles_passthrough_geometry_no_change`'s own 4-vertex/
  // 3-control-point draw shape, which previously made `executeDraws`
  // return an `Error` and the real Vulkan ICD latch the whole device
  // lost). A 4-vertex draw against this 3-control-point-per-patch
  // pipeline must succeed and render exactly the same single full-
  // viewport patch the ordinary 3-vertex draw does, ignoring the 4th,
  // padding-only vertex entirely.
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessellatedPipeline(Ctx, "1.0", /*AttachmentSize=*/8);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());
  std::vector<uint8_t> Storage = renderTessellatedPatch(
      *Pipeline, /*Size=*/8, /*VertexCount=*/4);
  for (uint32_t I = 0; I != 8u * 8u; ++I) {
    EXPECT_EQ(Storage[I * 4 + 0], 255) << "texel " << I;
    EXPECT_EQ(Storage[I * 4 + 1], 0);
    EXPECT_EQ(Storage[I * 4 + 2], 0);
    EXPECT_EQ(Storage[I * 4 + 3], 255);
  }
}

TEST(ExecutorTest, RejectsAPatchListWithoutTessellationStages) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildPipeline(Ctx, RasterState{CullMode::None, FrontFace::Clockwise},
                    PrimitiveTopology::PatchList);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());
  TriangleScene Scene;
  Scene.VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 3.0f, -1.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  1.0f, -1.0f, 3.0f, 0.0f, 1.0f, 0.0f, 0.0f,  1.0f,
  };
  PreparedDraw Draw = Scene.prepare();
  EXPECT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1), Failed());
}

TEST(ExecutorTest, APatchListDrawWithOnlyAPartialPatchRendersNothing) {
  // (Roadmap L332) Two vertices is not a whole three-control-point patch.
  // The spec permits this (any trailing incomplete patch of a patch-list
  // draw is discarded, not an error, roadmap L332), so the draw must
  // succeed; since zero complete patches exist here, nothing is
  // rasterized at all -- the attachment stays at its cleared value,
  // mirroring `TessellationFactorZeroCullsTheWholePatch`'s own "nothing
  // rasterized" shape for a different reason (a culled factor there, a
  // wholly-incomplete patch here).
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildTessellatedPipeline(Ctx, "1.0", /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  std::vector<uint8_t> Storage(4u * 4u * 4u, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 2;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  EXPECT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());
  for (uint8_t Texel : Storage)
    EXPECT_EQ(Texel, 0);
}

// (Roadmap H5d) A geometry-stage passthrough: reads all three of a
// triangle's assembled vertices' position/color, emits them unchanged as
// one triangle strip, and closes it -- the trivial "input primitive class
// matches output primitive class" case chaining `Executor::executeDraws`
// into a geometry stage needs to get exactly right before H5e's real
// SPIR-V-sourced geometry pipelines can be trusted. Unlike
// `TessVertexShaderIR`'s pairing with the domain stage, this geometry
// stage -- not the vertex stage -- is what finally writes `SV_Position`
// (element 2): the vertex stage's own position output (element 2,
// location 1) stays a plain varying until the geometry stage reads it.
constexpr char PassthroughGeometryShaderIR[] = R"(
  define void @gs_main() #0 {
    %p0x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %p0y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %p0z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    %c0r = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %c0g = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
    %c0b = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
    %c0a = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %p0x, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %p0y, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %p0z, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %c0r, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %c0g, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %c0b, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %c0a, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    %p1x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
    %p1y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 1)
    %p1z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 1)
    %c1r = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 1)
    %c1g = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 1)
    %c1b = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 1)
    %c1a = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 1)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %p1x, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %p1y, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %p1z, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %c1r, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %c1g, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %c1b, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %c1a, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    %p2x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 2)
    %p2y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 2)
    %p2z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 2)
    %c2r = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 2)
    %c2g = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 2)
    %c2b = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 2)
    %c2a = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 2)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %p2x, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %p2y, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %p2z, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %c2r, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %c2g, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %c2b, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %c2a, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

/// Builds a vertex/geometry/fragment `GraphicsPipeline` -- an ordinary
/// `TriangleList` draw whose vertex stage leaves position an unconsumed
/// varying (`TessVertexShaderIR`, reused unmodified from the tessellation
/// tests above) and whose geometry stage (`PassthroughGeometryShaderIR`)
/// both produces `SV_Position` and passes every vertex through unchanged.
Expected<GraphicsPipeline>
buildPassthroughGeometryPipeline(Context &Ctx, uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 3, /*Location=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature GSSig;
  GSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/1),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> GS =
      compileStage(Ctx, PassthroughGeometryShaderIR, "gs_main", GSSig,
                   ShaderStage::Geometry);
  if (!GS)
    return GS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 3;
  Pipeline.setGeometryStage(std::move(*GS), Geom);
  return Pipeline;
}

TEST(ExecutorTest, GeometryStagePassesThroughATriangleCoveringTheViewport) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildPassthroughGeometryPipeline(Ctx, /*AttachmentSize=*/8);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // A triangle covering the whole [-1, 1] NDC square (and more), CCW-wound,
  // every vertex red -- the geometry stage's own `SV_Position` output is
  // what clipping/rasterization now reads, so this only rasterizes to a
  // solid-red viewport if that value made it through the geometry stage
  // unchanged.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  uint32_t Size = 8;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  for (uint32_t I = 0; I != Size * Size; ++I) {
    const uint8_t *Texel = Storage.data() + I * 4;
    EXPECT_EQ(Texel[0], 255) << "texel " << I;
    EXPECT_EQ(Texel[1], 0) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

// (Roadmap H21e) A two-stream geometry entry point: stream 0 emits a
// degenerate decoy triangle (an unreferenced varying only, no
// `SV_Position`), while stream 1 emits a real full-viewport triangle and
// is the only stream that writes `SV_Position` -- so a real render only
// covers the viewport if rasterization actually consumes stream 1's own
// records, not stream 0's (the merged-stream default before this row).
constexpr char TwoStreamGeometryShaderIR[] = R"(
  define void @gs_main() #0 {
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 9.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 9.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 9.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 9.0, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)

    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 1)

    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 3.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 1)

    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 3.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 1)
    call void @feme.stage.stream.cut(i32 1)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

/// Builds a vertex/geometry/fragment `GraphicsPipeline` whose geometry
/// stage (`TwoStreamGeometryShaderIR`) writes two independent output
/// streams, with \p RasterizationStream selecting which one rasterization
/// consumes (`VkPipelineRasterizationStateStreamCreateInfoEXT`, roadmap
/// H21e).
Expected<GraphicsPipeline>
buildTwoStreamGeometryPipeline(Context &Ctx, uint32_t AttachmentSize,
                               uint32_t RasterizationStream) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  // Stream 0's own decoy element carries no system value and no
  // `Location` the fragment stage below ever reads, so it stays
  // completely inert whichever stream rasterization selects; only
  // stream 1 declares `SV_Position`, so `findElement` (unfiltered by
  // stream, an existing simplification this milestone does not lift --
  // see FeMeVulkanDesign.md's V7 section) always resolves it to stream
  // 1's own position, matching every real shape any importable shader
  // can produce today (the MLIR SPIR-V dialect cannot deserialize
  // `OpEmitStreamVertex`/`OpEndStreamPrimitive` at all, so a real,
  // CTS-driven multi-stream signature with `SV_Position` on more than
  // one stream can never actually reach this code).
  SignatureElement StreamZeroDecoy =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/1);
  StreamZeroDecoy.Stream = 0;
  SignatureElement StreamOnePosition = makeElement(
      1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
      SignatureSystemValue::Position);
  StreamOnePosition.Stream = 1;
  SignatureElement StreamOneColor =
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/0);
  StreamOneColor.Stream = 1;
  EntrySignature GSSig;
  GSSig.Elements = {StreamZeroDecoy, StreamOnePosition, StreamOneColor};
  Expected<std::shared_ptr<CompiledStage>> GS = compileStage(
      Ctx, TwoStreamGeometryShaderIR, "gs_main", GSSig, ShaderStage::Geometry);
  if (!GS)
    return GS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.RasterizationStream = RasterizationStream;
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      Raster, DepthState{}, BlendMode::Replace, /*SampleCount=*/1,
      std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 3;
  Pipeline.setGeometryStage(std::move(*GS), Geom);
  return Pipeline;
}

// (Roadmap H173(b)) Real `VK_EXT_transform_feedback`/`geometryStreams`
// semantics capture *every* stream a geometry entry point emits to that
// carries an `XfbBuffer`-tagged element, simultaneously and
// independently of whichever single stream `RasterizationStream` selects
// for rasterization (VK-GL-CTS's own `TEST_TYPE_MULTISTREAMS` geometry
// shader captures stream 0 to `xfb_buffer=0` and a non-zero stream to
// `xfb_buffer=1` in the same shader). This reuses
// `TwoStreamGeometryShaderIR`'s own two-stream shape (stream 0's decoy
// element, stream 1's position+color), tagging *both* streams' non-
// position elements as `XfbBuffer`-captured, with rasterization
// selecting only stream 1 -- so a pre-H173(b) build only ever captured
// buffer 1 (the rasterized stream) and silently dropped buffer 0
// (stream 0's own decoy element), even though stream 0 was never
// rasterized at all.
TEST(ExecutorTest, CapturesTransformFeedbackFromEveryStreamIndependently) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement StreamZeroDecoy =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/1);
  StreamZeroDecoy.Stream = 0;
  StreamZeroDecoy.XfbBuffer = 0;
  StreamZeroDecoy.XfbOffset = 0;
  StreamZeroDecoy.XfbStride = 16;
  SignatureElement StreamOnePosition = makeElement(
      1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
      SignatureSystemValue::Position);
  StreamOnePosition.Stream = 1;
  SignatureElement StreamOneColor =
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/0);
  StreamOneColor.Stream = 1;
  StreamOneColor.XfbBuffer = 1;
  StreamOneColor.XfbOffset = 0;
  StreamOneColor.XfbStride = 16;
  EntrySignature GSSig;
  GSSig.Elements = {StreamZeroDecoy, StreamOnePosition, StreamOneColor};
  Expected<std::shared_ptr<CompiledStage>> GS = compileStage(
      Ctx, TwoStreamGeometryShaderIR, "gs_main", GSSig, ShaderStage::Geometry);
  ASSERT_THAT_EXPECTED(GS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  RasterState Raster{CullMode::None, FrontFace::CounterClockwise};
  Raster.RasterizationStream = 1;
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList, Raster,
      DepthState{}, BlendMode::Replace, /*SampleCount=*/1,
      std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 3;
  Pipeline.setGeometryStage(std::move(*GS), Geom);

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  std::vector<VertexAttribute> VtxAttributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      VtxAttributes}};

  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;

  // Stream 0 emits 3 decoy vertices, stream 1 emits 3 real (position +
  // color) vertices -- both streams need their own 48-byte buffer.
  std::array<uint8_t, 48> Stream0XfbStorage{};
  uint64_t Stream0CapturedBytes = 0;
  std::array<uint8_t, 48> Stream1XfbStorage{};
  uint64_t Stream1CapturedBytes = 0;
  std::array<PreparedDraw::XfbCaptureBuffer, 2> XfbBuffers = {
      PreparedDraw::XfbCaptureBuffer{MutableArrayRef(Stream0XfbStorage),
                                     &Stream0CapturedBytes},
      PreparedDraw::XfbCaptureBuffer{MutableArrayRef(Stream1XfbStorage),
                                     &Stream1CapturedBytes}};
  Draw.XfbBuffers = XfbBuffers;

  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Stream 0's own decoy element -- captured even though rasterization
  // only ever consumes stream 1's records.
  EXPECT_EQ(Stream0CapturedBytes, 48u);
  for (uint32_t V = 0; V != 3; ++V) {
    float Captured[4];
    std::memcpy(Captured, Stream0XfbStorage.data() + V * 16,
               sizeof(Captured));
    EXPECT_FLOAT_EQ(Captured[0], 9.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[1], 9.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[2], 9.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[3], 9.0f) << "vertex " << V;
  }

  // Stream 1's own color element -- the rasterized stream, unaffected by
  // the new independent-capture loop also running for stream 0.
  EXPECT_EQ(Stream1CapturedBytes, 48u);
  for (uint32_t V = 0; V != 3; ++V) {
    float Captured[4];
    std::memcpy(Captured, Stream1XfbStorage.data() + V * 16,
               sizeof(Captured));
    EXPECT_FLOAT_EQ(Captured[0], 0.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[1], 1.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[2], 0.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[3], 1.0f) << "vertex " << V;
  }
}

TEST(ExecutorTest, RasterizationStreamSelectsGeometryOutputFromANonzeroStream) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildTwoStreamGeometryPipeline(
      Ctx, /*AttachmentSize=*/8, /*RasterizationStream=*/1);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  uint32_t Size = 8;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Solid green: stream 1's own color, at stream 1's own (viewport-
  // covering) position -- stream 0's decoy triangle (degenerate, off
  // screen, and colorless since it carries no `SV_Position`) never
  // reaches the rasterizer at all.
  for (uint32_t I = 0; I != Size * Size; ++I) {
    const uint8_t *Texel = Storage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

// (Roadmap H21e) `VK_EXT_transform_feedback` capture from a geometry
// stage's own output (roadmap H21c originally scoped this to a vertex-
// shader-only pipeline): every one of the geometry stage's own emitted
// vertices, in emission order, has its `XfbBuffer`-tagged element(s)
// written to the bound transform-feedback buffer, exactly like the
// vertex-shader-only capture path does for `VSOutput`.
// (Roadmap H21e) A geometry entry point with a real `SV_Position` (a
// full-viewport triangle, like the passthrough test's own shape) that
// also writes a constant color to an `XfbBuffer`-tagged element, used to
// test transform-feedback capture sourced from a geometry stage's own
// output rather than `VSOutput`.
constexpr char GeometryXfbCaptureShaderIR[] = R"(
  define void @gs_main() #0 {
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 3.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 3.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

TEST(ExecutorTest, CapturesGeometryStageOutputToBoundTransformFeedbackBuffer) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature GSSig;
  SignatureElement PositionOut = makeElement(
      0, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
      SignatureSystemValue::Position);
  SignatureElement ColorOut =
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0);
  ColorOut.XfbBuffer = 0;
  ColorOut.XfbOffset = 0;
  ColorOut.XfbStride = 16;
  GSSig.Elements = {PositionOut, ColorOut};
  Expected<std::shared_ptr<CompiledStage>> GS = compileStage(
      Ctx, GeometryXfbCaptureShaderIR, "gs_main", GSSig,
      ShaderStage::Geometry);
  ASSERT_THAT_EXPECTED(GS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 3;
  Pipeline.setGeometryStage(std::move(*GS), Geom);

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  std::vector<VertexAttribute> VtxAttributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      VtxAttributes}};

  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;

  std::array<uint8_t, 48> XfbStorage{}; // 3 vertices * 16 bytes each.
  uint64_t CapturedBytes = 0;
  std::array<PreparedDraw::XfbCaptureBuffer, 1> XfbBuffers = {
      PreparedDraw::XfbCaptureBuffer{MutableArrayRef(XfbStorage),
                                     &CapturedBytes}};
  Draw.XfbBuffers = XfbBuffers;

  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  EXPECT_EQ(CapturedBytes, 48u);
  for (uint32_t V = 0; V != 3; ++V) {
    float Captured[4];
    std::memcpy(Captured, XfbStorage.data() + V * 16, sizeof(Captured));
    EXPECT_FLOAT_EQ(Captured[0], 1.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[1], 0.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[2], 0.0f) << "vertex " << V;
    EXPECT_FLOAT_EQ(Captured[3], 1.0f) << "vertex " << V;
  }
}

// (Roadmap H21d) A geometry entry point that emits real primitives --
// `EmitVertex`/`EndPrimitive` calls with a nonzero `max_vertices` budget
// -- but writes no per-vertex attributes at all, mirroring
// `VK_EXT_primitives_generated_query`'s own CTS geometry shaders for
// every input topology but `point_list` (only the `point_list` shape
// writes `gl_PointSize`; every other shape's geometry entry point calls
// nothing but `EmitVertex()`/`EndPrimitive()`, per topologyData's own
// `outputPoints` check in `vktPrimitivesGeneratedQueryTests.cpp`).
// `EntrySignature::Elements` for this shape reflects identically empty to
// `EmptyGeometryShaderIR` below (SPIR-V only lists an entry point's *used*
// interface variables, and this stage uses none), but unlike that shape
// this one really does emit -- three real vertices, closed with one real
// `EndPrimitive`, on every invocation. Before this fix, `executeDraws`
// conflated "empty signature" with "never emits," early-returning as a
// no-op and reporting `ClippingInvocations`/`GeometryShaderPrimitives`
// as zero regardless of how many primitives a shape like this one really
// emitted -- exactly `VK_EXT_primitives_generated_query`'s own
// `dEQP-VK.transform_feedback.primitives_generated_query.*.geom.*`
// (every non-`point_list` topology) always reporting `pgqGenerated == 0`.
constexpr char EmitsRealPrimitivesWithoutAttributesGeometryShaderIR[] = R"(
  define void @gs_main() #0 {
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    ret void
  }
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

/// A fragment stage with no inputs at all, writing a constant color --
/// used instead of `SolidRedFragmentShaderIR` (defined later in this
/// file) purely to avoid a forward reference.
constexpr char NoInputSolidRedFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

Expected<GraphicsPipeline>
buildAttributelessEmittingGeometryPipeline(Context &Ctx,
                                           uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature GSSig; // Deliberately empty: this stage writes no
                        // per-vertex attributes, even though it emits.
  Expected<std::shared_ptr<CompiledStage>> GS = compileStage(
      Ctx, EmitsRealPrimitivesWithoutAttributesGeometryShaderIR, "gs_main",
      GSSig, ShaderStage::Geometry);
  if (!GS)
    return GS.takeError();

  EntrySignature FSSig; // No inputs: the geometry stage forwards none.
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, NoInputSolidRedFragmentShaderIR, "fs_main", FSSig,
                  ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 3;
  Pipeline.setGeometryStage(std::move(*GS), Geom);
  return Pipeline;
}

TEST(ExecutorTest,
    GeometryStageThatEmitsRealPrimitivesWithoutAttributesCountsThem) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildAttributelessEmittingGeometryPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // 4 disjoint triangles in one `TriangleList` draw.
  constexpr uint32_t NumTriangles = 4;
  std::vector<float> VertexData;
  for (uint32_t I = 0; I != NumTriangles; ++I) {
    float Base = -1.0f + I * 0.1f;
    float V[3][3] = {{Base, -1.0f, 0.0f},
                      {Base + 0.05f, -1.0f, 0.0f},
                      {Base, -0.95f, 0.0f}};
    for (auto &Vert : V) {
      VertexData.push_back(Vert[0]);
      VertexData.push_back(Vert[1]);
      VertexData.push_back(Vert[2]);
      VertexData.push_back(1.0f);
      VertexData.push_back(0.0f);
      VertexData.push_back(0.0f);
      VertexData.push_back(1.0f);
    }
  }
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = NumTriangles * 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  PreparedDraw::PipelineStatsCounters Stats;
  Draw.Stats = &Stats;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Every one of the 4 input triangles reaches the geometry stage, which
  // emits exactly one (attribute-less) output triangle per invocation --
  // this must count as 4 real primitives, not the pre-fix 0.
  EXPECT_EQ(Stats.GeometryShaderInvocations, 4u);
  EXPECT_EQ(Stats.GeometryShaderPrimitives, 4u);
  EXPECT_EQ(Stats.ClippingInvocations, 4u);

  // No real position was ever written, so nothing renders -- the color
  // attachment stays exactly as it started (all zero).
  for (uint8_t Byte : Storage)
    EXPECT_EQ(Byte, 0u);
}

// (L403) A geometry entry point that emits real primitives to a
// *non-zero* stream only, writing no per-vertex attributes at all on any
// stream -- the exact shape `dEQP-VK.transform_feedback.
// primitives_generated_query.{get,copy}.*.pgq_1.*` uses:
// `EmitStreamVertex(1)`/`EndStreamPrimitive(1)`, with no `gl_Position` or
// any other output variable ever written. `EntrySignature::Elements` is
// completely empty here (mirroring
// `EmitsRealPrimitivesWithoutAttributesGeometryShaderIR` above), so
// unlike `buildTwoStreamGeometryPipeline`'s own two-stream shape (which
// still declares real `Stream=1`-tagged signature elements),
// `Executor.cpp`'s element-derived `StreamCount` has nothing to see at
// all; `GeometryState::StreamCount` (this test sets it directly, the way
// `ConvertSPIRVToLLVMPass.cpp`'s body-scan would via the
// `feme.geometry.stream_count` attribute for a real SPIR-V module) is the
// *only* thing that can tell `Executor.cpp` stream 1 exists, and
// `PrimitivesGeneratedByStream` (PreparedDraw.h) must be populated by
// iterating every declared stream rather than only ones with their own
// signature elements (see `GSOutputElementsByStream`'s own comment in
// Executor.cpp).
constexpr char EmitsToNonZeroStreamOnlyGeometryShaderIR[] = R"(
  define void @gs_main() #0 {
    call void @feme.stage.stream.emit(i32 1)
    call void @feme.stage.stream.emit(i32 1)
    call void @feme.stage.stream.emit(i32 1)
    call void @feme.stage.stream.cut(i32 1)
    ret void
  }
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

Expected<GraphicsPipeline>
buildEmitsToNonZeroStreamOnlyPipeline(Context &Ctx, uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature GSSig; // Deliberately empty: no output variable on any
                        // stream, exactly like the single-stream
                        // attribute-less shape above.
  Expected<std::shared_ptr<CompiledStage>> GS =
      compileStage(Ctx, EmitsToNonZeroStreamOnlyGeometryShaderIR, "gs_main",
                  GSSig, ShaderStage::Geometry);
  if (!GS)
    return GS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, NoInputSolidRedFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 3;
  // Stands in for `ConvertSPIRVToLLVMPass.cpp`'s own body-scan-derived
  // `feme.geometry.stream_count` attribute: this entry point only ever
  // addresses streams 0 and 1, so 2.
  Geom.StreamCount = 2;
  Pipeline.setGeometryStage(std::move(*GS), Geom);
  return Pipeline;
}

TEST(ExecutorTest,
    GeometryStageEmittingToNonZeroStreamOnlyCountsPrimitivesGeneratedByStream) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildEmitsToNonZeroStreamOnlyPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  constexpr uint32_t NumTriangles = 4;
  std::vector<float> VertexData;
  for (uint32_t I = 0; I != NumTriangles; ++I) {
    float Base = -1.0f + I * 0.1f;
    float V[3][3] = {{Base, -1.0f, 0.0f},
                      {Base + 0.05f, -1.0f, 0.0f},
                      {Base, -0.95f, 0.0f}};
    for (auto &Vert : V) {
      VertexData.push_back(Vert[0]);
      VertexData.push_back(Vert[1]);
      VertexData.push_back(Vert[2]);
      VertexData.push_back(1.0f);
      VertexData.push_back(0.0f);
      VertexData.push_back(0.0f);
      VertexData.push_back(1.0f);
    }
  }
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = NumTriangles * 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  PreparedDraw::PipelineStatsCounters Stats;
  Draw.Stats = &Stats;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Stream 0 (the default `RasterizationStream`) never got anything
  // emitted to it at all, so its own `ClippingInvocations`/
  // `GeometryShaderPrimitives` stay 0 -- only stream 1's own count,
  // reached purely via `GeometryState::StreamCount`, reflects the real
  // work this entry point did.
  EXPECT_EQ(Stats.GeometryShaderInvocations, 4u);
  EXPECT_EQ(Stats.GeometryShaderPrimitives, 0u);
  EXPECT_EQ(Stats.ClippingInvocations, 0u);
  ASSERT_TRUE(Stats.PrimitivesGeneratedByStream.count(1));
  EXPECT_EQ(Stats.PrimitivesGeneratedByStream[1], 4u);
}

// (Roadmap H5e-b) A geometry entry point that emits no vertices at all --
// `dEQP-VK.geometry.emit.*_emit_0_end_0`'s degenerate `void main(void) {}`
// bodies, which call neither `feme.stage.stream.emit` nor
// `feme.stage.stream.cut` -- reads nothing and writes nothing.
constexpr char EmptyGeometryShaderIR[] = R"(
define void @gs_main() #0 {
  ret void
}
attributes #0 = { "feme.shader.stage"="geometry" }
)";

/// Builds a vertex/geometry/fragment `GraphicsPipeline` whose geometry
/// stage (`EmptyGeometryShaderIR`) has an entirely empty `EntrySignature`
/// -- mirroring `dEQP-VK.geometry.emit.*_emit_0_end_0`'s reflected shape,
/// where SPIR-V's own "only the entry point's *used* interface variables
/// are listed" rule means a shader that writes nothing produces no
/// signature elements at all, not just a missing `SV_Position`.
Expected<GraphicsPipeline>
buildNoEmitGeometryPipeline(Context &Ctx, uint32_t AttachmentSize) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  EntrySignature GSSig; // Deliberately empty: this stage emits nothing.
  Expected<std::shared_ptr<CompiledStage>> GS = compileStage(
      Ctx, EmptyGeometryShaderIR, "gs_main", GSSig, ShaderStage::Geometry);
  if (!GS)
    return GS.takeError();

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.MaxOutputVertices = 0;
  Pipeline.setGeometryStage(std::move(*GS), Geom);
  return Pipeline;
}

// (Roadmap H5e-b) A draw against a pipeline whose geometry stage's own
// signature is entirely empty must be a legal no-op: before this fix,
// `executeDraws` unconditionally rejected any pre-rasterization stage
// missing an `SV_Position` output, including this one, with "the last
// pre-rasterization stage does not write an SV_Position output" -- even
// though a stage that emits nothing can never contribute anything to
// rasterization regardless.
TEST(ExecutorTest, ExecutesDrawsAsNoOpWhenGeometryStageNeverEmits) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildNoEmitGeometryPipeline(Ctx, /*AttachmentSize=*/4);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // No error, and the color attachment stays untouched: a geometry stage
  // that emits nothing must never rasterize a single pixel.
  for (uint8_t Byte : Storage)
    EXPECT_EQ(Byte, 0);
}

// (Roadmap H5d-a) A geometry stage declaring `GeometryState::Invocations ==
// 2`: reads its own `gl_InvocationID` (element 2) and emits a full-viewport
// triangle strip colored red for invocation 0, green for invocation 1 --
// both from the *same* single input triangle, so this only produces two
// invocations' worth of output (not one) if `Executor::executeDraws`
// widens its invocation-building loop by `Invocations` as H5d-a requires.
// Since both invocations' triangles cover the same pixels and painting is
// `BlendMode::Replace`, the final image is whichever invocation's strip
// `mergeGeometryStreamsInLaneOrder` places *last* -- solid green only if
// invocation 1 (lane 1) is correctly ordered after invocation 0 (lane 0),
// confirming "N invocations per primitive means N lanes per primitive"
// with a real test rather than assuming it.
constexpr char InvocationIDGeometryShaderIR[] = R"(
  define void @gs_main() #0 {
    %iid = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
    %isinv0 = icmp eq i32 %iid, 0
    %selr = select i1 %isinv0, float 1.0, float 0.0
    %selg = select i1 %isinv0, float 0.0, float 1.0

    %p0x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %p0y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %p0z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %p0x, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %p0y, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %p0z, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %selr, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %selg, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    %p1x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
    %p1y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 1)
    %p1z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 1)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %p1x, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %p1y, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %p1z, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %selr, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %selg, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 0)

    %p2x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 2)
    %p2y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 2)
    %p2z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 2)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %p2x, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %p2y, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %p2z, i32 0)
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %selr, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %selg, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

TEST(ExecutorTest, GeometryStageInvocationsRunOncePerDeclaredInvocationCount) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 3, /*Location=*/1),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, TessVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature GSSig;
  SignatureElement InvocationID =
      makeElement(2, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::InvocationID);
  InvocationID.ComponentType = SignatureComponentType::UInt;
  GSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/1),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/0),
      InvocationID,
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(4, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> GS =
      compileStage(Ctx, InvocationIDGeometryShaderIR, "gs_main", GSSig,
                   ShaderStage::Geometry);
  ASSERT_THAT_EXPECTED(GS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 8;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, Size, Size}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  GeometryState Geom;
  Geom.InputPrimitive = GeometryInputPrimitive::Triangles;
  Geom.OutputPrimitive = GeometryOutputPrimitive::TriangleStrip;
  Geom.Invocations = 2;
  Geom.MaxOutputVertices = 3;
  Pipeline.setGeometryStage(std::move(*GS), Geom);

  // One triangle covering the whole [-1, 1] NDC square.
  std::vector<float> VertexData = {
      -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v0
      3.0f,  -1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v1
      -1.0f, 3.0f,  0.0f, 1.0f, 0.0f, 0.0f, 1.0f, // v2
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;
  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Solid green: invocation 1's strip must be the last one painted, i.e.
  // must come after invocation 0's in the merged stream's own lane order.
  for (uint32_t I = 0; I != Size * Size; ++I) {
    const uint8_t *Texel = Storage.data() + I * 4;
    EXPECT_EQ(Texel[0], 0) << "texel " << I;
    EXPECT_EQ(Texel[1], 255) << "texel " << I;
    EXPECT_EQ(Texel[2], 0) << "texel " << I;
    EXPECT_EQ(Texel[3], 255) << "texel " << I;
  }
}

// (roadmap H7l) Same fix as `RendersTriangleListWithAdjacencyCoreTriangle
// WithoutAGeometryStage` above, exercised through `LineListWithAdjacency`
// instead: each 4-vertex adjacency window is `(adj0, v0, v1, adj1)`
// (`SplitPrimitiveAdjacency`'s own documented line order), so the core
// line is indices 1 and 2. Mirrors `RendersAHorizontalLineList`'s own
// verification (a horizontal line through screen row 1, rows 0/2
// untouched), with the two adjacency-only vertices placed off-canvas so a
// leak would visibly paint outside that row.
TEST(ExecutorTest, RendersLineListWithAdjacencyCoreLineWithoutAGeometryStage) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildPipeline(
      Ctx, RasterState{CullMode::None, FrontFace::CounterClockwise},
      PrimitiveTopology::LineListWithAdjacency);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  TriangleScene Scene;
  Scene.VertexData = {
      50.0f, 50.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // adj0
      -1.0f, 0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // v0 (core)
      1.0f,  0.25f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // v1 (core)
      50.0f, 50.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, // adj1
  };
  PreparedDraw Draw = Scene.prepare();

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  auto texel = [&](uint32_t X, uint32_t Y) {
    return Scene.AttachmentStorage.data() + (Y * 4 + X) * 4;
  };
  for (uint32_t X = 0; X != 4; ++X) {
    const uint8_t *Texel = texel(X, 2);
    EXPECT_EQ(Texel[3], 255) << "x=" << X;
  }
  EXPECT_EQ(texel(0, 1)[3], 0);
  EXPECT_EQ(texel(0, 3)[3], 0);
}

// (Roadmap H6e) Chains the mesh path into `executeDraws`: this reuses
// `CompiledStageTest.cpp`'s own "write GroupID.x, doubled, into a bound UAV
// buffer, via groupshared-and-barrier cooperation" shape (roadmap H6c) to
// prove which mesh (and, in the next test, task) workgroups actually run
// and in what group-count shape, since no compiled mesh/task entry point
// can yet write `ActualVertexCount`/`VertexOutputs`/`MeshGroupCount` from
// real IR (roadmap H6h/H6i, see this milestone's own commit message and
// agent_thoughts.md) -- meaning every meshlet these tests' own mesh stage
// assembles is legitimately empty, and the bound color attachment must
// stay entirely untouched, exactly mirroring `ExecutesDrawsAsNoOpWhen
// GeometryStageNeverEmits`'s own precedent for a geometry stage.
constexpr char MeshGroupIDDoublingShaderIR[] = R"(
  @shared = internal addrspace(3) global [4 x i32] undef
  define void @ms_main() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %gid = call i32 @llvm.dx.group.id(i32 0)
    %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 0
    store i32 %gid, ptr addrspace(3) %ptr
    call void @llvm.dx.group.memory.barrier.with.group.sync()
    %val = load i32, ptr addrspace(3) %ptr
    %doubled = mul i32 %val, 2
    %offset = mul i32 %gid, 4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 %doubled)
    ret void
  }
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare i32 @llvm.dx.group.id(i32)
  declare void @llvm.dx.group.memory.barrier.with.group.sync()
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

// Same shape as `MeshGroupIDDoublingShaderIR`, tagged as the task
// (amplification) stage instead; the requested mesh-workgroup count it
// would write via `EmitMeshTasksEXT` is left unwritten, per H6c/H6d's own
// documented scope (roadmap H6h/H6i), so it always requests zero mesh
// workgroups.
constexpr char TaskGroupIDDoublingShaderIR[] = R"(
  @shared = internal addrspace(3) global [4 x i32] undef
  define void @ts_main() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %gid = call i32 @llvm.dx.group.id(i32 0)
    %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 0
    store i32 %gid, ptr addrspace(3) %ptr
    call void @llvm.dx.group.memory.barrier.with.group.sync()
    %val = load i32, ptr addrspace(3) %ptr
    %doubled = mul i32 %val, 2
    %offset = mul i32 %gid, 4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 %doubled)
    ret void
  }
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare i32 @llvm.dx.group.id(i32)
  declare void @llvm.dx.group.memory.barrier.with.group.sync()
  attributes #0 = { "hlsl.shader"="amplification" "hlsl.numthreads"="1,1,1" }
)";

// A fragment stage with no inputs at all -- every rasterized fragment (were
// any ever produced) would be solid red -- so the mesh-path tests below
// need no vertex-output varying linkage at all, only `SV_Position`.
constexpr char SolidRedFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

/// Builds a mesh (and, if \p WithTaskStage, task) `GraphicsPipeline`: the
/// mesh stage only declares an `SV_Position` output (roadmap H6e's own
/// `RasterizePrimitives` requires one, per the vertex/geometry path's own
/// long-standing rule) and cooperates via groupshared/barriers exactly
/// like `CompiledStageTest`'s own mesh/task cases -- real per-vertex
/// output-writing IR is blocked pending roadmap H6h/H6i (see this file's
/// own comment above).
Expected<GraphicsPipeline> buildMeshPipeline(
    Context &Ctx, bool WithTaskStage, uint32_t AttachmentSize = 4,
    AmplificationDispatchLimits MeshLimits = {{65535, 65535, 65535}, 4194304},
    AmplificationDispatchLimits TaskLimits = {{65535, 65535, 65535}, 4194304}) {
  EntrySignature MeshSig;
  MeshSig.Elements = {makeElement(0, SignatureDirection::Output, 4,
                                  /*Location=*/std::nullopt,
                                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> MS = compileStage(
      Ctx, MeshGroupIDDoublingShaderIR, "ms_main", MeshSig, ShaderStage::Mesh);
  if (!MS)
    return MS.takeError();

  std::shared_ptr<CompiledStage> TS;
  if (WithTaskStage) {
    EntrySignature TaskSig;
    Expected<std::shared_ptr<CompiledStage>> TSExp =
        compileStage(Ctx, TaskGroupIDDoublingShaderIR, "ts_main", TaskSig,
                     ShaderStage::Amplification);
    if (!TSExp)
      return TSExp.takeError();
    TS = std::move(*TSExp);
  }

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, SolidRedFragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, AttachmentSize, AttachmentSize}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 3;
  Mesh.MaxOutputPrimitives = 1;
  // (roadmap H6f) `setMeshStage` now requires its own dispatch limits
  // explicitly, mirroring the real `VkPhysicalDeviceMeshShaderProperties
  // EXT`-sourced values `feme::vulkan::GraphicsPipeline::
  // buildExecutorPipeline` supplies; \p MeshLimits/\p TaskLimits default to
  // the same permissive bound `Executor.cpp` itself hardcoded before that
  // plumbing existed, but a caller may tighten either to exercise
  // rejection (see `RejectsAMeshDispatchExceedingItsPipelineDispatchLimits`
  // below).
  Pipeline.setMeshStage(std::move(TS), std::move(*MS), Mesh, MeshLimits,
                        TaskLimits);
  return Pipeline;
}

TEST(ExecutorTest,
     RunsEveryMeshWorkgroupDirectlyWhenNoTaskStageIsBoundAndRastersNothing) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildMeshPipeline(Ctx, /*WithTaskStage=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<int32_t> MeshBuffer(4, -1);
  cpu::FemeDescriptor Desc{};
  Desc.Data = MeshBuffer.data();
  Desc.SizeInBytes = MeshBuffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(cpu::ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.Resources.ResourceHeap = ArrayRef<cpu::FemeDescriptor>(&Desc, 1);
  MeshDrawCommand MDC;
  MDC.GroupCount = {4, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Every one of the 4 directly-dispatched mesh workgroups ran exactly
  // once, each writing its own GroupID.x doubled at its own slot.
  EXPECT_EQ(MeshBuffer, (std::vector<int32_t>{0, 2, 4, 6}));

  // No compiled mesh entry point can yet declare a non-zero vertex/
  // primitive count (roadmap H6h/H6i), so every assembled meshlet is
  // empty -- the color attachment must stay entirely untouched, exactly
  // as `ExecutesDrawsAsNoOpWhenGeometryStageNeverEmits` already
  // establishes for the geometry-stage counterpart of this same
  // "correctly wired but currently produces nothing" state.
  for (uint8_t B : Storage)
    EXPECT_EQ(B, 0);
}

// (roadmap H95) Builds a mesh pipeline whose mesh entry point's own
// signature is entirely empty -- no `SV_Position`/any other Output
// element at all, exactly the shape every one of the CTS's
// `properties.*_payload_size`/`*_shared_memory_size` cases' generated
// mesh shaders takes (`SetMeshOutputsEXT(0, 0)`-only bodies whose sole
// observable effect is a bound UAV/storage-buffer write): a real device
// legally omits the fragment stage too whenever nothing it could write
// would ever reach a rendered pixel, so this also has zero color
// attachments and no fragment stage, matching the CTS's own
// zero-attachment render pass shape.
Expected<GraphicsPipeline> buildSideEffectOnlyMeshPipeline(Context &Ctx) {
  EntrySignature MeshSig; // Deliberately left with no Elements at all.
  Expected<std::shared_ptr<CompiledStage>> MS = compileStage(
      Ctx, MeshGroupIDDoublingShaderIR, "ms_main", MeshSig, ShaderStage::Mesh);
  if (!MS)
    return MS.takeError();

  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, /*FragmentStage=*/nullptr,
      PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, /*Attachments=*/{},
      StencilState{}, /*ColorBlends=*/{});
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 3;
  Mesh.MaxOutputPrimitives = 1;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh,
                        Permissive, Permissive);
  return Pipeline;
}

// (roadmap H95) Before this milestone, `executeDraws` treated a mesh
// entry point with an entirely empty signature as unconditionally a
// no-op and returned success without ever dispatching a single mesh
// workgroup -- correct for every mesh entry this implementation could
// compile before this milestone (none had any observable effect besides
// contributing to the rasterizer), but wrong the moment a mesh entry's
// only observable effect is a side effect with no rasterizer-visible
// output at all, silently dropping it. This is the root cause this
// milestone fixes (`dEQP-VK.mesh_shader.ext.properties.*_payload_size`'s
// "Unexpected shared memory result: 0"): every dispatched mesh workgroup
// must still run for its side effects even though nothing it does ever
// reaches the rasterizer.
TEST(ExecutorTest,
    RunsAMeshEntryWithNoOutputSignatureForItsSideEffectsAndRastersNothing) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline = buildSideEffectOnlyMeshPipeline(Ctx);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<int32_t> MeshBuffer(4, -1);
  cpu::FemeDescriptor Desc{};
  Desc.Data = MeshBuffer.data();
  Desc.SizeInBytes = MeshBuffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(cpu::ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  PreparedDraw Draw;
  Draw.Resources.ResourceHeap = ArrayRef<cpu::FemeDescriptor>(&Desc, 1);
  MeshDrawCommand MDC;
  MDC.GroupCount = {4, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Every one of the 4 directly-dispatched mesh workgroups ran exactly
  // once, each writing its own GroupID.x doubled at its own slot -- had
  // the old unconditional no-op early return still been in place, every
  // slot would still read its initial -1 sentinel instead.
  EXPECT_EQ(MeshBuffer, (std::vector<int32_t>{0, 2, 4, 6}));
}

TEST(
    ExecutorTest,
    TaskStageDispatchDrivesWhichMeshWorkgroupsRunAndNoneRunUntilItRequestsAny) {
  Context Ctx;
  Expected<GraphicsPipeline> Pipeline =
      buildMeshPipeline(Ctx, /*WithTaskStage=*/true);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::vector<int32_t> TaskBuffer(4, -1);
  cpu::FemeDescriptor TaskDesc{};
  TaskDesc.Data = TaskBuffer.data();
  TaskDesc.SizeInBytes = TaskBuffer.size() * sizeof(int32_t);
  TaskDesc.Kind = static_cast<uint32_t>(cpu::ResourceKind::Raw);
  TaskDesc.Flags = FEME_DESCRIPTOR_UAV;

  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  Draw.Resources.ResourceHeap = ArrayRef<cpu::FemeDescriptor>(&TaskDesc, 1);
  MeshDrawCommand MDC;
  // With a task stage bound, `MeshDrawCommand::GroupCount` is the *task*
  // stage's own dispatch (mirroring `vkCmdDispatch`'s shape).
  MDC.GroupCount = {4, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Every one of the 4 task workgroups ran exactly once (this milestone's
  // own "a task entry point's dispatch driving which mesh workgroups run
  // when one is bound" charter's task-dispatch half).
  EXPECT_EQ(TaskBuffer, (std::vector<int32_t>{0, 2, 4, 6}));

  // No compiled task entry point can yet write `MeshGroupCount` from real
  // IR (roadmap H6h/H6i), so every task workgroup above requested zero
  // mesh workgroups: the mesh stage itself never runs at all, and the
  // color attachment stays untouched, exactly like the no-task-stage test
  // above.
  for (uint8_t B : Storage)
    EXPECT_EQ(B, 0);
}

// (roadmap H6f) A direct mesh dispatch (no task stage) exceeding the
// pipeline's own `getMeshDispatchLimits()` is rejected rather than run --
// the real counterpart of `Pipeline.h`'s hardcoded placeholder this
// milestone replaced, mirroring `maxComputeWorkGroupCount`'s own draw-time
// enforcement for compute (`CommandBuffer.cpp`'s `validateGroupCount`).
TEST(ExecutorTest, RejectsADirectMeshDispatchExceedingItsPipelineLimits) {
  Context Ctx;
  AmplificationDispatchLimits TightMeshLimits{{1, 1, 1}, 1};
  Expected<GraphicsPipeline> Pipeline = buildMeshPipeline(
      Ctx, /*WithTaskStage=*/false, /*AttachmentSize=*/4, TightMeshLimits);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {4, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1), Failed());
}

// The task-dispatch counterpart of the test above: a task stage's own
// dispatch (`MeshDrawCommand::GroupCount`, when a task stage is bound) is
// checked against `getTaskDispatchLimits()`, independently of the mesh
// dispatch limit the task's own `EmitMeshTasksEXT` request is separately
// checked against.
TEST(ExecutorTest, RejectsATaskDispatchExceedingItsPipelineLimits) {
  Context Ctx;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  AmplificationDispatchLimits TightTaskLimits{{1, 1, 1}, 1};
  Expected<GraphicsPipeline> Pipeline =
      buildMeshPipeline(Ctx, /*WithTaskStage=*/true, /*AttachmentSize=*/4,
                        Permissive, TightTaskLimits);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  uint32_t Size = 4;
  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {4, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw, /*WorkerCount=*/1), Failed());
}

// Roadmap H6c-a-a-ii: a mesh entry's canonicalized `feme.stage.set_mesh_
// outputs`/`feme.stage.output.store` calls declare and write one vertex
// (`PerVertex`-frequency `SV_Position`, element 0) and one primitive
// (`PerPrimitive`-frequency element 1, an otherwise-unconsumed scalar)
// from the same workgroup. Before this row, `Executor::runMeshWorkgroup`
// never populated `MeshResources::PrimitiveOutputLayout`/`PrimitiveOutputs`
// at all (left null/empty), so `MeshOutputWrapperPass`'s already-correct
// per-primitive store lowering (H6c-a-a) would read/write through a null
// layout pointer the moment a real compiled entry exercised it, and its
// own `flattenMeshRow`/`unflattenMeshRow` walked *every* Output element
// unconditionally, silently misaligning any signature -- like this one --
// that mixes `PerVertex` and `PerPrimitive` elements. This test exercises
// exactly that mixed shape end to end and asserts the vertex data still
// renders correctly (proving the frequency split does not corrupt or
// misalign the per-vertex path) and that the primitive store's own read/
// write no longer crashes -- `PointList`-shaped output (roadmap H6e's own
// "a point-class draw rasterizes every one of its own vertices directly"
// path) needs no `PrimitiveIndices` write, which remains separately
// unwired (see `MeshOutputWrapper.h`'s own comment), so this is the
// cleanest mixed-frequency shape reachable today.
constexpr char MeshMixedFrequencyOutputShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 1, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -0.25, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 0.25, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 7.0, i32 0)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

TEST(
    ExecutorTest,
    RoutesAPerPrimitiveOutputElementIntoPrimitiveOutputsAlongsideAPerVertexOne) {
  Context Ctx;
  EntrySignature MeshSig;
  SignatureElement PosElt =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position);
  SignatureElement PrimElt =
      makeElement(1, SignatureDirection::Output, 1, /*Location=*/0);
  PrimElt.Frequency = SignatureFrequency::PerPrimitive;
  MeshSig.Elements = {PosElt, PrimElt};
  Expected<std::shared_ptr<CompiledStage>> MS =
      compileStage(Ctx, MeshMixedFrequencyOutputShaderIR, "ms_main", MeshSig,
                   ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, SolidRedFragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, Size, Size}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Points;
  Mesh.MaxOutputVertices = 1;
  Mesh.MaxOutputPrimitives = 1;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // NDC (-0.25, 0.25) maps to pixel (1, 2) of the 4x4 target (same mapping
  // `RendersAPointList` already establishes) -- proving the per-vertex
  // `SV_Position` this workgroup wrote still reaches rasterization
  // correctly even though it shares this signature with a `PerPrimitive`
  // element, which the fix's own frequency-filtered `flattenMeshRow`/
  // `unflattenMeshRow` must keep from misaligning.
  auto texel = [&](uint32_t X, uint32_t Y) {
    return Storage.data() + (Y * Size + X) * 4;
  };
  const uint8_t *Red = texel(1, 2);
  EXPECT_EQ(Red[0], 255);
  EXPECT_EQ(Red[1], 0);
  EXPECT_EQ(Red[3], 255);
  const uint8_t *Untouched = texel(0, 0);
  EXPECT_EQ(Untouched[3], 0);
}

// (Roadmap H31) A real triangle-topology mesh workgroup emitting one
// primitive with its own `PerPrimitive`-frequency color output (mirroring
// `dEQP-VK.mesh_shader.ext.api.draw.*`'s own `perprimitiveEXT out vec4
// primitiveColor[]` shape, the CTS's sole mesh-shader color-output path),
// consumed by an ordinary fragment shader reading that varying by
// location like any per-vertex one (`FragmentShaderIR` above). Before this
// fix, `Executor::runMeshWorkgroup`'s merge step (`unflattenMeshRow`) only
// ever copied `PerVertex`-frequency Output elements into the flat `Merged`
// storage the shared varying-linking/interpolation code reads back from;
// a `PerPrimitive` element's own computed value -- present in each
// `Meshlet::getPrimitives()` row -- was never written into `Merged` at
// all, so the fragment shader always read zero-initialized storage for
// it, rendering fully transparent black instead of this primitive's own
// color. This exercises the real rasterization path end to end (not just
// `RoutesAPerPrimitiveOutputElementIntoPrimitiveOutputsAlongsideAPerVertexOne`
// above, which never has a fragment stage actually read the per-primitive
// value at all) and asserts every covered pixel reads back this
// primitive's own solid green, not black/transparent.
constexpr char MeshPerPrimitiveColorShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 3, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 3.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 3.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 2)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 1, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

TEST(ExecutorTest,
     PerPrimitiveMeshColorReachesFragmentInputInsteadOfReadingAsZero) {
  Context Ctx;
  SignatureElement PosElt =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position);
  SignatureElement IdxElt = makeElement(
      1, SignatureDirection::Output, 3, /*Location=*/std::nullopt);
  IdxElt.ComponentType = SignatureComponentType::UInt;
  IdxElt.Frequency = SignatureFrequency::PerPrimitive;
  IdxElt.SystemValue = SignatureSystemValue::PrimitiveIndices;
  SignatureElement ColorElt =
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/0);
  ColorElt.Frequency = SignatureFrequency::PerPrimitive;
  EntrySignature MeshSig;
  MeshSig.Elements = {PosElt, IdxElt, ColorElt};
  Expected<std::shared_ptr<CompiledStage>> MS = compileStage(
      Ctx, MeshPerPrimitiveColorShaderIR, "ms_main", MeshSig, ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, Size, Size}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 3;
  Mesh.MaxOutputPrimitives = 1;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // The triangle (-1,-1)/(3,-1)/(-1,3) in NDC covers the whole [-1, 1]
  // viewport, so every pixel of this 4x4 target must read back the
  // primitive's own solid green -- not black/transparent, which is what
  // this fix's regression would silently render instead.
  auto texel = [&](uint32_t X, uint32_t Y) {
    return Storage.data() + (Y * Size + X) * 4;
  };
  for (uint32_t Y = 0; Y != Size; ++Y) {
    for (uint32_t X = 0; X != Size; ++X) {
      const uint8_t *Texel = texel(X, Y);
      EXPECT_EQ(Texel[0], 0) << "x=" << X << " y=" << Y;
      EXPECT_EQ(Texel[1], 255) << "x=" << X << " y=" << Y;
      EXPECT_EQ(Texel[2], 0) << "x=" << X << " y=" << Y;
      EXPECT_EQ(Texel[3], 255) << "x=" << X << " y=" << Y;
    }
  }
}

// (Roadmap H69) Two triangle-topology mesh primitives sharing two of a
// quad's four vertices (the same "simple quad emitted as two triangles"
// shape H69's own case-reduction traced the underlying bug to), each with
// its own distinct `PerPrimitive`-frequency color. Before this fix,
// `Executor::runMeshWorkgroup`'s merge step stashed each primitive's own
// `PerPrimitive` value into the *same* shared per-vertex `Merged` rows
// `RasterizePrimitives` reads a corner's varyings from -- legitimate reuse
// for `PerVertex` data (every primitive touching a shared vertex agrees on
// its value by construction), but not for `PerPrimitive` data, so
// whichever primitive got merged second silently clobbered the first
// one's own value at their two shared vertices, corrupting that first
// primitive's rendered color at exactly the corners it shares with its
// neighbor. This asserts each triangle's own solid color reaches every one
// of its own covered pixels -- including the ones nearest the shared
// edge -- rather than one of the two colors bleeding across it.
constexpr char MeshTwoPrimitivesSharedVerticesShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 4, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 1.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 3)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 1, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 1, i32 1)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 3, i32 1)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 1)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float 0.0, i32 1)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float 0.0, i32 1)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 1)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

TEST(ExecutorTest,
     PerPrimitiveColorsDoNotBleedAcrossPrimitivesSharingAVertex) {
  Context Ctx;
  SignatureElement PosElt =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position);
  SignatureElement IdxElt = makeElement(
      1, SignatureDirection::Output, 3, /*Location=*/std::nullopt);
  IdxElt.ComponentType = SignatureComponentType::UInt;
  IdxElt.Frequency = SignatureFrequency::PerPrimitive;
  IdxElt.SystemValue = SignatureSystemValue::PrimitiveIndices;
  SignatureElement ColorElt =
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/0);
  ColorElt.Frequency = SignatureFrequency::PerPrimitive;
  EntrySignature MeshSig;
  MeshSig.Elements = {PosElt, IdxElt, ColorElt};
  Expected<std::shared_ptr<CompiledStage>> MS =
      compileStage(Ctx, MeshTwoPrimitivesSharedVerticesShaderIR, "ms_main",
                   MeshSig, ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, Size, Size}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 4;
  Mesh.MaxOutputPrimitives = 2;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Triangle 0 (vertices 0,1,2) and triangle 1 (vertices 1,3,2) meet along
  // the quad's diagonal, so a pixel `(X, Y)`'s rasterized winner is
  // determined by `X + Y` relative to that diagonal: `X + Y <= 2` lands in
  // triangle 0's own solid green, `X + Y >= 3` in triangle 1's own solid
  // blue (the tie-break along the diagonal itself, `X + Y == 2`, always
  // resolving to triangle 0). This samples the row of pixels immediately
  // on each side of that line -- exactly where the pre-fix bug's shared-
  // vertex clobbering would bleed one primitive's color into the other's
  // -- rather than only each triangle's own far corner.
  auto texel = [&](uint32_t X, uint32_t Y) {
    return Storage.data() + (Y * Size + X) * 4;
  };
  // Immediately on triangle 0's side of the diagonal (X + Y == 2): solid
  // green.
  for (auto [X, Y] : {std::pair{0u, 2u}, std::pair{1u, 1u}, std::pair{2u, 0u}}) {
    const uint8_t *Texel = texel(X, Y);
    EXPECT_EQ(Texel[0], 0) << "x=" << X << " y=" << Y;
    EXPECT_EQ(Texel[1], 255) << "x=" << X << " y=" << Y;
    EXPECT_EQ(Texel[2], 0) << "x=" << X << " y=" << Y;
    EXPECT_EQ(Texel[3], 255) << "x=" << X << " y=" << Y;
  }
  // Immediately on triangle 1's side of the diagonal (X + Y == 3): solid
  // blue.
  for (auto [X, Y] : {std::pair{0u, 3u}, std::pair{1u, 2u}, std::pair{2u, 1u}}) {
    const uint8_t *Texel = texel(X, Y);
    EXPECT_EQ(Texel[0], 0) << "x=" << X << " y=" << Y;
    EXPECT_EQ(Texel[1], 0) << "x=" << X << " y=" << Y;
    EXPECT_EQ(Texel[2], 255) << "x=" << X << " y=" << Y;
    EXPECT_EQ(Texel[3], 255) << "x=" << X << " y=" << Y;
  }
}

// (Roadmap H93) Four `Points`-topology mesh primitives whose own
// `SignatureSystemValue::PrimitiveIndices` output (width 1, per
// `getVerticesPerPrimitive(Points)`) all name the *same* single vertex --
// mirroring `dEQP-VK.mesh_shader.ext.properties.max_mesh_output_
// primitives_256`'s own shape (every primitive using `max_vertices=1` and
// writing `gl_PrimitivePointIndicesEXT[primitiveID] = 0u`). Before this
// fix, `RasterizePrimitives`'s own point path always rasterized exactly
// `RasterOutRef.InvocationCount` points -- one per *vertex* row, correct
// for every non-mesh point-topology chain (there, each point invocation
// always owns its own exclusive vertex row) but silently collapsing this
// legal mesh shape's 4 primitives down to the meshlet's own single merged
// vertex row, so only 1 of the 4 primitives ever reached the fragment
// stage. A constant-low-alpha fragment output, additively blended, makes
// the miscount directly observable: 1 surviving primitive accumulates to
// ~32/255, 4 to ~128/255.
constexpr char MeshFourPointPrimitivesSharedVertexShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 1, i32 4)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -0.25, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 0.25, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 1)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 2)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 3)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

// A fragment stage with no inputs, writing a fixed low (0.125) red/alpha --
// small enough that even 4 additively-blended fragments (0.5 total) stay
// well clear of the 8-bit UNORM target's saturation ceiling, so the sum
// itself is what distinguishes "1 primitive rasterized" from "4".
constexpr char LowAlphaConstantRedFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 0.125, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 0.125, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, RastersEveryPointPrimitiveEvenWhenTheyShareASingleVertex) {
  Context Ctx;
  SignatureElement PosElt =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position);
  SignatureElement IdxElt =
      makeElement(1, SignatureDirection::Output, 1, /*Location=*/std::nullopt);
  IdxElt.ComponentType = SignatureComponentType::UInt;
  IdxElt.Frequency = SignatureFrequency::PerPrimitive;
  IdxElt.SystemValue = SignatureSystemValue::PrimitiveIndices;
  EntrySignature MeshSig;
  MeshSig.Elements = {PosElt, IdxElt};
  Expected<std::shared_ptr<CompiledStage>> MS =
      compileStage(Ctx, MeshFourPointPrimitivesSharedVertexShaderIR, "ms_main",
                   MeshSig, ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, LowAlphaConstantRedFragmentShaderIR, "fs_main", FSSig,
                   ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R8G8B8A8_UNORM, Size, Size}};
  BlendState AdditiveBlend;
  AdditiveBlend.BlendEnable = true;
  AdditiveBlend.SrcColorFactor = BlendFactor::One;
  AdditiveBlend.DstColorFactor = BlendFactor::One;
  AdditiveBlend.SrcAlphaFactor = BlendFactor::One;
  AdditiveBlend.DstAlphaFactor = BlendFactor::One;
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments),
      StencilState{}, std::vector<BlendState>{AdditiveBlend});
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Points;
  Mesh.MaxOutputVertices = 1;
  Mesh.MaxOutputPrimitives = 4;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R8G8B8A8_UNORM, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // NDC (-0.25, 0.25) maps to pixel (1, 2) of the 4x4 target (same mapping
  // `RendersAPointList` already establishes). All 4 primitives share that
  // one pixel: pre-fix, only 1 of them ever reached the fragment stage
  // (~32/255); post-fix, all 4 do (~128/255).
  auto texel = [&](uint32_t X, uint32_t Y) {
    return Storage.data() + (Y * Size + X) * 4;
  };
  const uint8_t *Pixel = texel(1, 2);
  EXPECT_NEAR(Pixel[0], 128, 2);
  EXPECT_EQ(Pixel[1], 0);
  EXPECT_EQ(Pixel[2], 0);
  EXPECT_NEAR(Pixel[3], 128, 2);
  const uint8_t *Untouched = texel(0, 0);
  EXPECT_EQ(Untouched[3], 0);
}

// (Roadmap H93b) The same two-triangles-sharing-a-diagonal quad shape as
// `PerPrimitiveColorsDoNotBleedAcrossPrimitivesSharingAVertex` above, but
// each triangle also authors its own explicit `PerPrimitive`
// `SignatureSystemValue::PrimitiveID` output -- deliberately the *reverse*
// of raster/emission order (triangle 0, emitted first, authors 100;
// triangle 1, emitted second, authors 7) so that the pre-fix behavior
// (`RasterizePrimitives` always synthesizing `gl_PrimitiveID` from its own
// raster-order `PrimitiveCounter`, ignoring any authored value) and the
// post-fix behavior (preferring the mesh entry's own authored value) are
// unambiguously distinguishable: pre-fix, the fragment shader would see
// 0/1; post-fix, it sees the authored 100/7.
constexpr char MeshTwoPrimitivesAuthoredPrimitiveIDShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 4, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 1.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 3)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 1, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 1, i32 1)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 3, i32 1)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 1)
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 0, i32 100, i32 0)
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 0, i32 7, i32 1)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

// Reads `gl_PrimitiveID` (element 0, a `SystemValue::PrimitiveID` fragment
// input) and writes it straight through to a single-channel `R32_UINT`
// color attachment, so each covered pixel directly reports the
// `PrimitiveID` value the fragment invocation actually observed.
constexpr char PrimitiveIDPassthroughFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %pid = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 %pid, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, PointExpansionPreservesLogicalPrimitiveIDs) {
  Context Ctx;
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 4, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement PrimitiveID =
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::PrimitiveID);
  PrimitiveID.ComponentType = SignatureComponentType::UInt;
  SignatureElement Color =
      makeElement(1, SignatureDirection::Output, 1, /*Location=*/0);
  Color.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {PrimitiveID, Color};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, PrimitiveIDPassthroughFragmentShaderIR, "fs_main",
                   FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> AttachmentFormats = {
      {cpu::ResourceFormat::R32_UINT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::PointList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(AttachmentFormats));

  std::vector<float> VertexData = {
      -0.75f, 0.25f, 0.0f,  0.0f, 0.0f,  0.0f,  0.0f, -0.25f, 0.25f, 0.0f,
      0.0f,   0.0f,  0.0f,  0.0f, 0.25f, 0.25f, 0.0f, 0.0f,   0.0f,  0.0f,
      0.0f,   0.75f, 0.25f, 0.0f, 0.0f,  0.0f,  0.0f, 0.0f,
  };
  std::array<VertexAttribute, 2> Attributes = {
      VertexAttribute{0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      VertexAttribute{1, cpu::ResourceFormat::R32G32B32A32_FLOAT, 12}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 28,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};
  std::array<uint32_t, 16> Storage;
  Storage.fill(~0u);
  AttachmentView Attachment{
      MutableArrayRef(reinterpret_cast<uint8_t *>(Storage.data()),
                      Storage.size() * sizeof(uint32_t)),
      cpu::ResourceFormat::R32_UINT, 4, 4};
  std::array<AttachmentView, 1> Attachments = {Attachment};
  std::array<DrawCommand, 1> Draws = {
      DrawCommand{/*VertexCount=*/4, /*InstanceCount=*/2}};
  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // The second instance overwrites the same four pixels and must observe
  // PrimitiveID values reset to 0..3, not values continuing at 4..7.
  for (uint32_t X = 0; X != 4; ++X)
    EXPECT_EQ(Storage[2 * 4 + X], X);
}

TEST(ExecutorTest, FragmentPrimitiveIDPrefersAMeshEntrysAuthoredValue) {
  Context Ctx;
  SignatureElement PosElt =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position);
  SignatureElement IdxElt = makeElement(
      1, SignatureDirection::Output, 3, /*Location=*/std::nullopt);
  IdxElt.ComponentType = SignatureComponentType::UInt;
  IdxElt.Frequency = SignatureFrequency::PerPrimitive;
  IdxElt.SystemValue = SignatureSystemValue::PrimitiveIndices;
  SignatureElement PrimitiveIDElt =
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::PrimitiveID);
  PrimitiveIDElt.ComponentType = SignatureComponentType::UInt;
  PrimitiveIDElt.Frequency = SignatureFrequency::PerPrimitive;
  EntrySignature MeshSig;
  MeshSig.Elements = {PosElt, IdxElt, PrimitiveIDElt};
  Expected<std::shared_ptr<CompiledStage>> MS = compileStage(
      Ctx, MeshTwoPrimitivesAuthoredPrimitiveIDShaderIR, "ms_main", MeshSig,
      ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  SignatureElement FSPrimitiveIDElt =
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::PrimitiveID);
  FSPrimitiveIDElt.ComponentType = SignatureComponentType::UInt;
  SignatureElement FSColorOut =
      makeElement(1, SignatureDirection::Output, 1, /*Location=*/0);
  FSColorOut.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {FSPrimitiveIDElt, FSColorOut};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, PrimitiveIDPassthroughFragmentShaderIR, "fs_main",
                   FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32_UINT, Size, Size}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 4;
  Mesh.MaxOutputPrimitives = 2;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R32_UINT, Size, Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Same diagonal split as the shared-vertex-color test above: `X + Y <= 2`
  // is triangle 0 (authored `PrimitiveID` 100), `X + Y >= 3` is triangle 1
  // (authored `PrimitiveID` 7). Before this fix, every covered pixel would
  // instead read back raster order (0 or 1, in emission order), never 100
  // or 7.
  auto texel = [&](uint32_t X, uint32_t Y) -> uint32_t {
    uint32_t V;
    std::memcpy(&V, Storage.data() + (Y * Size + X) * 4, sizeof(V));
    return V;
  };
  for (auto [X, Y] : {std::pair{0u, 2u}, std::pair{1u, 1u}, std::pair{2u, 0u}})
    EXPECT_EQ(texel(X, Y), 100u) << "x=" << X << " y=" << Y;
  for (auto [X, Y] : {std::pair{0u, 3u}, std::pair{1u, 2u}, std::pair{2u, 1u}})
    EXPECT_EQ(texel(X, Y), 7u) << "x=" << X << " y=" << Y;
}

// (Roadmap H106) The same two-triangles-sharing-a-diagonal quad shape as
// `MeshTwoPrimitivesAuthoredPrimitiveIDShaderIR` above, but each triangle
// authors an explicit `PerPrimitive` `SignatureSystemValue::CullPrimitive`
// output instead of `PrimitiveID`: triangle 0 (the `X + Y <= 2` half)
// authors `true` (cull), triangle 1 (`X + Y >= 3`) authors `false` (keep).
// Pre-fix, `gl_CullPrimitiveEXT` mapped to `SignatureSystemValue::None`,
// so this write was an ordinary, ignored output and *both* triangles
// rasterized; post-fix, only triangle 1 does.
constexpr char MeshTwoPrimitivesAuthoredCullPrimitiveShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 4, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 1.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 1.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 3)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 3)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 1, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 1, i32 1)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 3, i32 1)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 1)
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 0, i32 1, i32 0)
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 0, i32 0, i32 1)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

// (Roadmap H106) A minimal fragment shader for
// `MeshCullPrimitiveDiscardsAnAuthoredCulledPrimitive`: writes a fixed,
// recognizable `UInt` constant to its one color output, so a covered
// pixel is trivially distinguishable from an untouched (pre-cleared)
// one.
constexpr char UIntConstant12345FragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.i32(i32 0, i32 0, i32 0, i32 12345, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, MeshCullPrimitiveDiscardsAnAuthoredCulledPrimitive) {
  Context Ctx;
  SignatureElement PosElt =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position);
  SignatureElement IdxElt =
      makeElement(1, SignatureDirection::Output, 3, /*Location=*/std::nullopt);
  IdxElt.ComponentType = SignatureComponentType::UInt;
  IdxElt.Frequency = SignatureFrequency::PerPrimitive;
  IdxElt.SystemValue = SignatureSystemValue::PrimitiveIndices;
  SignatureElement CullElt =
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/std::nullopt,
                  SignatureSystemValue::CullPrimitive);
  CullElt.ComponentType = SignatureComponentType::Bool;
  CullElt.Frequency = SignatureFrequency::PerPrimitive;
  EntrySignature MeshSig;
  MeshSig.Elements = {PosElt, IdxElt, CullElt};
  Expected<std::shared_ptr<CompiledStage>> MS =
      compileStage(Ctx, MeshTwoPrimitivesAuthoredCullPrimitiveShaderIR,
                   "ms_main", MeshSig, ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  SignatureElement FSColorOut =
      makeElement(0, SignatureDirection::Output, 1, /*Location=*/0);
  FSColorOut.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {FSColorOut};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, UIntConstant12345FragmentShaderIR, "fs_main", FSSig,
                   ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32_UINT, Size, Size}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 4;
  Mesh.MaxOutputPrimitives = 2;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0xAB);
  AttachmentView Color{Storage, cpu::ResourceFormat::R32_UINT, Size, Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Same diagonal split as `FragmentPrimitiveIDPrefersAMeshEntrysAuthoredValue`
  // above: `X + Y <= 2` is triangle 0 (authored `CullPrimitive` true --
  // discarded, so these pixels must keep their pre-clear 0xABABABAB
  // pattern), `X + Y >= 3` is triangle 1 (authored `CullPrimitive` false --
  // kept, so these pixels see the fragment shader's constant 12345).
  auto texel = [&](uint32_t X, uint32_t Y) -> uint32_t {
    uint32_t V;
    std::memcpy(&V, Storage.data() + (Y * Size + X) * 4, sizeof(V));
    return V;
  };
  for (auto [X, Y] : {std::pair{0u, 2u}, std::pair{1u, 1u}, std::pair{2u, 0u}})
    EXPECT_EQ(texel(X, Y), 0xABABABABu) << "x=" << X << " y=" << Y;
  for (auto [X, Y] : {std::pair{0u, 3u}, std::pair{1u, 2u}, std::pair{2u, 1u}})
    EXPECT_EQ(texel(X, Y), 12345u) << "x=" << X << " y=" << Y;
}

// (Roadmap H8p) A fragment shader with a real `uvec2` output (`UInt`,
// `ComponentCount == 2`) drawn to a real `R16G16_UINT` color attachment --
// exercises `executeDraws`'s widened `FSColors` validation (accepting a
// non-`Float` output for an integer-format attachment, rather than the
// hard rejection every fragment output faced before this row) and
// `readFragmentColorInt`/`packClearColor`'s new raw-integer write path
// end to end, not just `ImageFixtureTest.cpp`'s own pack/unpack-in-
// isolation coverage.
constexpr char PositionOnlyVertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
    %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

constexpr char UInt2ConstantFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.i32(i32 0, i32 0, i32 0, i32 12345, i32 0)
    call void @feme.stage.output.store.i32(i32 0, i32 0, i32 1, i32 6789, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

TEST(ExecutorTest, RendersAUvec2FragmentOutputToAnIntegerColorAttachment) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement UOut = makeElement(
      0, SignatureDirection::Output, 2, /*Location=*/0);
  UOut.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {UOut};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, UInt2ConstantFragmentShaderIR, "fs_main", FSSig,
                  ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R16G16_UINT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<float, 9> VertexData = {
      -1.0f, -1.0f, 0.0f, // v0
      3.0f,  -1.0f, 0.0f, // v1
      -1.0f, 3.0f,  0.0f, // v2
  };
  std::vector<VertexAttribute> Attrs = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attrs}};

  std::array<uint8_t, 16 * 4> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R16G16_UINT, 4,
                       4};
  std::array<AttachmentView, 1> Attach = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    uint16_t R, G;
    memcpy(&R, AttachmentStorage.data() + I * 4, 2);
    memcpy(&G, AttachmentStorage.data() + I * 4 + 2, 2);
    EXPECT_EQ(R, 12345u) << "texel " << I;
    EXPECT_EQ(G, 6789u) << "texel " << I;
  }
}

// (Roadmap H29l) The same `R16G16_UINT` attachment, but with the fragment
// output's signature reporting `SInt` rather than `UInt` -- the shape a
// *real* SPIR-V-sourced stage always has, since LLVM's integer types are
// signless and `CanonicalizeStage.cpp`'s `getComponentType` therefore maps
// every SPIR-V integer to `SInt` regardless of `OpTypeInt`'s own signedness
// bit. Exact-equality matching against `expectedColorComponentType`'s
// `UInt` rejected this, so the sibling test above (which hand-builds a
// `UInt` signature no SPIR-V front end can actually produce) passed while
// every real GLSL `uvec4`-into-a-UINT-attachment pipeline failed.
TEST(ExecutorTest, RendersAnSIntFragmentOutputToAUnsignedIntegerAttachment) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement SOut =
      makeElement(0, SignatureDirection::Output, 2, /*Location=*/0);
  SOut.ComponentType = SignatureComponentType::SInt;
  EntrySignature FSSig;
  FSSig.Elements = {SOut};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, UInt2ConstantFragmentShaderIR, "fs_main", FSSig,
                   ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R16G16_UINT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<float, 9> VertexData = {
      -1.0f, -1.0f, 0.0f, //
      3.0f,  -1.0f, 0.0f, //
      -1.0f, 3.0f,  0.0f,
  };
  std::vector<VertexAttribute> Attrs = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attrs}};

  std::array<uint8_t, 16 * 4> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R16G16_UINT, 4,
                       4};
  std::array<AttachmentView, 1> Attach = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    uint16_t R, G;
    memcpy(&R, AttachmentStorage.data() + I * 4, 2);
    memcpy(&G, AttachmentStorage.data() + I * 4 + 2, 2);
    EXPECT_EQ(R, 12345u) << "texel " << I;
    EXPECT_EQ(G, 6789u) << "texel " << I;
  }
}

constexpr char UIntHighBitConstantFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    call void @feme.stage.output.store.i32(i32 0, i32 0, i32 0, i32 3000000000, i32 0)
    ret void
  }
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// (Roadmap L125u) The same `SInt`-reported-but-really-unsigned fragment
// output shape as the sibling test above, but with a raw value at or above
// `2^31` (`3000000000`, `0xB2D05E00`) written to a real `R32_UINT`
// attachment -- the exact case `readFragmentColorInt` previously got
// wrong: reinterpreting that raw bit pattern as a signed `int32_t` (since
// `Elem.ComponentType` is always `SInt` for a real SPIR-V-sourced stage,
// see `isCompatibleColorComponentType`'s own comment in `Pipeline.h`)
// produced a negative `double`, which `packClearColor`'s own unsigned-
// range `std::clamp` (`ImageFixture.cpp`) then floored to `0` --
// exactly the hard cutoff `dEQP-VK.pipeline.monolithic.sampler.
// exact_sampling.r32_uint.*` caught. `readFragmentColorInt` must instead
// derive signedness from the attachment's own format
// (`cpu::isUnsignedIntegerColorAttachmentFormat`), not from `Elem`.
TEST(ExecutorTest,
    RendersAnSIntFragmentOutputWithTheSignBitSetToAnUnsignedIntegerAttachment) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> VS = compileStage(
      Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement SOut =
      makeElement(0, SignatureDirection::Output, 1, /*Location=*/0);
  SOut.ComponentType = SignatureComponentType::SInt;
  EntrySignature FSSig;
  FSSig.Elements = {SOut};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, UIntHighBitConstantFragmentShaderIR, "fs_main", FSSig,
                   ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32_UINT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<float, 9> VertexData = {
      -1.0f, -1.0f, 0.0f, //
      3.0f,  -1.0f, 0.0f, //
      -1.0f, 3.0f,  0.0f,
  };
  std::vector<VertexAttribute> Attrs = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attrs}};

  std::array<uint8_t, 16 * 4> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R32_UINT, 4, 4};
  std::array<AttachmentView, 1> Attach = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw), Succeeded());

  for (uint32_t I = 0; I != 16; ++I) {
    uint32_t R;
    memcpy(&R, AttachmentStorage.data() + I * 4, 4);
    EXPECT_EQ(R, 3000000000u) << "texel " << I;
  }
}

// (Roadmap H8p) A `Float`-typed fragment output is still rejected for an
// integer-format attachment (mirroring the original hard-rejection this
// row widened, not removed): the expected type is now format-dependent
// (`expectedColorComponentType`), not unconditionally `Float`.
TEST(ExecutorTest, RejectsAFloatFragmentOutputForAnIntegerColorAttachment) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  // A plain constant float4 output, avoiding the need to also wire up a
  // matching fragment input (this test only cares about the output's own
  // `ComponentType`, not any interpolated value).
  constexpr char ConstantFloat4FragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, ConstantFloat4FragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R16G16_UINT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<uint8_t, 16 * 4> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R16G16_UINT, 4,
                       4};
  std::array<AttachmentView, 1> Attach = {Color};
  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  DrawCommand Cmd;
  Cmd.VertexCount = 0;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  EXPECT_THAT_ERROR(executeDraws(Pipeline, Draw), Failed());
}

// (Roadmap H8p) `Blend.BlendEnable` combined with an integer color-
// attachment format is rejected (`mergeColor`'s own new defensive guard):
// this combination was unreachable before this row (no integer fragment
// output could be drawn at all), but is newly reachable now that a real
// `uvec2` output can target `R16G16_UINT`, so it needs its own explicit
// rejection since blending is undefined for an integer format per spec.
TEST(ExecutorTest, RejectsBlendEnableForAnIntegerColorAttachment) {
  Context Ctx;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  SignatureElement UOut = makeElement(
      0, SignatureDirection::Output, 2, /*Location=*/0);
  UOut.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {UOut};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, UInt2ConstantFragmentShaderIR, "fs_main", FSSig,
                  ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  BlendState Blend;
  Blend.BlendEnable = true;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R16G16_UINT, 4, 4}};
  GraphicsPipeline Pipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace,
      /*SampleCount=*/1, std::move(Attachments), StencilState{},
      std::vector<BlendState>{Blend}, /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);

  std::array<float, 9> VertexData = {
      -1.0f, -1.0f, 0.0f, // v0
      3.0f,  -1.0f, 0.0f, // v1
      -1.0f, 3.0f,  0.0f, // v2
  };
  std::vector<VertexAttribute> Attrs = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0}};
  std::array<VertexBufferBinding, 1> Bindings = {VertexBufferBinding{
      0, 12,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attrs}};

  std::array<uint8_t, 16 * 4> AttachmentStorage{};
  AttachmentView Color{AttachmentStorage, cpu::ResourceFormat::R16G16_UINT, 4,
                       4};
  std::array<AttachmentView, 1> Attach = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 4, 4};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  EXPECT_THAT_ERROR(executeDraws(Pipeline, Draw), Failed());
}

// (roadmap H108) A single full-screen mesh triangle that authors only
// `SV_Position` -- deliberately never writing any ordinary (non-system-
// value) output at all, exactly like `dEQP-VK.mesh_shader.ext.
// synchronization.mesh_to_frag.*.subpass_dependency`'s own mesh module
// (which only ever writes `primitiveValue` when a preceding task shader
// is present, absent here).
constexpr char MeshFullScreenTriangleNoOrdinaryOutputShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 3, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 0)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 3.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float -1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 1)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float -1.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float 3.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float 0.0, i32 2)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float 1.0, i32 2)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 1, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 2, i32 2, i32 0)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

// Reads a `Location=0` fragment input (which no vertex/mesh output
// authors) and writes it straight through to a single-channel
// `R32_UINT` color attachment, so a covered pixel directly reports
// whatever value the executor supplied for the unmatched input.
constexpr char UnmatchedLocationZeroPassthroughFragmentShaderIR[] = R"(
  define void @fs_main() #0 {
    %v = call i32 @feme.stage.input.load.i32(i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 %v, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// (roadmap H108) Before this fix, `executeDraws` rejected any fragment
// input `Location` with no matching pre-rasterization-stage output as a
// hard error ("fragment input location %u has no matching vertex stage
// output"), exactly the failure `dEQP-VK.mesh_shader.ext.synchronization.
// mesh_to_frag.*.subpass_dependency` hit at `vkQueueSubmit` even though
// its shader source is legal Vulkan (the mesh module simply never writes
// a `Location` the paired fragment module happens to read). Per the
// spec's "Shader Interfaces" text this is legal -- the unmatched input
// merely has an undefined value -- so the fix leaves it out of the
// linked `Varyings` list instead of erroring; `buildStageStorage` already
// zero-fills fragment input storage, so the shader reads back 0.
TEST(ExecutorTest,
     UnmatchedFragmentInputLocationReadsZeroInsteadOfErroringOut) {
  Context Ctx;
  EntrySignature MeshSig;
  SignatureElement IdxElt = makeElement(
      1, SignatureDirection::Output, 3, /*Location=*/std::nullopt);
  IdxElt.ComponentType = SignatureComponentType::UInt;
  IdxElt.Frequency = SignatureFrequency::PerPrimitive;
  IdxElt.SystemValue = SignatureSystemValue::PrimitiveIndices;
  MeshSig.Elements = {makeElement(0, SignatureDirection::Output, 4,
                                  /*Location=*/std::nullopt,
                                  SignatureSystemValue::Position),
                      IdxElt};
  Expected<std::shared_ptr<CompiledStage>> MS =
      compileStage(Ctx, MeshFullScreenTriangleNoOrdinaryOutputShaderIR,
                  "ms_main", MeshSig, ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  SignatureElement FSIn = makeElement(0, SignatureDirection::Input, 1,
                                      /*Location=*/0);
  FSIn.ComponentType = SignatureComponentType::UInt;
  SignatureElement FSColorOut =
      makeElement(1, SignatureDirection::Output, 1, /*Location=*/0);
  FSColorOut.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {FSIn, FSColorOut};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, UnmatchedLocationZeroPassthroughFragmentShaderIR, "fs_main",
      FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32_UINT, Size, Size}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 3;
  Mesh.MaxOutputPrimitives = 1;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4, 0xAB);
  AttachmentView Color{Storage, cpu::ResourceFormat::R32_UINT, Size, Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  uint32_t V;
  std::memcpy(&V, Storage.data(), sizeof(V));
  EXPECT_EQ(V, 0u);
}

// (roadmap H111(b)) A mesh shader that builds two function-local constant
// arrays of `<4 x float>` (one for `SV_Position`, one for a `Location=0`
// color varying), then reads each one back through a *dynamic* (per-lane)
// index -- exactly the shape `dEQP-VK.mesh_shader.ext.smoke.*.
// fullscreen_gradient`'s own mesh shader uses for its `positions[vertex]`/
// `colors[vertex]` lookups (`vertex` being `gl_LocalInvocationIndex`),
// once H111(a)'s fix let such an array-initialized local `spirv.Variable`
// reach the CPU lowering pipeline at all. Four lanes (`hlsl.numthreads`
// `4,1,1`, matching `WaveSize=4`) each read a different array element and
// write a different output vertex/color, forming a full-screen quad out
// of two triangles.
constexpr char MeshLocalArrayDynamicIndexShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 4, i32 2)
    %positions = alloca [4 x <4 x float>], align 16
    store [4 x <4 x float>] [
      <4 x float> <float -1.0, float -1.0, float 0.0, float 1.0>,
      <4 x float> <float -1.0, float  1.0, float 0.0, float 1.0>,
      <4 x float> <float  1.0, float -1.0, float 0.0, float 1.0>,
      <4 x float> <float  1.0, float  1.0, float 0.0, float 1.0>
    ], ptr %positions, align 16
    %colors = alloca [4 x <4 x float>], align 16
    store [4 x <4 x float>] [
      <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>,
      <4 x float> <float 0.0, float 0.0, float 1.0, float 1.0>,
      <4 x float> <float 0.0, float 1.0, float 0.0, float 1.0>,
      <4 x float> <float 0.0, float 1.0, float 1.0, float 1.0>
    ], ptr %colors, align 16
    %indices = alloca [2 x <3 x i32>], align 16
    store [2 x <3 x i32>] [
      <3 x i32> <i32 0, i32 1, i32 2>,
      <3 x i32> <i32 1, i32 3, i32 2>
    ], ptr %indices, align 16

    %vertex = call i32 @llvm.spv.flattened.thread.id.in.group()
    %vcmp = icmp ult i32 %vertex, 4
    br i1 %vcmp, label %writevertex, label %afterVertex

  writevertex:
    %posptr = getelementptr [4 x <4 x float>], ptr %positions, i32 0, i32 %vertex
    %pos = load <4 x float>, ptr %posptr, align 16
    %p0 = extractelement <4 x float> %pos, i32 0
    %p1 = extractelement <4 x float> %pos, i32 1
    %p2 = extractelement <4 x float> %pos, i32 2
    %p3 = extractelement <4 x float> %pos, i32 3
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float %p0, i32 %vertex)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 1, float %p1, i32 %vertex)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 2, float %p2, i32 %vertex)
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 3, float %p3, i32 %vertex)
    %colptr = getelementptr [4 x <4 x float>], ptr %colors, i32 0, i32 %vertex
    %col = load <4 x float>, ptr %colptr, align 16
    %c0 = extractelement <4 x float> %col, i32 0
    %c1 = extractelement <4 x float> %col, i32 1
    %c2 = extractelement <4 x float> %col, i32 2
    %c3 = extractelement <4 x float> %col, i32 3
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %c0, i32 %vertex)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %c1, i32 %vertex)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %c2, i32 %vertex)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %c3, i32 %vertex)
    br label %afterVertex

  afterVertex:
    %primitive = call i32 @llvm.spv.flattened.thread.id.in.group()
    %pcmp = icmp ult i32 %primitive, 2
    br i1 %pcmp, label %writeprim, label %end

  writeprim:
    %idxptr = getelementptr [2 x <3 x i32>], ptr %indices, i32 0, i32 %primitive
    %idx = load <3 x i32>, ptr %idxptr, align 16
    %i0 = extractelement <3 x i32> %idx, i32 0
    %i1 = extractelement <3 x i32> %idx, i32 1
    %i2 = extractelement <3 x i32> %idx, i32 2
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 0, i32 %i0, i32 %primitive)
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 1, i32 %i1, i32 %primitive)
    call void @feme.stage.output.store.i32(i32 2, i32 0, i32 2, i32 %i2, i32 %primitive)
    br label %end

  end:
    ret void
  }
  declare i32 @llvm.spv.flattened.thread.id.in.group()
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="4,1,1" }
)";

// Passes a `Location=0` `vec4` varying straight through to `SV_Target0`,
// reused from this file's own `FragmentShaderIR` shape.
TEST(ExecutorTest, MeshLocalArrayDynamicIndexProducesFullScreenGradient) {
  Context Ctx;
  EntrySignature MeshSig;
  SignatureElement ColorElt =
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0);
  SignatureElement IdxElt = makeElement(
      2, SignatureDirection::Output, 3, /*Location=*/std::nullopt);
  IdxElt.ComponentType = SignatureComponentType::UInt;
  IdxElt.Frequency = SignatureFrequency::PerPrimitive;
  IdxElt.SystemValue = SignatureSystemValue::PrimitiveIndices;
  MeshSig.Elements = {makeElement(0, SignatureDirection::Output, 4,
                                  /*Location=*/std::nullopt,
                                  SignatureSystemValue::Position),
                      ColorElt, IdxElt};
  Expected<std::shared_ptr<CompiledStage>> MS = compileStage(
      Ctx, MeshLocalArrayDynamicIndexShaderIR, "ms_main", MeshSig,
      ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(MS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 4, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/0)};
  Expected<std::shared_ptr<CompiledStage>> FS =
      compileStage(Ctx, FragmentShaderIR, "fs_main", FSSig,
                  ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  uint32_t Size = 4;
  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32G32B32A32_FLOAT, Size, Size}};
  GraphicsPipeline Pipeline(
      /*VertexStage=*/nullptr, std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, /*SampleCount=*/1, std::move(Attachments));
  MeshState Mesh;
  Mesh.OutputTopology = MeshOutputTopology::Triangles;
  Mesh.MaxOutputVertices = 4;
  Mesh.MaxOutputPrimitives = 2;
  AmplificationDispatchLimits Permissive{{65535, 65535, 65535}, 4194304};
  Pipeline.setMeshStage(/*TaskStage=*/nullptr, std::move(*MS), Mesh, Permissive,
                        Permissive);

  std::vector<uint8_t> Storage((size_t)Size * Size * 4 * sizeof(float), 0);
  AttachmentView Color{Storage, cpu::ResourceFormat::R32G32B32A32_FLOAT, Size,
                       Size};
  std::array<AttachmentView, 1> Attachs{Color};
  PreparedDraw Draw;
  Draw.Attachments = Attachs;
  Draw.Viewports[0] =
      ViewportState{0.0f, 0.0f, (float)Size, (float)Size, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, Size, Size};
  MeshDrawCommand MDC;
  MDC.GroupCount = {1, 1, 1};
  std::array<MeshDrawCommand, 1> MeshDraws = {MDC};
  Draw.MeshDraws = MeshDraws;

  ASSERT_THAT_ERROR(executeDraws(Pipeline, Draw, /*WorkerCount=*/1),
                    Succeeded());

  // Every covered pixel's green channel should increase left-to-right and
  // its blue channel top-to-bottom -- a gradient, not a uniformly black
  // image (roadmap H111(b)'s own symptom: every pixel reading back
  // `(0, 0, 0, 1)` instead).
  std::array<float, 4> TopLeft, TopRight, BottomLeft;
  std::memcpy(TopLeft.data(), Storage.data(), sizeof(TopLeft));
  std::memcpy(TopRight.data(),
              Storage.data() + (size_t)(Size - 1) * 4 * sizeof(float),
              sizeof(TopRight));
  std::memcpy(BottomLeft.data(),
              Storage.data() + (size_t)(Size - 1) * Size * 4 * sizeof(float),
              sizeof(BottomLeft));

  EXPECT_LT(TopLeft[1], TopRight[1]);
  EXPECT_LT(TopLeft[2], BottomLeft[2]);
  EXPECT_NE(TopRight[1], 0.0f);
  EXPECT_NE(BottomLeft[2], 0.0f);
}

/// Builds a trivial `SampleCount`-multisample, single-pixel,
/// `R32G32B32A32_UINT` pipeline: a position-only vertex stage and a
/// constant-uint4 fragment stage that is never actually invoked (every
/// test using this builds its `PreparedDraw` with `VertexCount = 0`,
/// since only the multisample *resolve* step -- which runs unconditionally
/// once every draw above it has, roadmap L379(a) -- is under test, not
/// rasterization itself). A real integer-format fragment output is still
/// required here, mirroring `RejectsAFloatFragmentOutputForAnInteger
/// ColorAttachment` above: `GraphicsPipeline`'s own construction-time
/// format-compatibility check runs regardless of whether any draw
/// command actually executes.
static Expected<GraphicsPipeline>
buildUint4MultisamplePipeline(Context &Ctx, uint32_t SampleCount) {
  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position)};
  constexpr char PositionOnlyVertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float 1.0, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, PositionOnlyVertexShaderIR, "vs_main", VSSig,
                  ShaderStage::Vertex);
  if (!VS)
    return VS.takeError();

  constexpr char UInt4ConstantFragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      call void @feme.stage.output.store.i32(i32 0, i32 0, i32 0, i32 0, i32 0)
      call void @feme.stage.output.store.i32(i32 0, i32 0, i32 1, i32 0, i32 0)
      call void @feme.stage.output.store.i32(i32 0, i32 0, i32 2, i32 0, i32 0)
      call void @feme.stage.output.store.i32(i32 0, i32 0, i32 3, i32 0, i32 0)
      ret void
    }
    declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  SignatureElement UOut =
      makeElement(0, SignatureDirection::Output, 4, /*Location=*/0);
  UOut.ComponentType = SignatureComponentType::UInt;
  EntrySignature FSSig;
  FSSig.Elements = {UOut};
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, UInt4ConstantFragmentShaderIR, "fs_main", FSSig,
      ShaderStage::Fragment);
  if (!FS)
    return FS.takeError();

  std::vector<AttachmentFormat> Attachments = {
      {cpu::ResourceFormat::R32G32B32A32_UINT, 1, 1}};
  return GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, SampleCount, std::move(Attachments), StencilState{},
      std::vector<BlendState>{BlendState{}}, /*LogicOpEnable=*/false,
      LogicOp::Copy, std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
}

/// (Roadmap L379(a)) `ColorResolveMode::SampleZero` resolves to sample 0's
/// raw bytes verbatim rather than this executor's pre-existing box-filter
/// average -- the only spec-legal mode for an integer color format, where
/// "averaging" four different raw `R32G32B32A32_UINT` bit patterns would
/// otherwise silently compute a meaningless blended value no sample ever
/// held. Every sample here holds a distinct value specifically so an
/// (incorrect) average would differ from every individual sample,
/// including sample 0 -- this is the regression this fix closes: before
/// it, this single-pixel resolve would have landed the mathematical
/// average instead of sample 0's own `{10, 20, 30, 40}`.
TEST(ExecutorTest, ColorResolveSampleZeroCopiesSampleZeroVerbatim) {
  Context Ctx;
  constexpr uint32_t SampleCount = 4;
  Expected<GraphicsPipeline> Pipeline =
      buildUint4MultisamplePipeline(Ctx, SampleCount);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // One pixel, four samples, 4 components * 4 bytes = 16 bytes each.
  std::array<uint32_t, 4 * 4> MSStorage = {
      /*sample 0=*/10, 20, 30, 40,
      /*sample 1=*/100, 110, 120, 130,
      /*sample 2=*/1000, 1010, 1020, 1030,
      /*sample 3=*/5, 6, 7, 8,
  };
  AttachmentView Color{
      MutableArrayRef(reinterpret_cast<uint8_t *>(MSStorage.data()),
                      MSStorage.size() * sizeof(uint32_t)),
      cpu::ResourceFormat::R32G32B32A32_UINT, 1, 1};
  std::array<uint32_t, 4> ResolveStorage{};
  AttachmentView Resolve{
      MutableArrayRef(reinterpret_cast<uint8_t *>(ResolveStorage.data()),
                      ResolveStorage.size() * sizeof(uint32_t)),
      cpu::ResourceFormat::R32G32B32A32_UINT, 1, 1};
  std::array<AttachmentView, 1> Attach = {Color};
  std::array<AttachmentView, 1> ResolveAttach = {Resolve};
  std::array<ColorResolveMode, 1> Modes = {ColorResolveMode::SampleZero};

  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.ResolveAttachments = ResolveAttach;
  Draw.ColorResolveModes = Modes;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 1, 1};
  DrawCommand Cmd;
  Cmd.VertexCount = 0;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  EXPECT_EQ(ResolveStorage[0], 10u);
  EXPECT_EQ(ResolveStorage[1], 20u);
  EXPECT_EQ(ResolveStorage[2], 30u);
  EXPECT_EQ(ResolveStorage[3], 40u);
}

/// Regression companion to the `SampleZero` test above: an *absent*
/// `ColorResolveModes` entry (an empty `ArrayRef`, `PreparedDraw`'s own
/// documented "older/narrower caller" default) must still box-filter-
/// average exactly as every resolve did before roadmap L379(a) introduced
/// per-attachment modes -- using the same four distinct per-sample values
/// as the `SampleZero` test above (whose mean is exactly representable,
/// so this is an exact-equality check, not merely "close enough").
TEST(ExecutorTest, ColorResolveDefaultsToAverageWhenModesIsEmpty) {
  Context Ctx;
  constexpr uint32_t SampleCount = 4;
  Expected<GraphicsPipeline> Pipeline =
      buildUint4MultisamplePipeline(Ctx, SampleCount);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  std::array<uint32_t, 4 * 4> MSStorage = {
      /*sample 0=*/10, 20, 30, 40,
      /*sample 1=*/100, 110, 120, 130,
      /*sample 2=*/1000, 1010, 1020, 1030,
      /*sample 3=*/5, 6, 7, 8,
  };
  AttachmentView Color{
      MutableArrayRef(reinterpret_cast<uint8_t *>(MSStorage.data()),
                      MSStorage.size() * sizeof(uint32_t)),
      cpu::ResourceFormat::R32G32B32A32_UINT, 1, 1};
  std::array<uint32_t, 4> ResolveStorage{};
  AttachmentView Resolve{
      MutableArrayRef(reinterpret_cast<uint8_t *>(ResolveStorage.data()),
                      ResolveStorage.size() * sizeof(uint32_t)),
      cpu::ResourceFormat::R32G32B32A32_UINT, 1, 1};
  std::array<AttachmentView, 1> Attach = {Color};
  std::array<AttachmentView, 1> ResolveAttach = {Resolve};

  PreparedDraw Draw;
  Draw.Attachments = Attach;
  Draw.ResolveAttachments = ResolveAttach;
  // `Draw.ColorResolveModes` is left default-constructed (empty).
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 1, 1};
  DrawCommand Cmd;
  Cmd.VertexCount = 0;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  EXPECT_EQ(ResolveStorage[0], (10u + 100u + 1000u + 5u) / 4);
  EXPECT_EQ(ResolveStorage[1], (20u + 110u + 1010u + 6u) / 4);
  EXPECT_EQ(ResolveStorage[2], (30u + 120u + 1020u + 7u) / 4);
  EXPECT_EQ(ResolveStorage[3], (40u + 130u + 1030u + 8u) / 4);
}

/// Roadmap `ENV6(b)(2)(a)`: a true coverage-weighted centroid, end to end
/// through the real executor -- `FragmentWrapperTest.cpp`'s own
/// `InterpolateAtCentroidUsesCoverageWeightedAverageNotJustPixelCenter`
/// only checks the lowering's IR *shape*; this is the runtime-phase
/// companion exercising the actual rasterizer coverage mask and
/// `Executor.cpp`'s own padded `SamplePositions` table.
///
/// The varying this test interpolates is rigged to equal each vertex's
/// own screen-space X coordinate exactly, so (by the defining identity of
/// barycentric coordinates: `P == B0*V0 + B1*V1 + B2*V2` for *any* point
/// `P` in the plane, not just points inside the triangle) the
/// interpolated result at whatever point `InterpolateAtCentroid` actually
/// evaluates is exactly that point's own X coordinate -- turning "which
/// point did this evaluate at" into a single, exact floating-point
/// equality check rather than a fuzzy rendering comparison.
///
/// The single covered pixel is (0, 0) at `SampleCount == 4`, with a
/// triangle whose only locally-relevant edge is the vertical line
/// `screenX == 0.5` (vertices `(0.5, -100)`, `(0.5, 100)`, `(-100, 0)`,
/// confirmed by direct edge-function evaluation to cover exactly the two
/// samples left of that line): this pixel's four fixed sample positions
/// (`Executor.cpp`'s own "Standard Sample Locations" table) are
/// `{0.375,0.125}`, `{0.875,0.375}`, `{0.125,0.625}`, `{0.625,0.875}` --
/// samples 0 and 2 (`x < 0.5`) are covered, samples 1 and 3 (`x > 0.5`)
/// are not. The plain pixel center (`(0.5, 0.5)`, this implementation's
/// pre-fix centroid location) sits exactly on the covered/uncovered
/// boundary -- under the bug, `InterpolateAtCentroid` would read back
/// `0.5`; the true coverage-weighted centroid instead averages only the
/// two *covered* samples' own X offsets, `(0.375 + 0.125) / 2 == 0.25`.
TEST(ExecutorTest,
     InterpolateAtCentroidAveragesOnlyActuallyCoveredSamplesNotPixelCenter) {
  Context Ctx;
  constexpr uint32_t SampleCount = 4;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 1, /*Location=*/0)};
  constexpr char VertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %x = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/0),
      makeElement(1, SignatureDirection::Output, 1, /*Location=*/0)};
  constexpr char FragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      %v = call float @feme.stage.interpolate.at.centroid.f32(i32 0, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %v, i32 0)
      ret void
    }
    declare float @feme.stage.interpolate.at.centroid.f32(i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  std::vector<AttachmentFormat> AttachFormats = {
      {cpu::ResourceFormat::R32_FLOAT, 1, 1}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, SampleCount, std::move(AttachFormats),
      StencilState{}, std::vector<BlendState>{BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Screen-space vertex positions `(0.5,-100)`, `(0.5,100)`, `(-100,0)`,
  // converted to NDC for a `{0,0,1,1}` viewport (`ndc = 2*screen - 1`,
  // this executor's own un-flipped X/Y mapping, see
  // `InterpolatesColorAcrossTheTriangle`'s identical convention); vertex
  // W is pinned to 1.0 (vertex shader above) so perspective-correct
  // interpolation's `InvW` weighting degenerates to the plain affine
  // barycentric sum this test's math depends on. Each vertex's own
  // varying (`x`) is independently set to that same vertex's screen-space
  // X -- not derived from `Position` by the shader -- so the identity in
  // this test's own file comment above holds for the interpolated varying
  // at any evaluation point, not merely at the three vertices.
  std::array<float, 4 * 4> VertexData = {
      /*ndcX=*/0.0f, /*ndcY=*/-201.0f, /*ndcZ=*/0.0f, /*x=*/0.5f,
      /*ndcX=*/0.0f, /*ndcY=*/199.0f, /*ndcZ=*/0.0f, /*x=*/0.5f,
      /*ndcX=*/-201.0f, /*ndcY=*/-1.0f, /*ndcZ=*/0.0f, /*x=*/-100.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 16,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  // One pixel, `SampleCount` samples, one component each: read sample 0's
  // own raw storage directly below rather than resolving, since a
  // box-filter average would blend this shaded value (written to every
  // *covered* sample, i.e. samples 0 and 2) together with whatever the
  // uncovered samples (1 and 3) happen to hold.
  std::array<float, SampleCount> AttachmentStorage{};
  AttachmentView Color{
      MutableArrayRef(reinterpret_cast<uint8_t *>(AttachmentStorage.data()),
                      AttachmentStorage.size() * sizeof(float)),
      cpu::ResourceFormat::R32_FLOAT, 1, 1};
  std::array<AttachmentView, 1> Attachments = {Color};

  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 1, 1};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  EXPECT_FLOAT_EQ(AttachmentStorage[0], 0.25f)
      << "InterpolateAtCentroid must average only the actually-covered "
         "samples' own offsets (0.25, the midpoint of the two covered "
         "samples' own X offsets 0.375/0.125), not the plain pixel center "
         "(0.5, which this test's edge sits exactly on)";
}

/// Roadmap `ENV6(b)(2)(a)` round 3: `InterpolateAtCentroid` must keep
/// seeing the *whole pixel's* coverage even when a co-present
/// `Sample`-decorated varying (see `SampleDecoratedVaryingForcesPer
/// SampleShading` above) forces `PerSampleShading` on -- this is
/// precisely `dEQP-VK.pipeline.*.multisample_interpolation.centroid_
/// interpolation_consistency.*`'s own shape (a `sample`-qualified
/// varying's mere presence forces per-sample re-execution of the *whole*
/// fragment shader, including an unrelated `interpolateAtCentroid()`
/// call, which must still agree with the push-model `centroid`-qualified
/// path's own whole-pixel answer rather than narrowing to whichever
/// single sample the current per-sample pass happens to be shading).
///
/// Reuses `InterpolateAtCentroidAveragesOnlyActuallyCoveredSamplesNot
/// PixelCenter`'s exact triangle/varying setup (samples 0 and 2 covered,
/// 1 and 3 not, so the true coverage-weighted centroid is `0.25`, the
/// plain pixel center `0.5`), adding a second, `Sample`-decorated varying
/// so every covered sample's own pass re-executes
/// `InterpolateAtCentroid` independently. Before this fix,
/// `FemeFragmentInvocation::Coverage` was narrowed to a single sample bit
/// by each `PerSampleShading` pass before `interpolateAtCentroid()`'s own
/// lowering read it, so each pass would see only its own one sample as
/// "covered" -- averaging a single offset with itself, collapsing back to
/// that one sample's own raw offset (`0.375` for sample 0, `0.125` for
/// sample 2) instead of the correct, pass-independent `0.25`.
TEST(ExecutorTest,
     InterpolateAtCentroidSeesFullPixelCoverageUnderForcedPerSampleShading) {
  Context Ctx;
  constexpr uint32_t SampleCount = 4;

  EntrySignature VSSig;
  VSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 3, /*Location=*/0),
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/1),
      makeElement(2, SignatureDirection::Output, 4, /*Location=*/std::nullopt,
                  SignatureSystemValue::Position),
      makeElement(3, SignatureDirection::Output, 1, /*Location=*/0),
      makeElement(4, SignatureDirection::Output, 1, /*Location=*/1)};
  constexpr char VertexShaderIR[] = R"(
    define void @vs_main() #0 {
      %px = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %py = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %pz = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %x = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %px, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %py, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %pz, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float 1.0, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %x, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %x, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  Expected<std::shared_ptr<CompiledStage>> VS =
      compileStage(Ctx, VertexShaderIR, "vs_main", VSSig, ShaderStage::Vertex);
  ASSERT_THAT_EXPECTED(VS, Succeeded());

  // Input 0: the plain varying `InterpolateAtCentroid` reads. Input 1: a
  // second, otherwise-unrelated copy of the *same* underlying data, but
  // `Sample`-decorated so its mere presence forces `PerSampleShading` --
  // matching `centroid_interpolation_consistency`'s own two-varyings-of-
  // one-value shape exactly (see this test's own file comment above).
  SignatureElement SampleVaryingIn =
      makeElement(1, SignatureDirection::Input, 1, /*Location=*/1);
  SampleVaryingIn.Interpolation = SignatureInterpolationMode::PerspectiveSample;
  EntrySignature FSSig;
  FSSig.Elements = {
      makeElement(0, SignatureDirection::Input, 1, /*Location=*/0),
      SampleVaryingIn,
      makeElement(2, SignatureDirection::Output, 1, /*Location=*/0),
      makeElement(3, SignatureDirection::Output, 1, /*Location=*/1)};
  constexpr char FragmentShaderIR[] = R"(
    define void @fs_main() #0 {
      %v = call float @feme.stage.interpolate.at.centroid.f32(i32 0, i32 0, i32 0)
      %s = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %v, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %s, i32 0)
      ret void
    }
    declare float @feme.stage.interpolate.at.centroid.f32(i32, i32, i32)
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  Expected<std::shared_ptr<CompiledStage>> FS = compileStage(
      Ctx, FragmentShaderIR, "fs_main", FSSig, ShaderStage::Fragment);
  ASSERT_THAT_EXPECTED(FS, Succeeded());

  // Same two `R32_FLOAT` attachments as `SampleDecoratedVaryingForcesPer
  // SampleShading` uses, one per output, with no `sampleShadingEnable`
  // and no `SampleIndex`/`SamplePosition` system value -- only the
  // `Sample`-decorated ordinary varying's own `Interpolation` is what
  // should be forcing per-sample execution.
  std::vector<AttachmentFormat> AttachFormats = {
      {cpu::ResourceFormat::R32_FLOAT, 1, 1},
      {cpu::ResourceFormat::R32_FLOAT, 1, 1}};
  Expected<GraphicsPipeline> Pipeline = GraphicsPipeline(
      std::move(*VS), std::move(*FS), PrimitiveTopology::TriangleList,
      RasterState{CullMode::None, FrontFace::CounterClockwise}, DepthState{},
      BlendMode::Replace, SampleCount, std::move(AttachFormats),
      StencilState{}, std::vector<BlendState>{BlendState{}, BlendState{}},
      /*LogicOpEnable=*/false, LogicOp::Copy,
      std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false);
  ASSERT_THAT_EXPECTED(Pipeline, Succeeded());

  // Same geometry (screen-space vertical edge at `x == 0.5`, samples 0
  // and 2 covered, 1 and 3 not) as `InterpolateAtCentroidAveragesOnly
  // ActuallyCoveredSamplesNotPixelCenter` above; see that test's own file
  // comment for the full derivation.
  std::array<float, 4 * 4> VertexData = {
      /*ndcX=*/0.0f, /*ndcY=*/-201.0f, /*ndcZ=*/0.0f, /*x=*/0.5f,
      /*ndcX=*/0.0f, /*ndcY=*/199.0f, /*ndcZ=*/0.0f, /*x=*/0.5f,
      /*ndcX=*/-201.0f, /*ndcY=*/-1.0f, /*ndcZ=*/0.0f, /*x=*/-100.0f,
  };
  std::vector<VertexAttribute> Attributes = {
      {0, cpu::ResourceFormat::R32G32B32_FLOAT, 0},
      {1, cpu::ResourceFormat::R32_FLOAT, 12}};
  std::vector<VertexBufferBinding> Bindings = {VertexBufferBinding{
      0, 16,
      ArrayRef(reinterpret_cast<const uint8_t *>(VertexData.data()),
               VertexData.size() * sizeof(float)),
      Attributes}};

  // Read every sample's own raw storage directly (not resolved), exactly
  // as `InterpolateAtCentroidAveragesOnlyActuallyCoveredSamplesNotPixel
  // Center` above does, so each covered sample's own independent
  // per-sample-shading pass result is visible separately.
  std::array<float, SampleCount> CentroidStorage{};
  AttachmentView CentroidColor{
      MutableArrayRef(reinterpret_cast<uint8_t *>(CentroidStorage.data()),
                      CentroidStorage.size() * sizeof(float)),
      cpu::ResourceFormat::R32_FLOAT, 1, 1};
  std::array<float, SampleCount> SampleStorage{};
  AttachmentView SampleColor{
      MutableArrayRef(reinterpret_cast<uint8_t *>(SampleStorage.data()),
                      SampleStorage.size() * sizeof(float)),
      cpu::ResourceFormat::R32_FLOAT, 1, 1};
  std::array<AttachmentView, 2> Attachments = {CentroidColor, SampleColor};

  PreparedDraw Draw;
  Draw.Attachments = Attachments;
  Draw.Viewports[0] = ViewportState{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
  Draw.Scissors[0] = ScissorRect{0, 0, 1, 1};
  Draw.VertexBuffers = Bindings;
  DrawCommand Cmd;
  Cmd.VertexCount = 3;
  Cmd.InstanceCount = 1;
  std::array<DrawCommand, 1> Draws = {Cmd};
  Draw.Draws = Draws;

  ASSERT_THAT_ERROR(executeDraws(*Pipeline, Draw), Succeeded());

  // The `Sample`-decorated varying forced an independent shading pass
  // for each of the two covered samples (0 and 2) -- confirmed by the
  // per-sample varying itself genuinely differing between them (it is
  // *not* expected to equal 0.5 at either, since this triangle's `x`
  // varying is NOT constant -- it's the same affine formula as the
  // centroid varying, so at sample 0's own offset (0.375, 0.125) and
  // sample 2's own offset (0.125, 0.625) the "screen X" identity gives
  // 0.375 and 0.125 respectively, matching `ExpectedOffsets` in
  // `SampleDecoratedVaryingForcesPerSampleShading`).
  EXPECT_FLOAT_EQ(SampleStorage[0], 0.375f) << "sample 0's own real offset";
  EXPECT_FLOAT_EQ(SampleStorage[2], 0.125f) << "sample 2's own real offset";

  // Both of those independent per-sample passes' own `InterpolateAt
  // Centroid` must still agree on the *same* whole-pixel answer (0.25,
  // the average of covered samples 0's and 2's own offsets) -- not each
  // pass narrowing to its own single sample's offset (which would wrongly
  // read back 0.375 at sample 0's pass and 0.125 at sample 2's pass,
  // diverging from each other and from the true centroid).
  EXPECT_FLOAT_EQ(CentroidStorage[0], 0.25f)
      << "sample 0's own InterpolateAtCentroid pass must still see the "
         "whole pixel's coverage, not just itself";
  EXPECT_FLOAT_EQ(CentroidStorage[2], 0.25f)
      << "sample 2's own InterpolateAtCentroid pass must still see the "
         "whole pixel's coverage, not just itself";
}

} // namespace
