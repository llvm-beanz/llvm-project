//===- GraphicsPipelineTest.cpp - vkCreateGraphicsPipelines tests -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// (V6) Covers graphics stage compilation and pipeline state translation:
// real SPIR-V vertex/fragment modules compiled into `feme::cpu::
// CompiledStage`s, their cross-stage interface validated against the core
// reflection, and every state combination with no implemented path rejected
// at creation rather than at draw time (see "Graphics pipeline state" in
// feme/docs/FeMeVulkanDesign.md).
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "GraphicsPipeline.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Objects.h"
#include "RenderPass.h"

#include "feme/Graphics/Patch.h"
#include "feme/Target/CPU/CompiledStage.h"

#include "mlir/Dialect/SPIRV/IR/SPIRVDialect.h"
#include "mlir/Dialect/SPIRV/IR/SPIRVOps.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/Parser/Parser.h"
#include "mlir/Target/SPIRV/Serialization.h"

#include "gtest/gtest.h"

#include <array>
#include <string>
#include <vector>

using namespace feme::vulkan;

namespace {

std::vector<uint32_t> assembleSPIRV(llvm::StringRef Source) {
  mlir::MLIRContext Ctx;
  Ctx.loadDialect<mlir::spirv::SPIRVDialect>();
  mlir::OwningOpRef<mlir::spirv::ModuleOp> Module =
      mlir::parseSourceString<mlir::spirv::ModuleOp>(Source, &Ctx);
  if (!Module)
    return {};
  llvm::SmallVector<uint32_t, 0> Binary;
  if (mlir::failed(mlir::spirv::serialize(*Module, Binary)))
    return {};
  return std::vector<uint32_t>(Binary.begin(), Binary.end());
}

/// A vertex stage selecting one of three hard-coded oversized-triangle
/// corners from `gl_VertexIndex`, exactly like the executor's own
/// `feme-render` triangle fixture -- no vertex buffer needed.
constexpr llvm::StringLiteral VertexSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @vid built_in("VertexIndex") : !spirv.ptr<i32, Input>
  spirv.GlobalVariable @pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %vidp = spirv.mlir.addressof @vid : !spirv.ptr<i32, Input>
    %v = spirv.Load "Input" %vidp : i32
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %is0 = spirv.IEqual %v, %c0 : i32
    %is1 = spirv.IEqual %v, %c1 : i32
    %neg1 = spirv.Constant -1.0 : f32
    %three = spirv.Constant 3.0 : f32
    %xb = spirv.Select %is1, %three, %neg1 : i1, f32
    %x = spirv.Select %is0, %neg1, %xb : i1, f32
    %yb = spirv.Select %is1, %neg1, %three : i1, f32
    %y = spirv.Select %is0, %neg1, %yb : i1, f32
    %z = spirv.Constant 0.0 : f32
    %w = spirv.Constant 1.0 : f32
    %p = spirv.CompositeConstruct %x, %y, %z, %w : (f32, f32, f32, f32) -> vector<4xf32>
    %posp = spirv.mlir.addressof @pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Vertex" @main, @vid, @pos
}
)mlir";

/// A fragment stage writing solid red to location 0 (SV_Target0).
constexpr llvm::StringLiteral FragmentSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %c = spirv.Constant dense<[1.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %p, %c : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir";

/// (Roadmap H2b) A fragment stage with no *color* output at all -- only a
/// `gl_FragDepth` write -- the shape `dEQP-VK.multiview.depth_without_
/// fragment_shader`'s own depth-only pipeline uses.
constexpr llvm::StringLiteral NoColorOutputFragmentSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @depth built_in("FragDepth") : !spirv.ptr<f32, Output>
  spirv.func @main() -> () "None" {
    %d = spirv.Constant 0.5 : f32
    %p = spirv.mlir.addressof @depth : !spirv.ptr<f32, Output>
    spirv.Store "Output" %p, %d : f32
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @depth
  spirv.ExecutionMode @main "OriginUpperLeft"
  spirv.ExecutionMode @main "DepthReplacing"
}
)mlir";

/// (Roadmap H29l) A fragment stage writing an integer vector to location 0,
/// the shape a GLSL `layout(location=0) out uvec4 color;` compiles to. Note
/// SPIR-V's own signedness bit does not survive the conversion to LLVM
/// (whose integer types are signless), so this stage's signature reports
/// `SInt` no matter which of `uvec4`/`ivec4` the source declared.
constexpr llvm::StringLiteral IntegerFragmentSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<4xi32>, Output>
  spirv.func @main() -> () "None" {
    %c = spirv.Constant dense<[1, 2, 3, 4]> : vector<4xi32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<4xi32>, Output>
    spirv.Store "Output" %p, %c : vector<4xi32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir";

/// (Roadmap H4b) A tessellation-control entry point declaring 3 output
/// control points (`OutputVertices`), writing its own control-point
/// `Position`, then splitting at a real SPIR-V-imported
/// `spirv.ControlBarrier` (roadmap H4a's `splitTessellationControlEntry`,
/// see its own comment and this file's `CanonicalizeStageTest` sibling for
/// why the mangled-call-lowered form matters) into a patch-constant phase
/// writing one `patch`-decorated output.
constexpr llvm::StringLiteral TessControlSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.GlobalVariable @patch_out {location = 0 : i32, patch} : !spirv.ptr<f32, Output>
  spirv.func @main() -> () "None" {
    %p = spirv.Constant dense<[0.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    spirv.ControlBarrier <Workgroup>, <Workgroup>, <AcquireRelease|WorkgroupMemory>
    %f = spirv.Constant 1.000000e+00 : f32
    %outp = spirv.mlir.addressof @patch_out : !spirv.ptr<f32, Output>
    spirv.Store "Output" %outp, %f : f32
    spirv.Return
  }
  spirv.EntryPoint "TessellationControl" @main, @out_pos, @patch_out
  spirv.ExecutionMode @main "OutputVertices", 3
}
)mlir";

/// (Roadmap H4b) A tessellation-evaluation entry point declaring a
/// triangle domain, reading the control stage's `patch`-decorated output
/// back, and writing its own `Position`.
constexpr llvm::StringLiteral TessEvalSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @patch_in {location = 0 : i32, patch} : !spirv.ptr<f32, Input>
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %inp = spirv.mlir.addressof @patch_in : !spirv.ptr<f32, Input>
    %f = spirv.Load "Input" %inp : f32
    %v = spirv.CompositeConstruct %f, %f, %f, %f : (f32, f32, f32, f32) -> vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %v : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "TessellationEvaluation" @main, @patch_in, @out_pos
  spirv.ExecutionMode @main "Triangles"
  spirv.ExecutionMode @main "SpacingFractionalOdd"
  spirv.ExecutionMode @main "VertexOrderCcw"
}
)mlir";

/// (Roadmap H119) `TessEvalSource`'s sibling, declaring an `Isolines`
/// domain alongside a `VertexOrderCcw` execution mode -- the real shape a
/// GLSL compiler (glslang, confirmed via a hand-compiled `layout(isolines)
/// in;` reproducer) always emits for a tessellation-evaluation entry
/// point, even though vertex order is only meaningful for a `Triangles`/
/// `Quads` domain. Used to confirm the isoline domain's own output
/// primitive resolves to `Line`, not `TriangleCcw`, regardless of this
/// spurious vertex-order mode.
constexpr llvm::StringLiteral TessEvalIsolineWithVertexOrderSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @patch_in {location = 0 : i32, patch} : !spirv.ptr<f32, Input>
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %inp = spirv.mlir.addressof @patch_in : !spirv.ptr<f32, Input>
    %f = spirv.Load "Input" %inp : f32
    %v = spirv.CompositeConstruct %f, %f, %f, %f : (f32, f32, f32, f32) -> vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %v : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "TessellationEvaluation" @main, @patch_in, @out_pos
  spirv.ExecutionMode @main "Isolines"
  spirv.ExecutionMode @main "SpacingEqual"
  spirv.ExecutionMode @main "VertexOrderCcw"
}
)mlir";

/// (Roadmap L77) `TessControlSource`'s sibling, declaring the full
/// domain-shape execution-mode group (`Triangles`/`SpacingEqual`/
/// `VertexOrderCw`) alongside its own `OutputVertices` -- the real DXC
/// output shape, which declares this whole group on the tessellation-
/// control entry rather than splitting it across both halves the way
/// `TessControlSource`/`TessEvalSource` above do.
constexpr llvm::StringLiteral TessControlWithDomainShapeSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.GlobalVariable @patch_out {location = 0 : i32, patch} : !spirv.ptr<f32, Output>
  spirv.func @main() -> () "None" {
    %p = spirv.Constant dense<[0.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    spirv.ControlBarrier <Workgroup>, <Workgroup>, <AcquireRelease|WorkgroupMemory>
    %f = spirv.Constant 1.000000e+00 : f32
    %outp = spirv.mlir.addressof @patch_out : !spirv.ptr<f32, Output>
    spirv.Store "Output" %outp, %f : f32
    spirv.Return
  }
  spirv.EntryPoint "TessellationControl" @main, @out_pos, @patch_out
  spirv.ExecutionMode @main "OutputVertices", 3
  spirv.ExecutionMode @main "Triangles"
  spirv.ExecutionMode @main "SpacingEqual"
  spirv.ExecutionMode @main "VertexOrderCw"
}
)mlir";

/// (Roadmap L77) `TessEvalSource`'s sibling, declaring only `Triangles`
/// (no spacing or vertex-order mode) -- the real DXC output shape for a
/// tessellation-evaluation entry point paired with a tessellation-control
/// entry that already declared the full domain-shape group itself (see
/// `TessControlWithDomainShapeSource` above).
constexpr llvm::StringLiteral TessEvalTrianglesOnlySource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @patch_in {location = 0 : i32, patch} : !spirv.ptr<f32, Input>
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %inp = spirv.mlir.addressof @patch_in : !spirv.ptr<f32, Input>
    %f = spirv.Load "Input" %inp : f32
    %v = spirv.CompositeConstruct %f, %f, %f, %f : (f32, f32, f32, f32) -> vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %v : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "TessellationEvaluation" @main, @patch_in, @out_pos
  spirv.ExecutionMode @main "Triangles"
}
)mlir";

/// (Roadmap H4d) A tessellation-control entry point writing more than one
/// element of a *bare* (non-block) array-typed `BuiltIn` output --
/// `gl_TessLevelOuter`'s own `[4 x f32]` shape, exactly what every real
/// `dEQP-VK.tessellation.*` control shader writes -- after the same
/// `spirv.ControlBarrier` split `TessControlSource` above exercises. Before
/// this milestone's fix, only the first element (byte offset 0) of such an
/// array ever got rewritten into a `feme.stage.output.store`; every other
/// element's store was left referencing the still-`external`,
/// never-defined SPIR-V global directly, an unresolvable symbol at JIT
/// link time (`LLJIT`'s own "Symbols not found: [ gl_TessLevelOuter ]",
/// the exact defect that rejected `dEQP-VK.tessellation.winding.*`).
constexpr llvm::StringLiteral TessControlMultiElementArraySource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.GlobalVariable @tess_outer built_in("TessLevelOuter") {patch} : !spirv.ptr<!spirv.array<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %p = spirv.Constant dense<[0.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    spirv.ControlBarrier <Workgroup>, <Workgroup>, <AcquireRelease|WorkgroupMemory>
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %f = spirv.Constant 1.000000e+00 : f32
    %outerp = spirv.mlir.addressof @tess_outer : !spirv.ptr<!spirv.array<4xf32>, Output>
    %e0 = spirv.AccessChain %outerp[%c0] : !spirv.ptr<!spirv.array<4xf32>, Output>, i32 -> !spirv.ptr<f32, Output>
    spirv.Store "Output" %e0, %f : f32
    %e1 = spirv.AccessChain %outerp[%c1] : !spirv.ptr<!spirv.array<4xf32>, Output>, i32 -> !spirv.ptr<f32, Output>
    spirv.Store "Output" %e1, %f : f32
    spirv.Return
  }
  spirv.EntryPoint "TessellationControl" @main, @out_pos, @tess_outer
  spirv.ExecutionMode @main "OutputVertices", 3
}
)mlir";

/// (Roadmap H9c) A tessellation-control entry point guarding its
/// tessellation-factor write with `if (gl_InvocationID == 0)` -- the real
/// shape `glslang`/most GLSL-to-SPIR-V compilers emit for a patch-constant
/// function, since every one of a patch's `OutputVertices`-many
/// invocations reaches the post-barrier code and executes it, and the
/// source guards so only one of them actually stores the (shared, once-
/// per-patch) result. `gl_InvocationID`'s own `feme.stage.input.load` is
/// `WaveTTIImpl::getValueUniformity`'s `NeverUniform` case (see
/// WaveUniformity.cpp) regardless of which phase reads it, so
/// `feme::cpu::LinearizePass` cannot statically prove this branch uniform
/// even though it always resolves the same way on every lane once
/// `PatchConstantWrapper.cpp`'s `lowerPatchConstantSystemValue` lowers it
/// -- it rewrites the guarded `feme.stage.output.store` into a masked
/// `feme.cpu.masked.output.store` call.
constexpr llvm::StringLiteral TessControlMaskedPatchConstantStoreSource =
    R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.GlobalVariable @invocation_id built_in("InvocationId") : !spirv.ptr<i32, Input>
  spirv.GlobalVariable @tess_outer built_in("TessLevelOuter") {patch} : !spirv.ptr<!spirv.array<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %p = spirv.Constant dense<[0.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    spirv.ControlBarrier <Workgroup>, <Workgroup>, <AcquireRelease|WorkgroupMemory>
    %idp = spirv.mlir.addressof @invocation_id : !spirv.ptr<i32, Input>
    %id = spirv.Load "Input" %idp : i32
    %c0 = spirv.Constant 0 : i32
    %cond = spirv.IEqual %id, %c0 : i32
    spirv.BranchConditional %cond, ^then, ^end
  ^then:
    %f = spirv.Constant 1.000000e+00 : f32
    %outerp = spirv.mlir.addressof @tess_outer : !spirv.ptr<!spirv.array<4xf32>, Output>
    %e0 = spirv.AccessChain %outerp[%c0] : !spirv.ptr<!spirv.array<4xf32>, Output>, i32 -> !spirv.ptr<f32, Output>
    spirv.Store "Output" %e0, %f : f32
    spirv.Branch ^end
  ^end:
    spirv.Return
  }
  spirv.EntryPoint "TessellationControl" @main, @out_pos, @invocation_id, @tess_outer
  spirv.ExecutionMode @main "OutputVertices", 3
}
)mlir";

/// (Roadmap H9c) The real, *barrierless* shape every genuine `dEQP-VK.
/// tessellation.*`/pipeline-statistics tessellation-control shader
/// actually compiles to (see e.g.
/// `vktQueryPoolStatisticsTests.cpp`'s own tessellation-control source,
/// which never calls `barrier()` at all): an ordinary per-control-point
/// `Position` write is *not* separated from the `if (gl_InvocationID ==
/// 0)`-guarded, `patch`-decorated tessellation-factor write by any
/// `spirv.ControlBarrier` -- unlike `TessControlMaskedPatchConstantStore
/// Source` above, whose barrier makes `splitTessellationControlEntry`
/// split out a real `.patchconstant` clone before either store is ever
/// classified. Legal per SPIR-V (no invocation ever reads another's own
/// output here, so no synchronization is actually needed), this shape hits
/// `splitBarrierlessTessellationControlEntry`'s own `isPatchConstantOnly
/// Entry` check instead, which -- seeing this same function's own
/// unconditional `Position` store is *not* patch-frequency -- refuses to
/// split at all, leaving the whole, still-mixed function to be
/// canonicalized as a single `SPIRVCanonicalPhase::HullControlPoint`
/// phase.
constexpr llvm::StringLiteral TessControlBarrierlessMixedStoreSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.GlobalVariable @invocation_id built_in("InvocationId") : !spirv.ptr<i32, Input>
  spirv.GlobalVariable @tess_outer built_in("TessLevelOuter") {patch} : !spirv.ptr<!spirv.array<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %idp = spirv.mlir.addressof @invocation_id : !spirv.ptr<i32, Input>
    %id = spirv.Load "Input" %idp : i32
    %c0 = spirv.Constant 0 : i32
    %cond = spirv.IEqual %id, %c0 : i32
    spirv.BranchConditional %cond, ^then, ^end
  ^then:
    %f = spirv.Constant 1.000000e+00 : f32
    %outerp = spirv.mlir.addressof @tess_outer : !spirv.ptr<!spirv.array<4xf32>, Output>
    %e0 = spirv.AccessChain %outerp[%c0] : !spirv.ptr<!spirv.array<4xf32>, Output>, i32 -> !spirv.ptr<f32, Output>
    spirv.Store "Output" %e0, %f : f32
    spirv.Branch ^end
  ^end:
    %p = spirv.Constant dense<[0.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "TessellationControl" @main, @out_pos, @invocation_id, @tess_outer
  spirv.ExecutionMode @main "OutputVertices", 3
}
)mlir";

/// (Roadmap H9c) The real, barrierless shape every genuine `dEQP-VK.
/// query_pool.statistics_query.clipping_invocations.*_tessellation*`
/// tessellation-control shader actually compiles to: a *dynamically*
/// vertex-indexed per-vertex output store (`out_color[gl_InvocationID] =
/// ...`, mirroring `vktQueryPoolStatisticsTests.cpp`'s own `out_color[gl_
/// InvocationID] = in_color[gl_InvocationID];`) alongside the same `if
/// (gl_InvocationID == 0)`-guarded, `patch`-decorated tessellation-factor
/// write `TessControlBarrierlessMixedStoreSource` above already covers --
/// unlike that source's own unconditional, non-array `Position` write
/// (constant-offset, resolved by `getStageIOBaseAndOffset`), this one is
/// exactly the shape `getDynamicVertexIndexedAccess` resolves instead,
/// which `isPatchConstantOnlyEntry`'s own scan does not (yet) call.
constexpr llvm::StringLiteral
    TessControlBarrierlessDynamicVertexIndexedMixedStoreSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @out_color {location = 0 : i32} : !spirv.ptr<!spirv.array<3xvector<4xf32>>, Output>
  spirv.GlobalVariable @invocation_id built_in("InvocationId") : !spirv.ptr<i32, Input>
  spirv.GlobalVariable @tess_outer built_in("TessLevelOuter") {patch} : !spirv.ptr<!spirv.array<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %idp = spirv.mlir.addressof @invocation_id : !spirv.ptr<i32, Input>
    %id = spirv.Load "Input" %idp : i32
    %c0 = spirv.Constant 0 : i32
    %cond = spirv.IEqual %id, %c0 : i32
    spirv.BranchConditional %cond, ^then, ^end
  ^then:
    %f = spirv.Constant 1.000000e+00 : f32
    %outerp = spirv.mlir.addressof @tess_outer : !spirv.ptr<!spirv.array<4xf32>, Output>
    %e0 = spirv.AccessChain %outerp[%c0] : !spirv.ptr<!spirv.array<4xf32>, Output>, i32 -> !spirv.ptr<f32, Output>
    spirv.Store "Output" %e0, %f : f32
    spirv.Branch ^end
  ^end:
    %c = spirv.Constant dense<[0.0, 0.0, 1.0, 1.0]> : vector<4xf32>
    %colorp = spirv.mlir.addressof @out_color : !spirv.ptr<!spirv.array<3xvector<4xf32>>, Output>
    %ce = spirv.AccessChain %colorp[%id] : !spirv.ptr<!spirv.array<3xvector<4xf32>>, Output>, i32 -> !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %ce, %c : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "TessellationControl" @main, @out_color, @invocation_id, @tess_outer
  spirv.ExecutionMode @main "OutputVertices", 3
}
)mlir";

/// (Roadmap L217) The real shape driving every `dEQP-VK.spirv_assembly.
/// instruction.graphics.float16.opvectorshuffle.*_tessc` case's own
/// `feme-cpu-wrap-patch-constant: input load refers to an unknown
/// signature element` failure at `vkCreateGraphicsPipelines` time: like
/// `TessControlBarrierlessMixedStoreSource` above, a per-vertex `Position`
/// write and an unconditional (never `gl_InvocationID`-guarded) `patch`-
/// decorated tessellation-factor write, with no barrier separating them
/// -- but here the per-vertex write's own value is computed by a genuine,
/// not-yet-inlined helper function (`@compute_color`, mirroring a real
/// GLSL/glslang-sourced module's user-defined function, never fully
/// inlined by `glslang` the way `dxc` always inlines an HLSL one) that
/// itself reads an ordinary per-vertex `Input` (`@in_color`) having
/// nothing to do with the tessellation factor. `splitBarrierlessTessella
/// tionControlEntry` clones `@main` into a `.patchconstant` sibling and
/// prunes its own (pruned-away) `Position` store, but -- before this
/// row's own fix -- `@compute_color`'s call site, and the `feme.stage.
/// input.load` `@in_color` read inside its own still-shared body, both
/// survive completely untouched by that per-function pruning pass (it
/// only ever walks `Fn`'s own instructions, never a callee's), reaching
/// `PatchConstantWrapper.cpp`'s lowering with a live `feme.stage.input.
/// load` call whose element the patch-constant phase's own signature
/// never gave a matching entry (`@in_color` is genuinely control-point-
/// only). Inlining every helper function before this split
/// (`feme::vulkan::compileGraphicsPipeline`'s own new, earlier
/// `InlineHelperFunctionsPass` run) lets `pruneStageIOStoresByFrequency`'s
/// own dead-input-load sweep see straight through to (and remove) this
/// now-truly-dead `feme.stage.input.load` once its only consumer's own
/// store has been pruned away.
constexpr llvm::StringLiteral TessControlBarrierlessMixedStoreThroughHelperSource =
    R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Tessellation], []> {
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.GlobalVariable @in_color {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Input>
  spirv.GlobalVariable @invocation_id built_in("InvocationId") : !spirv.ptr<i32, Input>
  spirv.GlobalVariable @tess_outer built_in("TessLevelOuter") {patch} : !spirv.ptr<!spirv.array<4xf32>, Output>
  spirv.func @compute_color() -> vector<4xf32> "None" {
    %colorp = spirv.mlir.addressof @in_color : !spirv.ptr<vector<4xf32>, Input>
    %color = spirv.Load "Input" %colorp : vector<4xf32>
    spirv.ReturnValue %color : vector<4xf32>
  }
  spirv.func @main() -> () "None" {
    %p = spirv.FunctionCall @compute_color() : () -> vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    %c0 = spirv.Constant 0 : i32
    %f = spirv.Constant 1.000000e+00 : f32
    %outerp = spirv.mlir.addressof @tess_outer : !spirv.ptr<!spirv.array<4xf32>, Output>
    %e0 = spirv.AccessChain %outerp[%c0] : !spirv.ptr<!spirv.array<4xf32>, Output>, i32 -> !spirv.ptr<f32, Output>
    spirv.Store "Output" %e0, %f : f32
    spirv.Return
  }
  spirv.EntryPoint "TessellationControl" @main, @out_pos, @in_color, @invocation_id, @tess_outer
  spirv.ExecutionMode @main "OutputVertices", 3
}
)mlir";

/// (Roadmap H4h) A genuinely-empty vertex stage -- no stage-IO globals at
/// all, `void main (void) {}` -- exactly `dEQP-VK.tessellation.winding.*`'s
/// own real vertex shader, legal whenever a tessellation-evaluation stage
/// computes its own `SV_Position`/`gl_Position` purely from `gl_TessCoord`
/// and never reads a per-vertex output back via `gl_in[]`.
constexpr llvm::StringLiteral EmptyVertexSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "Vertex" @main
}
)mlir";

/// (Roadmap H5e) A geometry entry point declaring a triangle input
/// primitive and a triangle-strip output of up to 3 vertices, writing its
/// own `Position` -- no `spirv.EmitVertex`/`spirv.EndPrimitive` calls,
/// since `ConvertSPIRVToLLVMPass`/`SPIRVToLLVMPatterns` do not lower those
/// ops yet (a gap this milestone's own report spins off as a follow-up
/// row rather than fixing here). This is enough to exercise every
/// Vulkan-layer acceptance/translation path H5e adds: compiling the
/// module into a `feme::ShaderStage::Geometry` `CompiledStage`, reading
/// back its `feme::graphics::GeometryState`, and feeding both into
/// `graphics::GraphicsPipeline::setGeometryStage`.
constexpr llvm::StringLiteral GeometrySource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Geometry], []> {
  spirv.GlobalVariable @out_pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %p = spirv.Constant dense<[0.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %posp = spirv.mlir.addressof @out_pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Geometry" @main, @out_pos
  spirv.ExecutionMode @main "Triangles"
  spirv.ExecutionMode @main "OutputTriangleStrip"
  spirv.ExecutionMode @main "OutputVertices", 3
}
)mlir";

/// (Roadmap H5e-b) A geometry entry point that emits no vertices at all --
/// `void main(void) {}`, calling neither `spirv.EmitVertex` nor
/// `spirv.EndPrimitive` -- exactly `dEQP-VK.geometry.emit.*_emit_0_end_0`'s
/// degenerate shape. Still declares its input/output primitive class
/// execution modes (SPIR-V requires them regardless of whether the entry
/// point's body does anything), but its interface lists no globals at
/// all: SPIR-V only lists an entry point's *used* interface variables, and
/// this one uses none.
constexpr llvm::StringLiteral EmptyGeometrySource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Geometry], []> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "Geometry" @main
  spirv.ExecutionMode @main "Triangles"
  spirv.ExecutionMode @main "OutputTriangleStrip"
  spirv.ExecutionMode @main "OutputVertices", 1
}
)mlir";

/// A fragment stage reading a `vec4` varying at location 0 and writing it
/// straight to `SV_Target0` -- the shape needed to exercise
/// `AcceptsGeometryStageThatNeverEmits`'s own fragment-input-linkage
/// relaxation (`dEQP-VK.geometry.emit.*_emit_0_end_0` reads back its own
/// `v_frag_FragColor` varying this way).
constexpr llvm::StringLiteral VaryingFragmentSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @varying {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Input>
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %vp = spirv.mlir.addressof @varying : !spirv.ptr<vector<4xf32>, Input>
    %v = spirv.Load "Input" %vp : vector<4xf32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %p, %v : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @varying, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir";

/// (roadmap H6f) A minimal mesh entry point: declares its output topology/
/// count execution modes (`OutputTrianglesEXT`/`OutputVertices`/
/// `OutputPrimitivesEXT`) and workgroup size (`LocalSize`, mirroring a
/// compute entry's own), but emits nothing (no `spirv.EmitMeshTasksEXT`/
/// per-vertex writes -- roadmap H6h/H6i is what would make it emit real
/// geometry). Enough to exercise `vkCreateGraphicsPipelines` accepting a
/// mesh pipeline at all, mirroring `EmptyGeometrySource`'s own "declares
/// its shape, writes nothing" role for the geometry stage.
constexpr llvm::StringLiteral MeshSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [MeshShadingEXT], [SPV_EXT_mesh_shader]> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "MeshEXT" @main
  spirv.ExecutionMode @main "OutputTrianglesEXT"
  spirv.ExecutionMode @main "OutputVertices", 3
  spirv.ExecutionMode @main "OutputPrimitivesEXT", 1
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// (roadmap H6f) A minimal task entry point: no `EmitMeshTasksEXT` call
/// (so it never actually drives the mesh stage -- mirrors `MeshSource`'s
/// own "declared but empty" role), just a workgroup size.
constexpr llvm::StringLiteral TaskSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [MeshShadingEXT], [SPV_EXT_mesh_shader]> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "TaskEXT" @main
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// (roadmap H88) `MeshSource`'s sibling declaring its workgroup size via
/// `LocalSizeId` (three specialization constants, `SpecId`s 20/21/22 --
/// matching real `dEQP-VK.mesh_shader.ext.misc.local_size_id_mesh`'s own
/// choice of ids) instead of a plain `LocalSize` literal, so a test can
/// verify the resolved, specialization-overridden group size actually
/// reaches the compiled mesh stage (`CompiledStage::getGroupSize`) rather
/// than silently defaulting to `{1, 1, 1}` -- the real bug this milestone
/// fixed (`GraphicsPipeline.cpp`'s `compileGraphicsStage` did not resolve
/// or stamp `hlsl.numthreads` for a `LocalSizeId`-only mesh/task entry at
/// all).
constexpr llvm::StringLiteral MeshLocalSizeIdSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.2, [MeshShadingEXT], [SPV_EXT_mesh_shader]> {
  spirv.SpecConstant @wg_x spec_id(20) = 1 : i32
  spirv.SpecConstant @wg_y spec_id(21) = 1 : i32
  spirv.SpecConstant @wg_z spec_id(22) = 1 : i32
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "MeshEXT" @main
  spirv.ExecutionMode @main "OutputTrianglesEXT"
  spirv.ExecutionMode @main "OutputVertices", 3
  spirv.ExecutionMode @main "OutputPrimitivesEXT", 1
  spirv.ExecutionModeId @main "LocalSizeId" @wg_x, @wg_y, @wg_z
}
)mlir";

/// `TaskSource`'s `LocalSizeId` sibling, mirroring
/// `MeshLocalSizeIdSource` above (`SpecId`s 10/11/12, matching the real
/// CTS case's own choice for the task stage).
constexpr llvm::StringLiteral TaskLocalSizeIdSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.2, [MeshShadingEXT], [SPV_EXT_mesh_shader]> {
  spirv.SpecConstant @wg_x spec_id(10) = 1 : i32
  spirv.SpecConstant @wg_y spec_id(11) = 1 : i32
  spirv.SpecConstant @wg_z spec_id(12) = 1 : i32
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "TaskEXT" @main
  spirv.ExecutionModeId @main "LocalSizeId" @wg_x, @wg_y, @wg_z
}
)mlir";

/// (Roadmap L485) A single, hand-assembled SPIR-V module (`spirv-as`,
/// not `assembleSPIRV`'s MLIR `spirv` dialect round trip -- see
/// `createModuleFromWords`'s own comment for why) declaring Vertex,
/// Geometry, and Fragment entry points that all literally share one
/// `OpEntryPoint` Name, "main" -- exactly
/// `vktSpvAsmGraphicsShaderTestUtil.cpp`'s own `createCombinedModule`
/// shape (`dEQP-VK.spirv_assembly.instruction.graphics.module.
/// same_module_geom`'s real binary). SPIR-V deserialization disambiguates
/// every entry past the first sharing that Name onto a distinct LLVM
/// symbol (here, Vertex keeps the bare `@main`; Geometry becomes
/// `@main_5`; Fragment becomes `@main_10`), while still recording the
/// true, pre-disambiguation Name as each one's own `feme.entry.name`
/// attribute. The Vertex entry deliberately has no vertex-attribute
/// `Input` variables of its own (it only reads the `VertexIndex`
/// built-in) so this fixture's pipeline creation does not depend on
/// `makeGeometryCreateInfo`'s own (empty) `VkPipelineVertexInputState`.
constexpr uint32_t SameModuleCombinedVertexGeometryFragmentWords[] = {
      0x07230203, 0x00010300, 0x00070000, 0x00000031, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
      0x00000002, 0x0003000e, 0x00000000, 0x00000001, 0x0008000f, 0x00000000, 0x00000001, 0x6e69616d,
      0x00000000, 0x00000002, 0x00000003, 0x00000004, 0x0009000f, 0x00000003, 0x00000005, 0x6e69616d,
      0x00000000, 0x00000006, 0x00000007, 0x00000008, 0x00000009, 0x0007000f, 0x00000004, 0x0000000a,
      0x6e69616d, 0x00000000, 0x0000000b, 0x0000000c, 0x00030010, 0x00000005, 0x00000016, 0x00040010,
      0x00000005, 0x00000000, 0x00000001, 0x00030010, 0x00000005, 0x0000001d, 0x00040010, 0x00000005,
      0x0000001a, 0x00000003, 0x00030010, 0x0000000a, 0x00000007, 0x00040047, 0x00000002, 0x0000000b,
      0x0000002a, 0x00040047, 0x00000004, 0x0000001e, 0x00000001, 0x00050048, 0x0000000d, 0x00000000,
      0x0000000b, 0x00000000, 0x00050048, 0x0000000d, 0x00000001, 0x0000000b, 0x00000001, 0x00050048,
      0x0000000d, 0x00000002, 0x0000000b, 0x00000003, 0x00050048, 0x0000000d, 0x00000003, 0x0000000b,
      0x00000004, 0x00030047, 0x0000000d, 0x00000002, 0x00040047, 0x00000006, 0x0000000b, 0x00000000,
      0x00050048, 0x0000000e, 0x00000000, 0x0000000b, 0x00000000, 0x00050048, 0x0000000e, 0x00000001,
      0x0000000b, 0x00000001, 0x00050048, 0x0000000e, 0x00000002, 0x0000000b, 0x00000003, 0x00050048,
      0x0000000e, 0x00000003, 0x0000000b, 0x00000004, 0x00030047, 0x0000000e, 0x00000002, 0x00040047,
      0x00000008, 0x0000001e, 0x00000001, 0x00040047, 0x00000009, 0x0000001e, 0x00000001, 0x00040047,
      0x0000000c, 0x0000001e, 0x00000000, 0x00040047, 0x0000000b, 0x0000001e, 0x00000001, 0x00020013,
      0x0000000f, 0x00020014, 0x00000010, 0x00040015, 0x00000011, 0x00000020, 0x00000001, 0x00040015,
      0x00000012, 0x00000020, 0x00000000, 0x00030016, 0x00000013, 0x00000020, 0x00040017, 0x00000014,
      0x00000013, 0x00000004, 0x00030021, 0x00000015, 0x0000000f, 0x00040020, 0x00000016, 0x00000001,
      0x00000011, 0x00040020, 0x00000017, 0x00000001, 0x00000014, 0x00040020, 0x00000018, 0x00000003,
      0x00000013, 0x00040020, 0x00000019, 0x00000003, 0x00000014, 0x0004002b, 0x00000013, 0x0000001a,
      0x3f800000, 0x0004002b, 0x00000013, 0x0000001b, 0x00000000, 0x0004002b, 0x00000011, 0x0000001c,
      0x00000000, 0x0004002b, 0x00000011, 0x0000001d, 0x00000001, 0x0004002b, 0x00000012, 0x0000001e,
      0x00000001, 0x0004002b, 0x00000012, 0x0000001f, 0x00000003, 0x0004001c, 0x00000020, 0x00000013,
      0x0000001e, 0x0004001c, 0x00000021, 0x00000014, 0x0000001f, 0x00040020, 0x00000022, 0x00000001,
      0x00000021, 0x0007002c, 0x00000014, 0x00000023, 0x0000001b, 0x0000001b, 0x0000001b, 0x0000001a,
      0x0007002c, 0x00000014, 0x00000024, 0x0000001a, 0x0000001a, 0x0000001a, 0x0000001a, 0x0004003b,
      0x00000016, 0x00000002, 0x00000001, 0x0004003b, 0x00000019, 0x00000004, 0x00000003, 0x0006001e,
      0x0000000d, 0x00000014, 0x00000013, 0x00000020, 0x00000020, 0x00040020, 0x00000025, 0x00000003,
      0x0000000d, 0x0004003b, 0x00000025, 0x00000003, 0x00000003, 0x0006001e, 0x0000000e, 0x00000014,
      0x00000013, 0x00000020, 0x00000020, 0x0004001c, 0x00000026, 0x0000000e, 0x0000001f, 0x00040020,
      0x00000027, 0x00000001, 0x00000026, 0x0004003b, 0x00000027, 0x00000007, 0x00000001, 0x0004003b,
      0x00000019, 0x00000008, 0x00000003, 0x0004003b, 0x00000022, 0x00000009, 0x00000001, 0x0004003b,
      0x00000019, 0x00000006, 0x00000003, 0x0004003b, 0x00000019, 0x0000000c, 0x00000003, 0x0004003b,
      0x00000017, 0x0000000b, 0x00000001, 0x00050036, 0x0000000f, 0x00000001, 0x00000000, 0x00000015,
      0x000200f8, 0x00000028, 0x00050041, 0x00000019, 0x00000029, 0x00000003, 0x0000001c, 0x0003003e,
      0x00000029, 0x00000023, 0x0003003e, 0x00000004, 0x00000024, 0x000100fd, 0x00010038, 0x00050036,
      0x0000000f, 0x00000005, 0x00000000, 0x00000015, 0x000200f8, 0x0000002a, 0x00060041, 0x00000017,
      0x0000002b, 0x00000007, 0x0000001c, 0x0000001c, 0x0004003d, 0x00000014, 0x0000002c, 0x0000002b,
      0x00050041, 0x00000017, 0x0000002d, 0x00000009, 0x0000001c, 0x0004003d, 0x00000014, 0x0000002e,
      0x0000002d, 0x0003003e, 0x00000006, 0x0000002c, 0x0003003e, 0x00000008, 0x0000002e, 0x000100da,
      0x000100db, 0x000100fd, 0x00010038, 0x00050036, 0x0000000f, 0x0000000a, 0x00000000, 0x00000015,
      0x000200f8, 0x0000002f, 0x0004003d, 0x00000014, 0x00000030, 0x0000000b, 0x0003003e, 0x0000000c,
      0x00000030, 0x000100fd, 0x00010038,
};

/// `SameModuleCombinedVertexGeometryFragmentWords`' tessellation sibling:
/// Vertex, TessellationControl, TessellationEvaluation, and Fragment
/// entry points, all named "main" (`dEQP-VK.spirv_assembly.instruction.
/// graphics.module.same_module_tessc_tesse`'s real binary shape). The
/// tessellation-control entry's own `Patch`-decorated output, paired with
/// its real `OpControlBarrier`, is exactly the shape `splitBarrierless
/// TessellationControlEntry` (`CanonicalizeStage.cpp`) splits into a
/// separate `<entry>.patchconstant` clone. Like its geometry sibling
/// above, no stage here declares a varying that a later stage does not
/// also independently (re)produce -- the Fragment entry writes a
/// constant color rather than reading one through the pipeline -- so
/// this fixture's only dependency is on interface-location *existence*
/// matching per adjacent stage pair, not on any particular shading
/// result.
constexpr uint32_t SameModuleCombinedVertexTessellationFragmentWords[] = {
      0x07230203, 0x00010300, 0x00070000, 0x00000029, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
      0x00000003, 0x0003000e, 0x00000000, 0x00000001, 0x0007000f, 0x00000000, 0x00000001, 0x6e69616d,
      0x00000000, 0x00000002, 0x00000003, 0x0007000f, 0x00000001, 0x00000004, 0x6e69616d, 0x00000000,
      0x00000005, 0x00000006, 0x0007000f, 0x00000002, 0x00000007, 0x6e69616d, 0x00000000, 0x00000008,
      0x00000009, 0x0006000f, 0x00000004, 0x0000000a, 0x6e69616d, 0x00000000, 0x0000000b, 0x00040010,
      0x00000004, 0x0000001a, 0x00000003, 0x00030010, 0x00000007, 0x00000016, 0x00030010, 0x00000007,
      0x00000003, 0x00030010, 0x00000007, 0x00000005, 0x00030010, 0x0000000a, 0x00000007, 0x00040047,
      0x00000002, 0x0000000b, 0x0000002a, 0x00050048, 0x0000000c, 0x00000000, 0x0000000b, 0x00000000,
      0x00050048, 0x0000000c, 0x00000001, 0x0000000b, 0x00000001, 0x00050048, 0x0000000c, 0x00000002,
      0x0000000b, 0x00000003, 0x00050048, 0x0000000c, 0x00000003, 0x0000000b, 0x00000004, 0x00030047,
      0x0000000c, 0x00000002, 0x00040047, 0x00000005, 0x0000000b, 0x00000000, 0x00040047, 0x00000006,
      0x0000001e, 0x00000000, 0x00030047, 0x00000006, 0x0000000f, 0x00040047, 0x00000008, 0x0000001e,
      0x00000000, 0x00030047, 0x00000008, 0x0000000f, 0x00040047, 0x00000009, 0x0000000b, 0x00000000,
      0x00040047, 0x0000000b, 0x0000001e, 0x00000000, 0x00020013, 0x0000000d, 0x00040015, 0x0000000e,
      0x00000020, 0x00000001, 0x00040015, 0x0000000f, 0x00000020, 0x00000000, 0x00030016, 0x00000010,
      0x00000020, 0x00040017, 0x00000011, 0x00000010, 0x00000004, 0x00030021, 0x00000012, 0x0000000d,
      0x00040020, 0x00000013, 0x00000001, 0x0000000e, 0x00040020, 0x00000014, 0x00000001, 0x00000010,
      0x00040020, 0x00000015, 0x00000001, 0x00000011, 0x00040020, 0x00000016, 0x00000003, 0x00000010,
      0x00040020, 0x00000017, 0x00000003, 0x00000011, 0x0004002b, 0x00000010, 0x00000018, 0x3f800000,
      0x0004002b, 0x00000010, 0x00000019, 0x00000000, 0x0007002c, 0x00000011, 0x0000001a, 0x00000019,
      0x00000019, 0x00000019, 0x00000018, 0x0007002c, 0x00000011, 0x0000001b, 0x00000018, 0x00000018,
      0x00000018, 0x00000018, 0x0004002b, 0x0000000e, 0x0000001c, 0x00000000, 0x0004002b, 0x0000000f,
      0x0000001d, 0x00000001, 0x0004001c, 0x0000001e, 0x00000010, 0x0000001d, 0x0004002b, 0x0000000f,
      0x0000001f, 0x00000002, 0x0004002b, 0x0000000f, 0x00000020, 0x00000108, 0x0004003b, 0x00000013,
      0x00000002, 0x00000001, 0x0006001e, 0x0000000c, 0x00000011, 0x00000010, 0x0000001e, 0x0000001e,
      0x00040020, 0x00000021, 0x00000003, 0x0000000c, 0x0004003b, 0x00000021, 0x00000003, 0x00000003,
      0x0004003b, 0x00000017, 0x00000005, 0x00000003, 0x0004003b, 0x00000016, 0x00000006, 0x00000003,
      0x0004003b, 0x00000014, 0x00000008, 0x00000001, 0x0004003b, 0x00000017, 0x00000009, 0x00000003,
      0x0004003b, 0x00000017, 0x0000000b, 0x00000003, 0x00050036, 0x0000000d, 0x00000001, 0x00000000,
      0x00000012, 0x000200f8, 0x00000022, 0x00050041, 0x00000017, 0x00000023, 0x00000003, 0x0000001c,
      0x0003003e, 0x00000023, 0x0000001a, 0x000100fd, 0x00010038, 0x00050036, 0x0000000d, 0x00000004,
      0x00000000, 0x00000012, 0x000200f8, 0x00000024, 0x0003003e, 0x00000005, 0x0000001a, 0x000400e0,
      0x0000001f, 0x0000001f, 0x00000020, 0x0003003e, 0x00000006, 0x00000018, 0x000100fd, 0x00010038,
      0x00050036, 0x0000000d, 0x00000007, 0x00000000, 0x00000012, 0x000200f8, 0x00000025, 0x0004003d,
      0x00000010, 0x00000026, 0x00000008, 0x00070050, 0x00000011, 0x00000027, 0x00000026, 0x00000026,
      0x00000026, 0x00000026, 0x0003003e, 0x00000009, 0x00000027, 0x000100fd, 0x00010038, 0x00050036,
      0x0000000d, 0x0000000a, 0x00000000, 0x00000012, 0x000200f8, 0x00000028, 0x0003003e, 0x0000000b,
      0x0000001b, 0x000100fd, 0x00010038,
};

class GraphicsPipelineTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    VkAttachmentDescription Attachment{};
    Attachment.format = VK_FORMAT_R8G8B8A8_UNORM;
    Attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    Attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    Attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkAttachmentReference ColorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription Subpass{};
    Subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    Subpass.colorAttachmentCount = 1;
    Subpass.pColorAttachments = &ColorRef;
    VkRenderPassCreateInfo PassInfo{};
    PassInfo.attachmentCount = 1;
    PassInfo.pAttachments = &Attachment;
    PassInfo.subpassCount = 1;
    PassInfo.pSubpasses = &Subpass;
    ASSERT_EQ(vkCreateRenderPass(Device, &PassInfo, nullptr, &Pass),
              VK_SUCCESS);

    // (roadmap C4c) A second render pass, identical but for a depth
    // attachment: used only by tests exercising a dynamic depth/stencil
    // state, which -- unlike the fixture's other tests -- needs one
    // declared for the pipeline to legally test/write into.
    VkAttachmentDescription DepthAttachment{};
    DepthAttachment.format = VK_FORMAT_D32_SFLOAT;
    DepthAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    DepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    DepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkAttachmentReference DepthRef{
        1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkAttachmentDescription DepthAttachments[2] = {Attachment, DepthAttachment};
    VkSubpassDescription DepthSubpass{};
    DepthSubpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    DepthSubpass.colorAttachmentCount = 1;
    DepthSubpass.pColorAttachments = &ColorRef;
    DepthSubpass.pDepthStencilAttachment = &DepthRef;
    VkRenderPassCreateInfo DepthPassInfo{};
    DepthPassInfo.attachmentCount = 2;
    DepthPassInfo.pAttachments = DepthAttachments;
    DepthPassInfo.subpassCount = 1;
    DepthPassInfo.pSubpasses = &DepthSubpass;
    ASSERT_EQ(
        vkCreateRenderPass(Device, &DepthPassInfo, nullptr, &PassWithDepth),
        VK_SUCCESS);
  }

  void TearDown() override {
    vkDestroyRenderPass(Device, Pass, nullptr);
    vkDestroyRenderPass(Device, PassWithDepth, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkShaderModule createModule(llvm::StringRef Source) {
    std::vector<uint32_t> Words = assembleSPIRV(Source);
    EXPECT_FALSE(Words.empty());
    return createModuleFromWords(Words);
  }

  /// `createModule`'s raw-binary sibling: builds a `VkShaderModule`
  /// straight from already-assembled SPIR-V \p Words, bypassing
  /// `assembleSPIRV`'s MLIR `spirv` dialect round trip entirely. Needed
  /// for any fixture a single MLIR `spirv.module` cannot itself express --
  /// most notably `SameModuleCombinedVertexGeometryFragmentWords`/
  /// `SameModuleCombinedVertexTessellationFragmentWords` below, each a
  /// single SPIR-V module with more than one `OpEntryPoint` of a
  /// different `Execution Model` sharing one literal `Name` ("main"):
  /// MLIR's own `spirv.func`/`spirv.EntryPoint` symbol table requires
  /// every function in one `spirv.module` to have a distinct symbol,
  /// with that same symbol serialized straight out as the `OpEntryPoint`
  /// Name, so no `spirv.module` text can produce two `OpEntryPoint`s
  /// sharing one Name the way `spirv-as`-assembled raw SPIR-V text (and
  /// real tooling such as CTS's own `createCombinedModule`) legally can.
  VkShaderModule createModuleFromWords(llvm::ArrayRef<uint32_t> Words) {
    VkShaderModuleCreateInfo Info{};
    Info.codeSize = Words.size() * sizeof(uint32_t);
    Info.pCode = Words.data();
    VkShaderModule Module = VK_NULL_HANDLE;
    EXPECT_EQ(vkCreateShaderModule(Device, &Info, nullptr, &Module),
              VK_SUCCESS);
    return Module;
  }

  /// A fully populated `VkGraphicsPipelineCreateInfo` over the fixture's
  /// render pass, with every state block at its supported default. The
  /// caller may mutate the state structures (kept alive as members) before
  /// calling `create`.
  VkGraphicsPipelineCreateInfo makeCreateInfo(VkShaderModule Vertex,
                                              VkShaderModule Fragment) {
    Stages[0] = {};
    Stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    Stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    Stages[0].module = Vertex;
    Stages[0].pName = "main";
    Stages[1] = {};
    Stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    Stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    Stages[1].module = Fragment;
    Stages[1].pName = "main";

    VertexInput = {};
    InputAssembly = {};
    InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    Viewport = {0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
    Scissor = {{0, 0}, {4, 4}};
    ViewportState = {};
    ViewportState.viewportCount = 1;
    ViewportState.pViewports = &Viewport;
    ViewportState.scissorCount = 1;
    ViewportState.pScissors = &Scissor;
    Raster = {};
    Raster.cullMode = VK_CULL_MODE_NONE;
    Raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    Raster.polygonMode = VK_POLYGON_MODE_FILL;
    Raster.lineWidth = 1.0f;
    Multisample = {};
    Multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    BlendAttachment = {};
    BlendAttachment.colorWriteMask = 0xF;
    Blend = {};
    Blend.attachmentCount = 1;
    Blend.pAttachments = &BlendAttachment;

    VkGraphicsPipelineCreateInfo Info{};
    Info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    Info.stageCount = 2;
    Info.pStages = Stages;
    Info.pVertexInputState = &VertexInput;
    Info.pInputAssemblyState = &InputAssembly;
    Info.pViewportState = &ViewportState;
    Info.pRasterizationState = &Raster;
    Info.pMultisampleState = &Multisample;
    Info.pColorBlendState = &Blend;
    Info.layout = Layout;
    Info.renderPass = Pass;
    return Info;
  }

  VkResult create(const VkGraphicsPipelineCreateInfo &Info, VkPipeline &Out,
                  VkPipelineCache Cache = VK_NULL_HANDLE) {
    return vkCreateGraphicsPipelines(Device, Cache, 1, &Info, nullptr, &Out);
  }

  /// (Roadmap H4b) `makeCreateInfo`'s tessellation-enabled sibling: a
  /// four-stage `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST` pipeline with
  /// `patchControlPoints` set to 3, over `TessStages` rather than `Stages`
  /// (so a caller wanting both a tessellating and a non-tessellating
  /// pipeline alive at once, e.g. to compare cache keys, can).
  VkGraphicsPipelineCreateInfo
  makeTessellationCreateInfo(VkShaderModule Vertex, VkShaderModule TessControl,
                             VkShaderModule TessEval, VkShaderModule Fragment) {
    VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
    TessStages[0] = Stages[0];
    TessStages[1] = {};
    TessStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    TessStages[1].stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    TessStages[1].module = TessControl;
    TessStages[1].pName = "main";
    TessStages[2] = {};
    TessStages[2].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    TessStages[2].stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    TessStages[2].module = TessEval;
    TessStages[2].pName = "main";
    TessStages[3] = Stages[1];

    InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    Tessellation = {};
    Tessellation.sType =
        VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
    Tessellation.patchControlPoints = 3;

    Info.stageCount = 4;
    Info.pStages = TessStages;
    Info.pTessellationState = &Tessellation;
    return Info;
  }

  /// (Roadmap H5e) `makeCreateInfo`'s geometry-enabled sibling: a
  /// three-stage (vertex/geometry/fragment) pipeline over `GeomStages`
  /// rather than `Stages`. The base's own `TriangleList` topology is left
  /// unchanged, since a geometry stage does not by itself require an
  /// adjacency topology -- only the converse (an adjacency topology
  /// requires a bound geometry stage) is enforced.
  VkGraphicsPipelineCreateInfo makeGeometryCreateInfo(VkShaderModule Vertex,
                                                      VkShaderModule Geometry,
                                                      VkShaderModule Fragment) {
    VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
    GeomStages[0] = Stages[0];
    GeomStages[1] = {};
    GeomStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    GeomStages[1].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
    GeomStages[1].module = Geometry;
    GeomStages[1].pName = "main";
    GeomStages[2] = Stages[1];

    Info.stageCount = 3;
    Info.pStages = GeomStages;
    return Info;
  }

  /// (roadmap H6f) `makeCreateInfo`'s mesh-enabled sibling: a mesh pipeline
  /// has no vertex stage and no vertex-input/input-assembly state at all
  /// (`translateFixedFunctionState`'s own check), so this does not build
  /// on `makeCreateInfo` the way `makeTessellationCreateInfo`/
  /// `makeGeometryCreateInfo` do -- it assembles a
  /// `VkGraphicsPipelineCreateInfo` from scratch instead, over
  /// `MeshStages`. \p Task is `VK_NULL_HANDLE` for a mesh pipeline with no
  /// task stage (legal -- see `GraphicsPipeline.h`'s `hasTaskStage`), in
  /// which case only the mesh and fragment stages are named.
  VkGraphicsPipelineCreateInfo
  makeMeshCreateInfo(VkShaderModule Mesh, VkShaderModule Fragment,
                     VkShaderModule Task = VK_NULL_HANDLE) {
    uint32_t StageCount = 0;
    if (Task != VK_NULL_HANDLE) {
      MeshStages[StageCount] = {};
      MeshStages[StageCount].sType =
          VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      MeshStages[StageCount].stage = VK_SHADER_STAGE_TASK_BIT_EXT;
      MeshStages[StageCount].module = Task;
      MeshStages[StageCount].pName = "main";
      ++StageCount;
    }
    MeshStages[StageCount] = {};
    MeshStages[StageCount].sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    MeshStages[StageCount].stage = VK_SHADER_STAGE_MESH_BIT_EXT;
    MeshStages[StageCount].module = Mesh;
    MeshStages[StageCount].pName = "main";
    ++StageCount;
    MeshStages[StageCount] = {};
    MeshStages[StageCount].sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    MeshStages[StageCount].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    MeshStages[StageCount].module = Fragment;
    MeshStages[StageCount].pName = "main";
    ++StageCount;

    Viewport = {0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
    Scissor = {{0, 0}, {4, 4}};
    ViewportState = {};
    ViewportState.viewportCount = 1;
    ViewportState.pViewports = &Viewport;
    ViewportState.scissorCount = 1;
    ViewportState.pScissors = &Scissor;
    Raster = {};
    Raster.cullMode = VK_CULL_MODE_NONE;
    Raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    Raster.polygonMode = VK_POLYGON_MODE_FILL;
    Raster.lineWidth = 1.0f;
    Multisample = {};
    Multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    BlendAttachment = {};
    BlendAttachment.colorWriteMask = 0xF;
    Blend = {};
    Blend.attachmentCount = 1;
    Blend.pAttachments = &BlendAttachment;

    VkGraphicsPipelineCreateInfo Info{};
    Info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    Info.stageCount = StageCount;
    Info.pStages = MeshStages;
    // (roadmap H6g-b) A mesh pipeline declares neither by default here;
    // both are spec-ignored (not required to be null) for a mesh
    // pipeline -- see `AcceptsMeshPipelineWith{VertexInput,InputAssembly}
    // State` below for the non-null case.
    Info.pVertexInputState = nullptr;
    Info.pInputAssemblyState = nullptr;
    Info.pViewportState = &ViewportState;
    Info.pRasterizationState = &Raster;
    Info.pMultisampleState = &Multisample;
    Info.pColorBlendState = &Blend;
    Info.layout = Layout;
    Info.renderPass = Pass;
    return Info;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkRenderPass Pass = VK_NULL_HANDLE;
  VkRenderPass PassWithDepth = VK_NULL_HANDLE;

  VkPipelineShaderStageCreateInfo Stages[2]{};
  VkPipelineShaderStageCreateInfo TessStages[4]{};
  VkPipelineShaderStageCreateInfo GeomStages[3]{};
  VkPipelineShaderStageCreateInfo MeshStages[3]{};
  VkPipelineTessellationStateCreateInfo Tessellation{};
  VkPipelineVertexInputStateCreateInfo VertexInput{};
  VkPipelineInputAssemblyStateCreateInfo InputAssembly{};
  VkViewport Viewport{};
  VkRect2D Scissor{};
  VkPipelineViewportStateCreateInfo ViewportState{};
  VkPipelineRasterizationStateCreateInfo Raster{};
  VkPipelineMultisampleStateCreateInfo Multisample{};
  VkPipelineColorBlendAttachmentState BlendAttachment{};
  VkPipelineColorBlendStateCreateInfo Blend{};
};

TEST_F(GraphicsPipelineTest, CompilesVertexAndFragmentStages) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Obj = fromHandle<Pipeline>(Pipe);
  ASSERT_EQ(Obj->kind(), Pipeline::Kind::Graphics);
  auto *Graphics = static_cast<GraphicsPipeline *>(Obj);
  EXPECT_EQ(Graphics->colorAttachmentCount(), 1u);
  EXPECT_EQ(Graphics->sampleCount(), 1u);
  EXPECT_EQ(Graphics->vertexStage().getStage(), feme::ShaderStage::Vertex);
  EXPECT_EQ(Graphics->fragmentStage().getStage(), feme::ShaderStage::Fragment);

  // The executor pipeline this builds per draw carries the translated
  // state, one blend state per color attachment.
  DynamicGraphicsState Dynamic;
  feme::graphics::GraphicsPipeline Executor =
      Graphics->buildExecutorPipeline(Dynamic);
  EXPECT_EQ(Executor.getTopology(),
            feme::graphics::PrimitiveTopology::TriangleList);
  EXPECT_EQ(Executor.getColorBlends().size(), 1u);
  EXPECT_EQ(Graphics->resolveViewport(Dynamic)[0].Width, 4.0f);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap F9 (`VK_EXT_pipeline_protected_access`): the extension's two
/// restriction bits apply to a graphics pipeline exactly like a compute one
/// (`Pipeline` is their common base -- see `PipelineTest.
/// Accepts{No,ProtectedAccessOnly}CreateFlag`'s compute-side coverage) --
/// creation records the flag verbatim on `Pipeline::createFlags`.
TEST_F(GraphicsPipelineTest, RecordsProtectedAccessCreateFlags) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.flags = VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_EQ(fromHandle<Pipeline>(Pipe)->createFlags() &
                VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT,
            static_cast<VkPipelineCreateFlags>(
                VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT));

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L134(g) (`VK_KHR_maintenance5`): a chained
/// `VkPipelineCreateFlags2CreateInfoKHR` overrides
/// `VkGraphicsPipelineCreateInfo::flags` entirely -- a legacy `flags` of
/// `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` (which would otherwise divert this
/// call into building an unlinkable `VK_EXT_graphics_pipeline_library`
/// library object instead of a complete, executable pipeline) must be
/// ignored once a flags2 override without that bit is present, exactly
/// mirroring `dEQP-VK.draw.renderpass.basic_draw.misc.maintenance5`'s own
/// deliberately-contradictory legacy-vs-flags2 CTS coverage.
TEST_F(GraphicsPipelineTest, Flags2CreateInfoOverridesLegacyLibraryBit) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  // Deliberately wrong/garbage legacy value: a conformant implementation
  // must prefer the chained flags2 override below instead.
  Info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkPipelineCreateFlags2CreateInfoKHR Flags2Info{};
  Flags2Info.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR;
  Flags2Info.flags = VK_PIPELINE_CREATE_2_ALLOW_DERIVATIVES_BIT_KHR;
  Info.pNext = &Flags2Info;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  // A pipeline library object is never linkable/executable; getting a real,
  // complete `GraphicsPipeline` back here (not a `GraphicsLibrary`) is what
  // confirms the legacy library bit was correctly ignored.
  auto *Obj = fromHandle<Pipeline>(Pipe);
  ASSERT_EQ(Obj->kind(), Pipeline::Kind::Graphics);
  EXPECT_EQ(Obj->createFlags() & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR, 0u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}


/// fragment) get two feedback slots, both `VALID_BIT`-only on a cache
/// miss, matching `PipelineTest.ReportsPipelineCreationFeedback`'s compute
/// counterpart.
TEST_F(GraphicsPipelineTest, ReportsPipelineCreationFeedback) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipelineCreationFeedback Feedback{};
  VkPipelineCreationFeedback StageFeedbacks[2]{};
  VkPipelineCreationFeedbackCreateInfo FeedbackInfo{};
  FeedbackInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO;
  FeedbackInfo.pPipelineCreationFeedback = &Feedback;
  FeedbackInfo.pipelineStageCreationFeedbackCount = 2;
  FeedbackInfo.pPipelineStageCreationFeedbacks = StageFeedbacks;
  Info.pNext = &FeedbackInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);

  EXPECT_EQ(Feedback.flags, static_cast<VkPipelineCreationFeedbackFlags>(
                                VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT));
  for (const VkPipelineCreationFeedback &StageFeedback : StageFeedbacks)
    EXPECT_EQ(StageFeedback.flags,
              static_cast<VkPipelineCreationFeedbackFlags>(
                  VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT));

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

// roadmap C4: `mapTopology` beyond `TriangleList`/`TriangleStrip`. Every
// `VkPrimitiveTopology` this milestone's executor implements
// (point/line/line-strip/triangle-fan) creates successfully and translates
// to the matching `feme::graphics::PrimitiveTopology`.
TEST_F(GraphicsPipelineTest, AcceptsEveryImplementedTopology) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  static constexpr std::pair<VkPrimitiveTopology,
                             feme::graphics::PrimitiveTopology>
      Cases[] = {
          {VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
           feme::graphics::PrimitiveTopology::PointList},
          {VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
           feme::graphics::PrimitiveTopology::LineList},
          {VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
           feme::graphics::PrimitiveTopology::LineStrip},
          {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
           feme::graphics::PrimitiveTopology::TriangleList},
          {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
           feme::graphics::PrimitiveTopology::TriangleStrip},
          {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
           feme::graphics::PrimitiveTopology::TriangleFan},
      };
  for (auto [VkTopology, ExpectedTopology] : Cases) {
    VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
    InputAssembly.topology = VkTopology;
    VkPipeline Pipe = VK_NULL_HANDLE;
    ASSERT_EQ(create(Info, Pipe), VK_SUCCESS) << "topology " << VkTopology;
    ASSERT_NE(Pipe, VK_NULL_HANDLE);

    auto *Graphics =
        static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
    DynamicGraphicsState Dynamic;
    feme::graphics::GraphicsPipeline Executor =
        Graphics->buildExecutorPipeline(Dynamic);
    EXPECT_EQ(Executor.getTopology(), ExpectedTopology)
        << "topology " << VkTopology;

    vkDestroyPipeline(Device, Pipe, nullptr);
  }

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

TEST_F(GraphicsPipelineTest, RejectsUnimplementedStateCombinations) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipeline Pipe = VK_NULL_HANDLE;

  // `VK_DYNAMIC_STATE_LOGIC_OP_EXT` has no static or dynamic implementation.
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkDynamicState Unsupported = VK_DYNAMIC_STATE_LOGIC_OP_EXT;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Unsupported;
  Info.pDynamicState = &DynamicInfo;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);

  // A stage this milestone does not compile.
  Info = makeCreateInfo(Vertex, Fragment);
  Stages[1].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);

  // Primitive restart with a list topology: the ICD stores the flag as-is
  // (roadmap L241) since `VUID-VkPipelineInputAssemblyStateCreateInfo-
  // primitiveRestartEnable-topology-04909` is a validation-layer-only
  // concern, not something a conformant ICD itself must detect/reject at
  // creation time -- `AcceptsPrimitiveRestartOnStripAndFanTopologies`
  // below covers the topologies restart actually applies to; this confirms
  // creation still succeeds for one it does not, and that the executor
  // pipeline's own `topologySupportsPrimitiveRestart` check (Executor.cpp)
  // makes it a safe no-op at draw time rather than a hard failure here.
  Info = makeCreateInfo(Vertex, Fragment);
  InputAssembly.primitiveRestartEnable = VK_TRUE;
  EXPECT_EQ(create(Info, Pipe), VK_SUCCESS);
  if (Pipe != VK_NULL_HANDLE) {
    auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
    const feme::graphics::GraphicsPipeline Executor =
        Graphics->buildExecutorPipeline(DynamicGraphicsState{});
    EXPECT_TRUE(Executor.getPrimitiveRestartEnable());
    EXPECT_FALSE(feme::graphics::topologySupportsPrimitiveRestart(
        Executor.getTopology()));
    vkDestroyPipeline(Device, Pipe, nullptr);
    Pipe = VK_NULL_HANDLE;
  }

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H35/H74) `rasterizerDiscardEnable`: `translateRasterState` now
/// accepts it (instead of unconditionally rejecting any pipeline that
/// requests it) and stores it on `RasterState::DiscardEnable`, which
/// `Executor.cpp`'s shared `RasterizePrimitives` entry point consults to
/// skip rasterization -- and everything downstream of it -- while still
/// running every pre-rasterization stage in full (see that field's own
/// comment, feme/include/feme/Graphics/Pipeline.h).
TEST_F(GraphicsPipelineTest, TranslatesRasterizerDiscardState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.rasterizerDiscardEnable = VK_TRUE;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  feme::graphics::GraphicsPipeline Executor =
      Graphics->buildExecutorPipeline(Dynamic);
  EXPECT_TRUE(Executor.getRasterState().DiscardEnable);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L218) Per `VUID-VkGraphicsPipelineCreateInfo-
/// rasterizerDiscardEnable-00750`, `pViewportState` may be entirely null
/// when rasterization is statically disabled, distinct from the
/// `TranslatesRasterizerDiscardState` case above (which still supplies a
/// real `pViewportState`). Found via a real
/// `dEQP-VK.tessellation.tesscoord.*` reproduction (18/18 cases): its
/// shared `GraphicsPipelineBuilder` util builds exactly this
/// rasterization-disabled, `pViewportState == nullptr` pipeline shape for
/// any pipeline with no fragment stage.
TEST_F(GraphicsPipelineTest, AcceptsNullViewportStateWhenRasterizationStaticallyDisabled) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.rasterizerDiscardEnable = VK_TRUE;
  Info.pViewportState = nullptr;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L218) The pre-existing behavior this fix must not regress:
/// a null `pViewportState` is still rejected outright whenever
/// rasterization is *not* statically disabled -- including when it is
/// only dynamically disabled (`VK_DYNAMIC_STATE_RASTERIZER_DISCARD_
/// ENABLE`), since the static value is unknowable at pipeline-creation
/// time in that case.
TEST_F(GraphicsPipelineTest, RejectsNullViewportStateWhenRasterizerDiscardIsOnlyDynamic) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.rasterizerDiscardEnable = VK_TRUE;
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;
  Info.pViewportState = nullptr;

  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

TEST_F(GraphicsPipelineTest, DynamicRasterizerDiscardOverridesStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.rasterizerDiscardEnable = VK_TRUE;
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState DynamicState;
  DynamicState.RasterizerDiscardEnable = false;
  EXPECT_FALSE(Graphics->buildExecutorPipeline(DynamicState)
                   .getRasterState()
                   .DiscardEnable);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Regression test for roadmap L382: per
/// `VUID-VkGraphicsPipelineCreateInfo-rasterizerDiscardEnable-00750` and
/// its siblings, `pViewportState`/`pMultisampleState`/
/// `pDepthStencilState`/`pColorBlendState` are entirely unused -- and may
/// legally hold *any* value, including an unreadable garbage pointer, not
/// merely `nullptr` -- whenever rasterization is statically disabled.
/// `getRenderTargets`/`translateViewportState`/`translateDepthStencilState`/
/// `translateColorBlendState` used to only special-case a genuinely null
/// pointer for each of these, and otherwise dereferenced whatever was
/// there unconditionally -- `dEQP-VK.api.pipeline.
/// pipeline_invalid_pointers_unused_structs.graphics`'s own genuine
/// `SIGSEGV`, which deliberately sets each of those four fields to `~0`
/// cast to a pointer specifically to verify a conformant driver never
/// reads any of them once rasterization is disabled.
TEST_F(GraphicsPipelineTest, IgnoresUnusedStructsWhenRasterizationStaticallyDisabled) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.rasterizerDiscardEnable = VK_TRUE;
  const void *InvalidPointer = reinterpret_cast<void *>(~uintptr_t(0));
  Info.pViewportState =
      static_cast<const VkPipelineViewportStateCreateInfo *>(InvalidPointer);
  Info.pMultisampleState =
      static_cast<const VkPipelineMultisampleStateCreateInfo *>(
          InvalidPointer);
  Info.pDepthStencilState =
      static_cast<const VkPipelineDepthStencilStateCreateInfo *>(
          InvalidPointer);
  Info.pColorBlendState =
      static_cast<const VkPipelineColorBlendStateCreateInfo *>(InvalidPointer);

  // No fragment stage either -- matching the real CTS case's own shape
  // (a vertex-only pipeline), and independently exercising
  // `translateColorBlendState`'s pre-existing `!HasFragmentStage` path
  // alongside the new static-discard one.
  Info.stageCount = 1;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}


TEST_F(GraphicsPipelineTest, DynamicPrimitiveRestartOverridesStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
  InputAssembly.primitiveRestartEnable = VK_TRUE;
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState DynamicState;
  DynamicState.PrimitiveRestartEnable = false;
  EXPECT_FALSE(Graphics->buildExecutorPipeline(DynamicState)
                   .getPrimitiveRestartEnable());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H74) Specialization constants: `compileGraphicsStage` now
/// patches a graphics stage's real `VkSpecializationInfo` overrides
/// directly onto its shader module's raw SPIR-V words before
/// deserialization (mirroring the compute path's own
/// `compileComputePipeline`), instead of unconditionally rejecting any
/// stage that supplies one. Uses a fragment shader whose `SpecId 0` spec
/// constant scales its output color, overriding it to a non-default
/// value: this only proves the override reached compilation
/// successfully (pipeline creation no longer fails), not that the
/// resulting pixels are correct -- see `SpecializationPatchTest.cpp` for
/// coverage of the raw patching logic itself.
TEST_F(GraphicsPipelineTest, TranslatesGraphicsStageSpecializationConstants) {
  constexpr llvm::StringLiteral SpecConstantFragmentSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Output>
  spirv.SpecConstant @kMul spec_id(0) = 1.0 : f32
  spirv.func @main() -> () "None" {
    %one = spirv.Constant 1.0 : f32
    %mul = spirv.mlir.referenceof @kMul : f32
    %c = spirv.CompositeConstruct %mul, %one, %one, %one : (f32, f32, f32, f32) -> vector<4xf32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %p, %c : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir";
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(SpecConstantFragmentSource);

  float OverrideValue = 0.5f;
  VkSpecializationMapEntry MapEntry{/*constantID=*/0, /*offset=*/0,
                                    /*size=*/sizeof(float)};
  VkSpecializationInfo SpecInfo{};
  SpecInfo.mapEntryCount = 1;
  SpecInfo.pMapEntries = &MapEntry;
  SpecInfo.dataSize = sizeof(float);
  SpecInfo.pData = &OverrideValue;

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Stages[1].pSpecializationInfo = &SpecInfo;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H88) A mesh entry declaring its workgroup size via
/// `LocalSizeId` must resolve its *specialization-overridden* group size
/// (not its module-declared default, and not a silent `{1, 1, 1}`) onto
/// the compiled mesh stage: `compileGraphicsStage` (`GraphicsPipeline.cpp`)
/// previously never resolved or stamped `hlsl.numthreads` for a mesh/task
/// entry at all (only `ConvertSPIRVToLLVMPass` did, and only from a plain
/// `LocalSize` literal), so every `LocalSizeId`-only mesh/task entry
/// reached the CPU target with no `hlsl.numthreads` attribute, and
/// `CompiledStage::getGroupSize()` (backed by `ResourceInfo.cpp`'s
/// `getThreadGroupSize`, which defaults to `{1, 1, 1}` when the attribute
/// is absent) silently reported the wrong group size -- the real
/// `dEQP-VK.mesh_shader.ext.misc.local_size_id_mesh` failure this
/// milestone fixed.
TEST_F(GraphicsPipelineTest,
       MeshStageResolvesLocalSizeIdGroupSizeWithOverrides) {
  VkShaderModule Mesh = createModule(MeshLocalSizeIdSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  const std::array<uint32_t, 3> OverrideSize{8u, 2u, 1u};
  const VkSpecializationMapEntry MapEntries[3] = {
      {/*constantID=*/20, /*offset=*/0 * sizeof(uint32_t), sizeof(uint32_t)},
      {/*constantID=*/21, /*offset=*/1 * sizeof(uint32_t), sizeof(uint32_t)},
      {/*constantID=*/22, /*offset=*/2 * sizeof(uint32_t), sizeof(uint32_t)},
  };
  VkSpecializationInfo SpecInfo{};
  SpecInfo.mapEntryCount = 3;
  SpecInfo.pMapEntries = MapEntries;
  SpecInfo.dataSize = sizeof(OverrideSize);
  SpecInfo.pData = OverrideSize.data();

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment);
  MeshStages[0].pSpecializationInfo = &SpecInfo;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  ASSERT_TRUE(Graphics->hasMeshStages());
  EXPECT_EQ(Graphics->meshStage().getGroupSize(), OverrideSize);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// `MeshStageResolvesLocalSizeIdGroupSizeWithOverrides`'s task-stage
/// sibling: a mesh pipeline's task stage gets the same treatment (see
/// this test's own comment for the shared root cause).
TEST_F(GraphicsPipelineTest,
       TaskStageResolvesLocalSizeIdGroupSizeWithOverrides) {
  VkShaderModule Mesh = createModule(MeshSource);
  VkShaderModule Task = createModule(TaskLocalSizeIdSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  const std::array<uint32_t, 3> OverrideSize{4u, 4u, 1u};
  const VkSpecializationMapEntry MapEntries[3] = {
      {/*constantID=*/10, /*offset=*/0 * sizeof(uint32_t), sizeof(uint32_t)},
      {/*constantID=*/11, /*offset=*/1 * sizeof(uint32_t), sizeof(uint32_t)},
      {/*constantID=*/12, /*offset=*/2 * sizeof(uint32_t), sizeof(uint32_t)},
  };
  VkSpecializationInfo SpecInfo{};
  SpecInfo.mapEntryCount = 3;
  SpecInfo.pMapEntries = MapEntries;
  SpecInfo.dataSize = sizeof(OverrideSize);
  SpecInfo.pData = OverrideSize.data();

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment, Task);
  // `makeMeshCreateInfo` places the task stage first when present.
  MeshStages[0].pSpecializationInfo = &SpecInfo;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  ASSERT_TRUE(Graphics->hasTaskStage());
  EXPECT_EQ(Graphics->taskStage().getGroupSize(), OverrideSize);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Task, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

// Roadmap H3: `maxViewports` (`MaxViewportCount`, 16) is the real limit now;
// a pipeline declaring an in-range viewport/scissor count > 1 must succeed
// and the executor pipeline must carry that many viewport/scissor entries.
TEST_F(GraphicsPipelineTest, AcceptsMultipleViewportsAndScissors) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipeline Pipe = VK_NULL_HANDLE;

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  std::array<VkViewport, 4> Viewports = {{
      {0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f},
      {4.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f},
      {0.0f, 4.0f, 4.0f, 4.0f, 0.0f, 1.0f},
      {4.0f, 4.0f, 4.0f, 4.0f, 0.0f, 1.0f},
  }};
  std::array<VkRect2D, 4> Scissors = {{
      {{0, 0}, {4, 4}},
      {{4, 0}, {4, 4}},
      {{0, 4}, {4, 4}},
      {{4, 4}, {4, 4}},
  }};
  ViewportState.viewportCount = static_cast<uint32_t>(Viewports.size());
  ViewportState.pViewports = Viewports.data();
  ViewportState.scissorCount = static_cast<uint32_t>(Scissors.size());
  ViewportState.pScissors = Scissors.data();

  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  EXPECT_EQ(Graphics->resolveViewport(Dynamic).size(), Viewports.size());
  EXPECT_EQ(Graphics->resolveScissor(Dynamic).size(), Scissors.size());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

// Roadmap H3: a viewport/scissor count beyond `maxViewports`
// (`MaxViewportCount`, 16) must still be rejected at pipeline creation.
TEST_F(GraphicsPipelineTest, RejectsTooManyViewports) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipeline Pipe = VK_NULL_HANDLE;

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  std::vector<VkViewport> Viewports(
      MaxViewportCount + 1, VkViewport{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f});
  std::vector<VkRect2D> Scissors(MaxViewportCount + 1,
                                 VkRect2D{{0, 0}, {4, 4}});
  ViewportState.viewportCount = static_cast<uint32_t>(Viewports.size());
  ViewportState.pViewports = Viewports.data();
  ViewportState.scissorCount = static_cast<uint32_t>(Scissors.size());
  ViewportState.pScissors = Scissors.data();

  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

TEST_F(GraphicsPipelineTest, AcceptsPrimitiveRestartOnTriangleStrip) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
  InputAssembly.primitiveRestartEnable = VK_TRUE;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  feme::graphics::GraphicsPipeline Executor =
      Graphics->buildExecutorPipeline(Dynamic);
  EXPECT_TRUE(Executor.getPrimitiveRestartEnable());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// `VK_CULL_MODE_FRONT_AND_BACK` is a legal `VkCullModeFlags` value (it
/// culls every primitive of the pipeline's topology, "no representation
/// for it" no longer describes this executor -- see
/// `feme::graphics::CullMode::FrontAndBack`), so pipeline creation must
/// accept it rather than fail.
TEST_F(GraphicsPipelineTest, AcceptsFrontAndBackCulling) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.cullMode = VK_CULL_MODE_FRONT_AND_BACK;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  EXPECT_EQ(Graphics->buildExecutorPipeline(DynamicGraphicsState{})
                .getRasterState()
                .Cull,
            feme::graphics::CullMode::FrontAndBack);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap C4c) `VK_DYNAMIC_STATE_CULL_MODE`/`VK_DYNAMIC_STATE_FRONT_FACE`:
/// a pipeline may now declare either dynamic, and `buildExecutorPipeline`
/// must then read the per-draw snapshot rather than this pipeline's own
/// (here, deliberately mismatched) creation-time value.
TEST_F(GraphicsPipelineTest, DynamicCullModeAndFrontFaceOverrideStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.cullMode = VK_CULL_MODE_BACK_BIT;
  Raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
  VkDynamicState DynStates[2] = {VK_DYNAMIC_STATE_CULL_MODE,
                                 VK_DYNAMIC_STATE_FRONT_FACE};
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 2;
  DynamicInfo.pDynamicStates = DynStates;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  Dynamic.Cull = feme::graphics::CullMode::FrontAndBack;
  Dynamic.Front = feme::graphics::FrontFace::CounterClockwise;
  feme::graphics::RasterState Resolved =
      Graphics->buildExecutorPipeline(Dynamic).getRasterState();
  EXPECT_EQ(Resolved.Cull, feme::graphics::CullMode::FrontAndBack);
  EXPECT_EQ(Resolved.Front, feme::graphics::FrontFace::CounterClockwise);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap F5) `VkPipelineRasterizationLineStateCreateInfoKHR`, chained
/// from `pRasterizationState->pNext`, sets the line style/width/stipple
/// state `RasterState` now carries.
TEST_F(GraphicsPipelineTest, TranslatesLineRasterizationState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.lineWidth = 3.0f;
  VkPipelineRasterizationLineStateCreateInfoKHR LineState{};
  LineState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR;
  LineState.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_BRESENHAM_KHR;
  LineState.stippledLineEnable = VK_TRUE;
  LineState.lineStippleFactor = 3;
  LineState.lineStipplePattern = 0x00FF;
  Raster.pNext = &LineState;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::RasterState Resolved =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{}).getRasterState();
  EXPECT_EQ(Resolved.LineMode,
            feme::graphics::LineRasterizationMode::Bresenham);
  EXPECT_EQ(Resolved.LineWidth, 3.0f);
  EXPECT_TRUE(Resolved.StippledLineEnable);
  EXPECT_EQ(Resolved.StippleFactor, 3u);
  EXPECT_EQ(Resolved.StipplePattern, 0x00FFu);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H21b) `VkPipelineRasterizationStateStreamCreateInfoEXT`,
/// chained from `pRasterizationState->pNext` alongside
/// `VkPipelineRasterizationLineStateCreateInfoKHR` above, sets
/// `RasterState::RasterizationStream` -- both structs must be recognized
/// in the same chain independently of each other.
TEST_F(GraphicsPipelineTest, TranslatesRasterizationStateStream) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipelineRasterizationStateStreamCreateInfoEXT StreamState{};
  StreamState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT;
  StreamState.rasterizationStream = 2;
  Raster.pNext = &StreamState;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::RasterState Resolved =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{}).getRasterState();
  EXPECT_EQ(Resolved.RasterizationStream, 2u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H7c) `fillModeNonSolid`: `VK_POLYGON_MODE_LINE`/`_POINT` are
/// now accepted and translated to `RasterState::Polygon`, instead of
/// unconditionally rejecting any non-`FILL` mode.
TEST_F(GraphicsPipelineTest, TranslatesNonFillPolygonModes) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.polygonMode = VK_POLYGON_MODE_LINE;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);
  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  EXPECT_EQ(Graphics->buildExecutorPipeline(DynamicGraphicsState{})
                .getRasterState()
                .Polygon,
            feme::graphics::PolygonMode::Line);
  vkDestroyPipeline(Device, Pipe, nullptr);

  Info = makeCreateInfo(Vertex, Fragment);
  Raster.polygonMode = VK_POLYGON_MODE_POINT;
  Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);
  Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  EXPECT_EQ(Graphics->buildExecutorPipeline(DynamicGraphicsState{})
                .getRasterState()
                .Polygon,
            feme::graphics::PolygonMode::Point);
  vkDestroyPipeline(Device, Pipe, nullptr);

  // An unrecognized `VkPolygonMode` (`VK_NV_fill_rectangle`'s own value,
  // never advertised) is still rejected.
  Info = makeCreateInfo(Vertex, Fragment);
  Raster.polygonMode = VK_POLYGON_MODE_FILL_RECTANGLE_NV;
  Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H7d) `depthClamp`/`depthBiasClamp`: a pipeline may enable
/// `depthClampEnable`/`depthBiasEnable` and set static bias factors, which
/// `translateRasterState` now accepts (instead of unconditionally
/// rejecting `rasterizerDiscardEnable`, `depthClampEnable`, and
/// `depthBiasEnable` together) and stores on `RasterState`.
TEST_F(GraphicsPipelineTest, TranslatesDepthClampAndBiasState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.depthClampEnable = VK_TRUE;
  Raster.depthBiasEnable = VK_TRUE;
  Raster.depthBiasConstantFactor = 2.0f;
  Raster.depthBiasClamp = 0.5f;
  Raster.depthBiasSlopeFactor = 1.5f;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::RasterState Resolved =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{}).getRasterState();
  EXPECT_TRUE(Resolved.DepthClampEnable);
  EXPECT_TRUE(Resolved.DepthBiasEnable);
  EXPECT_EQ(Resolved.DepthBiasConstantFactor, 2.0f);
  EXPECT_EQ(Resolved.DepthBiasClamp, 0.5f);
  EXPECT_EQ(Resolved.DepthBiasSlopeFactor, 1.5f);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H7f/H7n) `sampleShadingEnable`/`alphaToOneEnable`/
/// `alphaToCoverageEnable` translate into
/// `GraphicsPipeline::getSampleShadingEnable()`/`getAlphaToOneEnable()`/
/// `getAlphaToCoverageEnable()` -- all three now real, unlike the
/// original roadmap H7f text's now-superseded claim that
/// `alphaToCoverageEnable` stayed rejected.
TEST_F(GraphicsPipelineTest, TranslatesSampleShadingAndAlphaToOneState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Multisample.sampleShadingEnable = VK_TRUE;
  Multisample.minSampleShading = 1.0f;
  Multisample.alphaToOneEnable = VK_TRUE;
  Multisample.alphaToCoverageEnable = VK_TRUE;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::GraphicsPipeline Executor =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{});
  EXPECT_TRUE(Executor.getSampleShadingEnable());
  EXPECT_TRUE(Executor.getAlphaToOneEnable());
  EXPECT_TRUE(Executor.getAlphaToCoverageEnable());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H7n) `alphaToCoverageEnable` alone (without the other two
/// `VkPipelineMultisampleStateCreateInfo` fields above) also translates
/// cleanly, and defaults to `false` when left unset.
TEST_F(GraphicsPipelineTest, TranslatesAlphaToCoverageState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Multisample.alphaToCoverageEnable = VK_TRUE;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::GraphicsPipeline Executor =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{});
  EXPECT_TRUE(Executor.getAlphaToCoverageEnable());
  EXPECT_FALSE(Executor.getSampleShadingEnable());
  EXPECT_FALSE(Executor.getAlphaToOneEnable());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (`DynamicLineWidthAndStippleOverrideStaticState`), a pipeline may
/// declare this dynamic and `buildExecutorPipeline` then reads the
/// per-draw snapshot instead of its own (deliberately mismatched)
/// creation-time bias factors.
TEST_F(GraphicsPipelineTest, DynamicDepthBiasOverridesStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.depthBiasEnable = VK_TRUE;
  Raster.depthBiasConstantFactor = 1.0f;
  Raster.depthBiasClamp = 1.0f;
  Raster.depthBiasSlopeFactor = 1.0f;
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_DEPTH_BIAS;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState DynState;
  DynState.DepthBiasConstantFactor = 4.0f;
  DynState.DepthBiasClamp = 3.0f;
  DynState.DepthBiasSlopeFactor = 2.0f;
  feme::graphics::RasterState Resolved =
      Graphics->buildExecutorPipeline(DynState).getRasterState();
  EXPECT_EQ(Resolved.DepthBiasConstantFactor, 4.0f);
  EXPECT_EQ(Resolved.DepthBiasClamp, 3.0f);
  EXPECT_EQ(Resolved.DepthBiasSlopeFactor, 2.0f);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

TEST_F(GraphicsPipelineTest, DynamicDepthBiasEnableOverridesStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.depthBiasEnable = VK_FALSE;
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState DynState;
  DynState.DepthBiasEnable = true;
  EXPECT_TRUE(
      Graphics->buildExecutorPipeline(DynState).getRasterState().DepthBiasEnable);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap ENV6(b)) `dEQP-VK.pipeline.*.extended_dynamic_state.*.depth_bias_
/// enable`'s exact shape: `depthBiasEnable` is created statically `VK_FALSE`
/// but made dynamic (`VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE`), while the
/// constant/clamp/slope factors stay static and nonzero. Those factors must
/// still be captured from `pRasterizationState` at pipeline-creation time --
/// gating that capture on the pipeline's own (here irrelevant) static
/// `depthBiasEnable` value left every such pipeline's factors at zero,
/// silently rasterizing with no bias at all once dynamically enabled.
TEST_F(GraphicsPipelineTest,
       DynamicDepthBiasEnablePreservesStaticFactorsWhenCreatedDisabled) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.depthBiasEnable = VK_FALSE;
  Raster.depthBiasConstantFactor = 2e7f;
  Raster.depthBiasClamp = 0.25f;
  Raster.depthBiasSlopeFactor = 0.0f;
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState DynState;
  DynState.DepthBiasEnable = true;
  feme::graphics::RasterState Resolved =
      Graphics->buildExecutorPipeline(DynState).getRasterState();
  EXPECT_TRUE(Resolved.DepthBiasEnable);
  EXPECT_EQ(Resolved.DepthBiasConstantFactor, 2e7f);
  EXPECT_EQ(Resolved.DepthBiasClamp, 0.25f);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H7d) `depthBounds`: a pipeline may enable
/// `depthBoundsTestEnable` with static `min`/`maxDepthBounds`, which
/// `translateDepthStencilState` now accepts (instead of unconditionally
/// rejecting it) and stores on `DepthState` -- needs a depth attachment in
/// its render target, exactly like the regular depth test.
TEST_F(GraphicsPipelineTest, TranslatesDepthBoundsState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = PassWithDepth;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthBoundsTestEnable = VK_TRUE;
  DepthInfo.minDepthBounds = 0.25f;
  DepthInfo.maxDepthBounds = 0.75f;
  Info.pDepthStencilState = &DepthInfo;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::DepthState Resolved =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{}).getDepthState();
  EXPECT_TRUE(Resolved.BoundsTestEnable);
  EXPECT_EQ(Resolved.MinDepthBounds, 0.25f);
  EXPECT_EQ(Resolved.MaxDepthBounds, 0.75f);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H7d) `VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE`/`_BOUNDS`:
/// like the dynamic depth-test-enable/compare-op states above, a pipeline
/// may declare either or both dynamic and `buildExecutorPipeline` then
/// resolves from the per-draw snapshot instead of the (deliberately
/// mismatched) static state.
TEST_F(GraphicsPipelineTest, DynamicDepthBoundsOverridesStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = PassWithDepth;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthBoundsTestEnable = VK_FALSE;
  DepthInfo.minDepthBounds = 0.0f;
  DepthInfo.maxDepthBounds = 1.0f;
  Info.pDepthStencilState = &DepthInfo;
  VkDynamicState DynStates[2] = {VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
                                 VK_DYNAMIC_STATE_DEPTH_BOUNDS};
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 2;
  DynamicInfo.pDynamicStates = DynStates;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState DynState;
  DynState.DepthBoundsTestEnable = true;
  DynState.MinDepthBounds = 0.1f;
  DynState.MaxDepthBounds = 0.9f;
  feme::graphics::DepthState Resolved =
      Graphics->buildExecutorPipeline(DynState).getDepthState();
  EXPECT_TRUE(Resolved.BoundsTestEnable);
  EXPECT_EQ(Resolved.MinDepthBounds, 0.1f);
  EXPECT_EQ(Resolved.MaxDepthBounds, 0.9f);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap F6) `VkPipelineVertexInputDivisorStateCreateInfo` overrides a
/// per-instance binding's default divisor (1) with an explicit value,
/// recorded on the pipeline's own `VertexInputBinding` for the executor's
/// fetch-index formula to use.
TEST_F(GraphicsPipelineTest, TranslatesVertexAttributeDivisorState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkVertexInputBindingDescription BindingDesc{0, 16,
                                              VK_VERTEX_INPUT_RATE_INSTANCE};
  VertexInput.vertexBindingDescriptionCount = 1;
  VertexInput.pVertexBindingDescriptions = &BindingDesc;
  VkVertexInputBindingDivisorDescription DivisorDesc{/*binding=*/0,
                                                     /*divisor=*/3};
  VkPipelineVertexInputDivisorStateCreateInfo DivisorState{};
  DivisorState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO;
  DivisorState.vertexBindingDivisorCount = 1;
  DivisorState.pVertexBindingDivisors = &DivisorDesc;
  VertexInput.pNext = &DivisorState;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  ASSERT_EQ(Graphics->vertexBindings().size(), 1u);
  EXPECT_EQ(Graphics->vertexBindings()[0].Divisor, 3u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap F6) A divisor of `0` (`vertexAttributeInstanceRateZeroDivisor`)
/// is accepted too: it is not a new mechanism, just this same per-binding
/// field's own degenerate value.
TEST_F(GraphicsPipelineTest, AcceptsZeroVertexAttributeDivisor) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkVertexInputBindingDescription BindingDesc{0, 16,
                                              VK_VERTEX_INPUT_RATE_INSTANCE};
  VertexInput.vertexBindingDescriptionCount = 1;
  VertexInput.pVertexBindingDescriptions = &BindingDesc;
  VkVertexInputBindingDivisorDescription DivisorDesc{/*binding=*/0,
                                                     /*divisor=*/0};
  VkPipelineVertexInputDivisorStateCreateInfo DivisorState{};
  DivisorState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO;
  DivisorState.vertexBindingDivisorCount = 1;
  DivisorState.pVertexBindingDivisors = &DivisorDesc;
  VertexInput.pNext = &DivisorState;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  ASSERT_EQ(Graphics->vertexBindings().size(), 1u);
  EXPECT_EQ(Graphics->vertexBindings()[0].Divisor, 0u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap F6) A `VkVertexInputBindingDivisorDescription` naming a binding
/// the pipeline never declared, or one declared
/// `VK_VERTEX_INPUT_RATE_VERTEX` (the divisor only ever applies to a
/// per-instance binding), or a divisor exceeding `maxVertexAttribDivisor`,
/// is rejected at creation rather than silently ignored or clamped.
TEST_F(GraphicsPipelineTest, RejectsInvalidVertexAttributeDivisorState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipeline Pipe = VK_NULL_HANDLE;

  // Names a binding the pipeline does not declare.
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkVertexInputBindingDescription BindingDesc{0, 16,
                                              VK_VERTEX_INPUT_RATE_INSTANCE};
  VertexInput.vertexBindingDescriptionCount = 1;
  VertexInput.pVertexBindingDescriptions = &BindingDesc;
  VkVertexInputBindingDivisorDescription BadBinding{/*binding=*/1,
                                                    /*divisor=*/2};
  VkPipelineVertexInputDivisorStateCreateInfo DivisorState{};
  DivisorState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO;
  DivisorState.vertexBindingDivisorCount = 1;
  DivisorState.pVertexBindingDivisors = &BadBinding;
  VertexInput.pNext = &DivisorState;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);

  // Names a `VK_VERTEX_INPUT_RATE_VERTEX` binding.
  Info = makeCreateInfo(Vertex, Fragment);
  VkVertexInputBindingDescription VertexRateBinding{
      0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
  VertexInput.vertexBindingDescriptionCount = 1;
  VertexInput.pVertexBindingDescriptions = &VertexRateBinding;
  VkVertexInputBindingDivisorDescription WrongRate{/*binding=*/0,
                                                   /*divisor=*/2};
  DivisorState.pVertexBindingDivisors = &WrongRate;
  VertexInput.pNext = &DivisorState;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// STIPPLE_KHR`: a pipeline may declare either dynamic, and
/// `buildExecutorPipeline` must then read the per-draw snapshot rather
/// than this pipeline's own (deliberately mismatched) creation-time
/// value.
TEST_F(GraphicsPipelineTest, DynamicLineWidthAndStippleOverrideStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.lineWidth = 1.0f;
  VkPipelineRasterizationLineStateCreateInfoKHR LineState{};
  LineState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR;
  LineState.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_KHR;
  LineState.stippledLineEnable = VK_TRUE;
  LineState.lineStippleFactor = 1;
  LineState.lineStipplePattern = 0x0001;
  Raster.pNext = &LineState;
  VkDynamicState DynStates[2] = {VK_DYNAMIC_STATE_LINE_WIDTH,
                                 VK_DYNAMIC_STATE_LINE_STIPPLE_KHR};
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 2;
  DynamicInfo.pDynamicStates = DynStates;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  Dynamic.LineWidth = 5.0f;
  Dynamic.StippleFactor = 7;
  Dynamic.StipplePattern = 0xABCD;
  feme::graphics::RasterState Resolved =
      Graphics->buildExecutorPipeline(Dynamic).getRasterState();
  EXPECT_EQ(Resolved.LineWidth, 5.0f);
  EXPECT_EQ(Resolved.StippleFactor, 7u);
  EXPECT_EQ(Resolved.StipplePattern, 0xABCDu);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29j) Per the Vulkan spec ("If there is no depth attachment
/// then the depth test is skipped."), a pipeline declaring
/// `VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE` dynamic (so its own static
/// `depthTestEnable`/`depthWriteEnable` are irrelevant) is *not* rejected
/// just because its render target has no depth attachment -- the dynamic
/// test is simply a no-op whenever it is actually enabled at draw time.
/// Originally rejected outright at pipeline-creation time, which was
/// stricter than the spec allows (see also `AcceptsDepthTestWithNo
/// DepthAttachment` below for the equivalent *static* shape, both
/// discovered via `dEQP-VK.pipeline.pipeline_library.graphics_library.
/// misc.bind_null_descriptor_set.*`/`misc.other.null_descriptor_set_in_
/// monolithic_pipeline`, neither of which is graphics-pipeline-library-
/// specific despite the roadmap row that reported it).
TEST_F(GraphicsPipelineTest, DynamicDepthTestEnableToleratesNoDepthAttachment) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;
  // `Info.renderPass` (set by `makeCreateInfo`) is the fixture's
  // depth-less `Pass`.

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L417) `needsDepthAttachment`'s draw-time dynamic-state
/// consultation is now moot: `CommandBuffer.cpp`'s `resolveDrawAttachments`
/// no longer rejects a depth-less render target at all (depth
/// test/write/bounds-test against no bound depth attachment is legal per
/// the Vulkan spec, mirroring the stencil case -- see `L417`/`L394` and
/// `ExecutorTest.DepthTestEnabledToleratesNoBoundDepthAttachment`), so the
/// now-dead `needsDepthAttachment` helper this test used to exercise was
/// removed along with it.

/// (roadmap H29j) The equivalent *static* shape: `depthTestEnable`/
/// `depthWriteEnable` both statically `VK_TRUE` (no dynamic state at all)
/// against a render target with no depth attachment must likewise be
/// accepted -- and the resolved depth state must come out fully disabled,
/// confirming the pipeline behaves as if depth testing/writes were never
/// requested rather than merely being accepted-but-still-somehow-armed.
/// Exactly the shape `PipelineLibraryMiscTestInstance::
/// runNullDescriptorSet()`/`...InMonolithicPipeline()`
/// (`vktPipelineLibraryTests.cpp`) both build via their shared
/// `updatePostRasterization(..., /*enableDepth=*/true)` default, against a
/// render pass with only a color attachment.
TEST_F(GraphicsPipelineTest, AcceptsDepthTestWithNoDepthAttachment) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;
  // `Info.renderPass` (set by `makeCreateInfo`) is the fixture's
  // depth-less `Pass`.

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::DepthState Resolved =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{}).getDepthState();
  EXPECT_FALSE(Resolved.TestEnable);
  EXPECT_FALSE(Resolved.WriteEnable);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap K6) Regression test for a `PipelineRenderTargets::DepthStencil`
/// conflation bug found via `dEQP-VK.renderpasses.*.depth_stencil_resolve.*
/// .depth_zero_stencil_zero_testing_stencil` once `VK_KHR_depth_stencil_
/// resolve` landed: a dynamic-rendering pipeline may declare only a
/// `stencilAttachmentFormat` (leaving `depthAttachmentFormat` `UNDEFINED`)
/// even against a combined depth+stencil format that *does* have a depth
/// aspect -- that must still disable the depth test exactly like
/// `AcceptsDepthTestWithNoDepthAttachment` above, the same way a genuinely
/// depth-less render target does, rather than wrongly concluding "depth is
/// declared too" just because the shared format happens to support it.
TEST_F(GraphicsPipelineTest,
       StencilOnlyDynamicRenderingDisablesDepthTestForCombinedFormat) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;
  // `D24_UNORM_S8_UINT` has both aspects, but only `stencilAttachmentFormat`
  // is declared here -- `depthAttachmentFormat` stays `VK_FORMAT_UNDEFINED`,
  // meaning no depth attachment will actually be bound at draw time.
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.stencilAttachmentFormat = VK_FORMAT_D24_UNORM_S8_UINT;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::DepthState Resolved =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{}).getDepthState();
  EXPECT_FALSE(Resolved.TestEnable);
  EXPECT_FALSE(Resolved.WriteEnable);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap K6) The classic-render-pass equivalent of the test above: a
/// subpass's depth/stencil attachment reference names exactly one format
/// for *both* aspects (unlike dynamic rendering's independently-settable
/// fields), so a pure stencil-only format (`S8_UINT`, no depth aspect at
/// all) must likewise disable the depth test, matching
/// `dEQP-VK.renderpasses.renderpass2.depth_stencil_resolve.*.s8_uint.*
/// depth_zero_stencil_zero_testing_stencil`, which creates exactly this
/// pipeline shape (`depthTestEnable = VK_TRUE` unconditionally) against a
/// pure-stencil subpass attachment.
TEST_F(GraphicsPipelineTest, StencilOnlyRenderPassDisablesDepthTest) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkAttachmentDescription StencilOnlyAttachment{};
  StencilOnlyAttachment.format = VK_FORMAT_S8_UINT;
  StencilOnlyAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
  StencilOnlyAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  StencilOnlyAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkAttachmentReference StencilOnlyRef{
      0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkSubpassDescription StencilOnlySubpass{};
  StencilOnlySubpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  StencilOnlySubpass.colorAttachmentCount = 0;
  StencilOnlySubpass.pDepthStencilAttachment = &StencilOnlyRef;
  VkRenderPassCreateInfo StencilOnlyPassInfo{};
  StencilOnlyPassInfo.attachmentCount = 1;
  StencilOnlyPassInfo.pAttachments = &StencilOnlyAttachment;
  StencilOnlyPassInfo.subpassCount = 1;
  StencilOnlyPassInfo.pSubpasses = &StencilOnlySubpass;
  VkRenderPass StencilOnlyPass = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateRenderPass(Device, &StencilOnlyPassInfo, nullptr,
                                &StencilOnlyPass),
            VK_SUCCESS);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = StencilOnlyPass;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  feme::graphics::DepthState Resolved =
      Graphics->buildExecutorPipeline(DynamicGraphicsState{}).getDepthState();
  EXPECT_FALSE(Resolved.TestEnable);
  EXPECT_FALSE(Resolved.WriteEnable);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyRenderPass(Device, StencilOnlyPass, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// The same three dynamic states, this time over `PassWithDepth`: creation
/// succeeds despite a static depth-stencil state with the test disabled
/// (and, deliberately, `depthCompareOp` left at its zero-initialized
/// `VK_COMPARE_OP_NEVER`, which `translateDepthStencilState` never even
/// looks at while `DynamicStateDepthCompareOp` is set), and
/// `buildExecutorPipeline` resolves depth state from the per-draw snapshot.
TEST_F(GraphicsPipelineTest, DynamicDepthStateOverridesStaticState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = PassWithDepth;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  Info.pDepthStencilState = &DepthInfo;
  VkDynamicState DynStates[3] = {VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                                 VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                 VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 3;
  DynamicInfo.pDynamicStates = DynStates;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  Dynamic.DepthTestEnable = true;
  Dynamic.DepthWriteEnable = true;
  Dynamic.DepthCompare = feme::graphics::CompareOp::Greater;
  feme::graphics::DepthState Resolved =
      Graphics->buildExecutorPipeline(Dynamic).getDepthState();
  EXPECT_TRUE(Resolved.TestEnable);
  EXPECT_TRUE(Resolved.WriteEnable);
  EXPECT_EQ(Resolved.Compare, feme::graphics::CompareOp::Greater);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap C4c) `VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE`/`_STENCIL_OP`: a
/// depth-less-but-stencil-attached render target is enough (stencil
/// testing needs its own `S8_UINT` attachment, not a depth one), and a
/// pipeline created with stencil testing statically disabled still
/// resolves the dynamically-enabled test and its ops.
TEST_F(GraphicsPipelineTest, DynamicStencilStateOverridesStaticState) {
  // A render pass with an `S8_UINT`-only depth-stencil attachment (see
  // `isSupportedStencilAttachmentFormat`), distinct from the fixture's own
  // `PassWithDepth` (`D32_SFLOAT`, which has no stencil aspect at all).
  VkAttachmentDescription Attachment{};
  Attachment.format = VK_FORMAT_R8G8B8A8_UNORM;
  Attachment.samples = VK_SAMPLE_COUNT_1_BIT;
  Attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  Attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkAttachmentDescription StencilAttachment{};
  StencilAttachment.format = VK_FORMAT_S8_UINT;
  StencilAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
  StencilAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  StencilAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkAttachmentDescription Attachments[2] = {Attachment, StencilAttachment};
  VkAttachmentReference ColorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference StencilRef{
      1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkSubpassDescription Subpass{};
  Subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  Subpass.colorAttachmentCount = 1;
  Subpass.pColorAttachments = &ColorRef;
  Subpass.pDepthStencilAttachment = &StencilRef;
  VkRenderPassCreateInfo PassInfo{};
  PassInfo.attachmentCount = 2;
  PassInfo.pAttachments = Attachments;
  PassInfo.subpassCount = 1;
  PassInfo.pSubpasses = &Subpass;
  VkRenderPass PassWithStencil = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateRenderPass(Device, &PassInfo, nullptr, &PassWithStencil),
            VK_SUCCESS);

  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = PassWithStencil;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  Info.pDepthStencilState = &DepthInfo;
  VkDynamicState DynStates[2] = {VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                                 VK_DYNAMIC_STATE_STENCIL_OP};
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 2;
  DynamicInfo.pDynamicStates = DynStates;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  Dynamic.StencilTestEnable = true;
  Dynamic.StencilOps[0].FailOp = feme::graphics::StencilOp::Replace;
  Dynamic.StencilOps[0].PassOp = feme::graphics::StencilOp::IncrementClamp;
  Dynamic.StencilOps[0].DepthFailOp = feme::graphics::StencilOp::Zero;
  Dynamic.StencilOps[0].Compare = feme::graphics::CompareOp::Equal;
  feme::graphics::StencilState Resolved =
      Graphics->buildExecutorPipeline(Dynamic).getStencilState();
  EXPECT_TRUE(Resolved.TestEnable);
  EXPECT_EQ(Resolved.Front.FailOp, feme::graphics::StencilOp::Replace);
  EXPECT_EQ(Resolved.Front.PassOp, feme::graphics::StencilOp::IncrementClamp);
  EXPECT_EQ(Resolved.Front.DepthFailOp, feme::graphics::StencilOp::Zero);
  EXPECT_EQ(Resolved.Front.Compare, feme::graphics::CompareOp::Equal);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyRenderPass(Device, PassWithStencil, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap C4c) `VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT`/`_SCISSOR_WITH_
/// COUNT`: the same effective dynamic state as `VIEWPORT`/`SCISSOR`, so a
/// pipeline may declare `viewportCount`/`scissorCount` as anything (even
/// `0`, as here) once either "with count" state makes that field ignored,
/// and `resolveViewport`/`resolveScissor` still read the per-draw snapshot.
TEST_F(GraphicsPipelineTest, ViewportWithCountIsTheSameDynamicStateAsViewport) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  ViewportState.viewportCount = 0;
  ViewportState.pViewports = nullptr;
  ViewportState.scissorCount = 0;
  ViewportState.pScissors = nullptr;
  VkDynamicState DynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT,
                                 VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT};
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 2;
  DynamicInfo.pDynamicStates = DynStates;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dynamic;
  Dynamic.Viewports[0] =
      feme::graphics::ViewportState{1.0f, 2.0f, 8.0f, 8.0f, 0.0f, 1.0f};
  Dynamic.Scissors[0] = feme::graphics::ScissorRect{0, 0, 8, 8};
  EXPECT_EQ(Graphics->resolveViewport(Dynamic)[0].Width, 8.0f);
  EXPECT_EQ(Graphics->resolveScissor(Dynamic)[0].Width, 8u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap C4c) `VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY`, restricted to the
/// triangle class this executor implements: a pipeline created with
/// `TriangleList` may resolve to `TriangleStrip` at draw time (still the
/// same class), and an out-of-class dynamic value (a defensive case no
/// conformant caller reaches, per `DynamicGraphicsState::Topology`'s own
/// comment) falls back to the pipeline's own static topology rather than
/// resolving to something unspecified.
TEST_F(GraphicsPipelineTest,
       DynamicPrimitiveTopologySwitchesWithinTriangleClass) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  ASSERT_NE(Pipe, VK_NULL_HANDLE);

  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  DynamicGraphicsState Dyn;
  Dyn.Topology = feme::graphics::PrimitiveTopology::TriangleStrip;
  EXPECT_EQ(Graphics->buildExecutorPipeline(Dyn).getTopology(),
            feme::graphics::PrimitiveTopology::TriangleStrip);

  // The defensive fallback: an unmapped dynamic value (`nullopt`) resolves
  // to the pipeline's own static topology (`TriangleList`, per
  // `makeCreateInfo`) instead.
  DynamicGraphicsState Fallback;
  EXPECT_EQ(Graphics->buildExecutorPipeline(Fallback).getTopology(),
            feme::graphics::PrimitiveTopology::TriangleList);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// A fragment stage writing no `SV_Target0` at all is legal per the
/// Vulkan spec's own fragment-output-interface rules (an unwritten
/// declared color-attachment location simply keeps its prior content, not
/// an error) -- `GraphicsPipeline.cpp`'s own `validateStageInterfaces`
/// already relaxed this exact check to match the spec (roadmap H11: "an
/// unwritten declared location simply keeps its prior content, not an
/// error"). This test's name/original assertion predates that relaxation
/// and had been accidentally still passing for the wrong reason ever
/// since: a fragment entry with a completely empty body (no stage-IO
/// globals, no stage ops at all) never got a `!feme.signature` attached
/// (`CanonicalizeStage.cpp`'s own discovery loop only ran the
/// `dxil::setEntrySignature` call when it found at least one real
/// stage-IO global), so pipeline creation failed at
/// `feme::cpu::FragmentWrapperPass`'s own "requires attached
/// feme.signature metadata" crash before ever reaching the
/// (already-relaxed) missing-output check this test's docstring
/// describes. `L131`'s fix (attaching an empty signature to a
/// Vertex/Fragment entry with no stage-IO globals, mirroring the
/// Geometry/Mesh precedent) closes that crash, so creation now correctly
/// succeeds, matching H11's own established, spec-accurate behavior.
TEST_F(GraphicsPipelineTest, AcceptsFragmentWithNoOutputAtAll) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir");
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_SUCCESS);

  if (Pipe != VK_NULL_HANDLE)
    vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H7t) A fragment stage's `SV_Target0` output may legally have
/// fewer than 4 components (e.g. a `vec3`, discovered via a real
/// `dEQP-VK.pipeline.monolithic.multisample.alpha_to_coverage_unused_attachment.*`
/// re-run whose real attachment writes exactly this shape) -- the missing
/// trailing components are simply never written by the shader and read
/// back as their SPIR-V/GLSL-defined identity value at draw time
/// (`Executor.cpp`'s `readFragmentColor`), not a creation-time error.
TEST_F(GraphicsPipelineTest, AcceptsFragmentOutputNarrowerThan4Components) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<3xf32>, Output>
  spirv.func @main() -> () "None" {
    %c = spirv.Constant dense<[0.0, 1.0, 0.0]> : vector<3xf32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<3xf32>, Output>
    spirv.Store "Output" %p, %c : vector<3xf32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir");
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_NE(Pipe, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap H11) A fragment stage need not declare an output at every
/// location a pipeline's own (real, non-`VK_ATTACHMENT_UNUSED`) color
/// attachment format occupies -- simply never writing a location is legal
/// per the Vulkan spec's fragment-output-interface rules (the attachment
/// keeps whatever it already held), not a pipeline-creation-time error.
/// CTS's own `dEQP-VK.renderpasses.*.unused_clear_attachments.*` family (and
/// several `sampleread`/`load_store_op_none` siblings) shares one pipeline
/// across many draws, each binding a different subset of that pipeline's
/// own declared attachments, with a fragment stage that only ever declares
/// an output for the locations *some* draw plans to use.
TEST_F(GraphicsPipelineTest,
      AcceptsFragmentStageNotWritingEveryColorAttachmentLocation) {
  VkShaderModule Vertex = createModule(VertexSource);
  // Declares only a location-0 output; a real (`R8G8B8A8_UNORM`) location-1
  // color attachment below has no matching fragment output at all.
  VkShaderModule Fragment = createModule(FragmentSource);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  std::array<VkFormat, 2> ColorFormats{VK_FORMAT_R8G8B8A8_UNORM,
                                       VK_FORMAT_R8G8B8A8_UNORM};
  std::array<VkPipelineColorBlendAttachmentState, 2> BlendAttachments{};
  BlendAttachments[0].colorWriteMask = 0xF;
  BlendAttachments[1].colorWriteMask = 0xF;
  Blend.attachmentCount = 2;
  Blend.pAttachments = BlendAttachments.data();
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 2;
  Rendering.pColorAttachmentFormats = ColorFormats.data();
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_NE(Pipe, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// A fragment input at a location no vertex output writes is a mislinked
/// varying; cross-stage interface matching catches it at creation.
TEST_F(GraphicsPipelineTest, RejectsUnmatchedVarying) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @in_var {location = 3 : i32} : !spirv.ptr<vector<4xf32>, Input>
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %ip = spirv.mlir.addressof @in_var : !spirv.ptr<vector<4xf32>, Input>
    %v = spirv.Load "Input" %ip : vector<4xf32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %p, %v : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @in_var, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir");
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L94(i)) `VK_KHR_maintenance4` explicitly permits a fragment
/// input to declare fewer vector components than the vertex output at the
/// same location -- only the fragment's own leading components are read,
/// the vertex stage's trailing ones are simply dropped. Before this fix,
/// `validateStageInterfaces` rejected any component-count difference at
/// all, so a `vec3` vertex output feeding a `vec2` fragment input (the
/// shape `dEQP-VK.pipeline.pipeline_library.interface_matching.
/// vector_length.*` exercises) failed pipeline creation outright.
TEST_F(GraphicsPipelineTest, AcceptsFragmentInputNarrowerThanVertexOutput) {
  VkShaderModule Vertex = createModule(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @pos built_in("Position") : !spirv.ptr<vector<4xf32>, Output>
  spirv.GlobalVariable @varying {location = 0 : i32} : !spirv.ptr<vector<3xf32>, Output>
  spirv.func @main() -> () "None" {
    %p = spirv.Constant dense<[0.0, 0.0, 0.0, 1.0]> : vector<4xf32>
    %posp = spirv.mlir.addressof @pos : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %posp, %p : vector<4xf32>
    %v = spirv.Constant dense<[-5.0, 10.0, 15.0]> : vector<3xf32>
    %vp = spirv.mlir.addressof @varying : !spirv.ptr<vector<3xf32>, Output>
    spirv.Store "Output" %vp, %v : vector<3xf32>
    spirv.Return
  }
  spirv.EntryPoint "Vertex" @main, @pos, @varying
}
)mlir");
  VkShaderModule Fragment = createModule(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @varying {location = 0 : i32} : !spirv.ptr<vector<2xf32>, Input>
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Output>
  spirv.func @main() -> () "None" {
    %vp = spirv.mlir.addressof @varying : !spirv.ptr<vector<2xf32>, Input>
    %v = spirv.Load "Input" %vp : vector<2xf32>
    %z = spirv.Constant 0.0 : f32
    %w = spirv.Constant 1.0 : f32
    %vx = spirv.CompositeExtract %v[0 : i32] : vector<2xf32>
    %vy = spirv.CompositeExtract %v[1 : i32] : vector<2xf32>
    %c = spirv.CompositeConstruct %vx, %vy, %z, %w : (f32, f32, f32, f32) -> vector<4xf32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %p, %c : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @varying, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir");
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_NE(Pipe, VK_NULL_HANDLE);

  if (Pipe != VK_NULL_HANDLE)
    vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// A dynamic-rendering pipeline names its attachment formats through a
/// chained `VkPipelineRenderingCreateInfo` instead of a `VkRenderPass`, and
/// normalizes into exactly the same translated state.
TEST_F(GraphicsPipelineTest, AcceptsDynamicRenderingFormats) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkFormat ColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 1;
  Rendering.pColorAttachmentFormats = &ColorFormat;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe))
                ->colorAttachmentCount(),
            1u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap L498) Omitting *both* `VkRenderPass` and a chained
/// `VkPipelineRenderingCreateInfo` is itself spec-legal, not an error:
/// `dEQP-VK.pipeline.*.misc.no_rendering`'s own shape (CTS's
/// `PipelineNoRenderingTestInstance`), which deliberately creates a
/// pipeline this way, then draws it against zero color attachments via
/// `vkCmdBeginRendering`. Per the real Vulkan-Docs `pipelines.adoc`
/// (`VkPipelineRenderingCreateInfo`'s own description): "If this
/// structure is not specified, and the pipeline does not include a
/// `VkRenderPass`, `viewMask` and `colorAttachmentCount` are `0`, and
/// `depthAttachmentFormat`/`stencilAttachmentFormat` are
/// `VK_FORMAT_UNDEFINED`" -- an implicit all-zero default, not an error.
/// `VUID-VkGraphicsPipelineCreateInfo-dynamicRendering-06576` only
/// requires a non-null `renderPass` when the `dynamicRendering` feature
/// is *disabled* (never the case for this device). Before this fix,
/// `getRenderTargets` hard-rejected this shape with a creation-time
/// error, latching every `misc.no_rendering` draw at
/// `VK_ERROR_INITIALIZATION_FAILED`.
TEST_F(GraphicsPipelineTest, AcceptsNoRenderPassAndNoRenderingCreateInfo) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = nullptr;
  // Matching `misc.no_rendering`'s own shape: zero color blend attachments
  // too, consistent with the implicit all-zero
  // `VkPipelineRenderingCreateInfo` default this fix teaches
  // `getRenderTargets` to synthesize.
  Blend.attachmentCount = 0;
  Blend.pAttachments = nullptr;

  // Before this fix, `getRenderTargets` hard-rejected this shape at
  // creation time with "a graphics pipeline needs either a VkRenderPass
  // or a chained VkPipelineRenderingCreateInfo" instead of treating it as
  // the spec's implicit all-zero default.
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap L379(c)) `VK_FORMAT_UNDEFINED` is a legal, spec-defined way to
/// leave a `pColorAttachmentFormats` slot unused -- CTS's own multisample
/// resolve-mode tests (`dEQP-VK.pipeline.*.ds_resolve_sample_zero*`) fix
/// every `VkPipelineRenderingCreateInfo` to a wider array than the real
/// color attachment count and leave the unused trailing slots
/// `VK_FORMAT_UNDEFINED`, exactly like an unused classic-render-pass
/// subpass color slot (`VK_ATTACHMENT_UNUSED`). Before this fix, the
/// dynamic-rendering color-attachment loop treated any
/// `VK_FORMAT_UNDEFINED` slot as an unrecognized/unsupported format and
/// rejected the whole pipeline with "color attachment N names a format
/// this driver cannot render into", even though the real color
/// attachments (indices before it) are all perfectly valid.
TEST_F(GraphicsPipelineTest,
       AcceptsAnUndefinedTrailingDynamicRenderingColorFormat) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkFormat ColorFormats[4] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED,
                              VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
  std::array<VkPipelineColorBlendAttachmentState, 4> BlendAttachments{};
  for (auto &A : BlendAttachments)
    A.colorWriteMask = 0xF;
  Blend.attachmentCount = 4;
  Blend.pAttachments = BlendAttachments.data();
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 4;
  Rendering.pColorAttachmentFormats = ColorFormats;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe))
                ->colorAttachmentCount(),
            4u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap L387) A multi-subpass classic `VkRenderPass` translated to
/// dynamic rendering (CTS's own `renderpasses.dynamic_rendering.*` shape)
/// gives every subpass's pipeline the same combined, cross-subpass color-
/// attachment list -- here, attachment index 0 (an integer format) and
/// index 1 (`R8G8B8A8_UNORM`) -- even though this particular subpass's
/// fragment shader only ever writes one location. To disambiguate, CTS
/// chains a `VkRenderingAttachmentLocationInfo` onto the pipeline's own
/// create info remapping each attachment index to the fragment-shader
/// output location that actually feeds it (`VK_ATTACHMENT_UNUSED` meaning
/// "this subpass writes nothing for this attachment at all"): here,
/// attachment index 0 is unused by this subpass, and index 1 is fed by the
/// shader's own location-0 output. Before this fix,
/// `validateStageInterfaces` ignored this struct entirely and assumed
/// attachment index == fragment-output location, so it looked up location
/// 0 for the *integer* attachment (index 0) -- finding the shader's real
/// (float) location-0 output, meant for the *other* attachment -- and
/// rejected the pipeline with "fragment stage has no integer output of 1-4
/// components at location 0 (SV_Target0)", exactly the error
/// `dEQP-VK.renderpasses.dynamic_rendering.primary_cmd_buff.suballocation.
/// formats.r16_uint.input.clear.store.draw` hit.
TEST_F(GraphicsPipelineTest,
       AcceptsRemappedColorAttachmentLocationsFromPipelineCreateInfo) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkFormat ColorFormats[2] = {VK_FORMAT_R16_UINT, VK_FORMAT_R8G8B8A8_UNORM};
  std::array<VkPipelineColorBlendAttachmentState, 2> BlendAttachments{};
  for (auto &A : BlendAttachments)
    A.colorWriteMask = 0xF;
  Blend.attachmentCount = 2;
  Blend.pAttachments = BlendAttachments.data();
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 2;
  Rendering.pColorAttachmentFormats = ColorFormats;
  uint32_t Locations[2] = {VK_ATTACHMENT_UNUSED, 0};
  VkRenderingAttachmentLocationInfo LocationInfo{};
  LocationInfo.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO;
  LocationInfo.colorAttachmentCount = 2;
  LocationInfo.pColorAttachmentLocations = Locations;
  LocationInfo.pNext = &Rendering;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &LocationInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe))
                ->colorAttachmentCount(),
            2u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// fragment stage with no color output -- is legal Vulkan
/// (`dEQP-VK.multiview.depth_without_fragment_shader`'s own shape) and must
/// build rather than being rejected for lacking a color attachment.
TEST_F(GraphicsPipelineTest, AcceptsZeroColorAttachments) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(NoColorOutputFragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Blend.attachmentCount = 0;
  Blend.pAttachments = nullptr;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;

  VkFormat DepthFormat = VK_FORMAT_D32_SFLOAT;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 0;
  Rendering.depthAttachmentFormat = DepthFormat;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe))
                ->colorAttachmentCount(),
            0u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap H29l) An integer color attachment (`R8G8B8A8_UINT`) paired with
/// an integer fragment output must build. `validateStageInterfaces` used to
/// hard-code `SignatureComponentType::Float` as the only legal fragment
/// output type at a color location, so this legal pairing -- which
/// `Executor.cpp`'s own draw-time linkage has accepted since roadmap H8p --
/// was rejected at pipeline creation with "fragment stage has no
/// floating-point output of 1-4 components at location 0 (SV_Target0)".
///
/// The CTS shape this row came from is
/// `dEQP-VK.pipeline.pipeline_library.graphics_library.misc.other.
/// view_index_from_device_index_in_all_stages*`, whose fragment stage is
/// `layout(location=0) out uvec4 color;` against a `VK_FORMAT_R8G8B8A8_UINT`
/// attachment. Nothing about it is graphics-pipeline-library-specific: this
/// test builds a plain monolithic pipeline and reproduces it exactly.
TEST_F(GraphicsPipelineTest, AcceptsAnIntegerFragmentOutputForAUintAttachment) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(IntegerFragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkFormat ColorFormat = VK_FORMAT_R8G8B8A8_UINT;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 1;
  Rendering.pColorAttachmentFormats = &ColorFormat;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap H29l) The complement of the test above: an integer fragment
/// output against a *non*-integer (`R8G8B8A8_UNORM`) color attachment is
/// still rejected at creation. Widening the check to be signedness-agnostic
/// between `UInt`/`SInt` must not also make it blind to a real float/integer
/// mismatch, which has no defined reinterpretation.
TEST_F(GraphicsPipelineTest,
       RejectsAnIntegerFragmentOutputForAUnormAttachment) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(IntegerFragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkFormat ColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 1;
  Rendering.pColorAttachmentFormats = &ColorFormat;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H7n: a `VkRenderPass` subpass with zero color attachments (a
/// real depth/stencil-only render, e.g. `dEQP-VK.pipeline.monolithic.
/// multisample.alpha_to_coverage_no_color_attachment.*`'s own
/// `RENDER_TYPE_DEPTHSTENCIL_ONLY`) must derive its render target sample
/// count from the depth/stencil attachment rather than silently staying at
/// the single-sample default (the only place that ever set it, the loop
/// over `Subpass.ColorAttachments`, never executes when that list is
/// empty) -- otherwise a genuinely multisampled depth/stencil-only
/// pipeline is wrongly rejected as "disagreeing" with a render target
/// whose real sample count this code never actually consulted.
TEST_F(GraphicsPipelineTest, AcceptsMultisampledZeroColorRenderPass) {
  VkAttachmentDescription DepthOnlyAttachment{};
  DepthOnlyAttachment.format = VK_FORMAT_D32_SFLOAT;
  DepthOnlyAttachment.samples = VK_SAMPLE_COUNT_4_BIT;
  DepthOnlyAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  DepthOnlyAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkAttachmentReference DepthOnlyRef{
      0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkSubpassDescription DepthOnlySubpass{};
  DepthOnlySubpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  DepthOnlySubpass.colorAttachmentCount = 0;
  DepthOnlySubpass.pDepthStencilAttachment = &DepthOnlyRef;
  VkRenderPassCreateInfo DepthOnlyPassInfo{};
  DepthOnlyPassInfo.attachmentCount = 1;
  DepthOnlyPassInfo.pAttachments = &DepthOnlyAttachment;
  DepthOnlyPassInfo.subpassCount = 1;
  DepthOnlyPassInfo.pSubpasses = &DepthOnlySubpass;
  VkRenderPass DepthOnlyPass = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateRenderPass(Device, &DepthOnlyPassInfo, nullptr, &DepthOnlyPass),
      VK_SUCCESS);

  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(NoColorOutputFragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = DepthOnlyPass;
  Blend.attachmentCount = 0;
  Blend.pAttachments = nullptr;
  Multisample.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe))
                ->colorAttachmentCount(),
            0u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
  vkDestroyRenderPass(Device, DepthOnlyPass, nullptr);
}

/// A subpass with no attachments at all has no attachment sample count to
/// validate against. Its multisample pipeline must use rasterizationSamples,
/// matching the no-attachment Vulkan limit this ICD advertises.
TEST_F(GraphicsPipelineTest, AcceptsMultisampledNoAttachmentRenderPass) {
  VkSubpassDescription Subpass{};
  Subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  VkRenderPassCreateInfo PassInfo{};
  PassInfo.subpassCount = 1;
  PassInfo.pSubpasses = &Subpass;
  VkRenderPass NoAttachmentPass = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateRenderPass(Device, &PassInfo, nullptr, &NoAttachmentPass),
            VK_SUCCESS);

  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = NoAttachmentPass;
  Multisample.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe))
                ->sampleCount(),
            4u);

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
  vkDestroyRenderPass(Device, NoAttachmentPass, nullptr);
}

/// Roadmap H2j: a depth-only pipeline may omit the fragment stage from
/// `pStages` entirely -- distinct from `AcceptsZeroColorAttachments` above
/// (whose fragment stage is present but merely writes no color output) --
/// exactly `dEQP-VK.multiview.depth_without_fragment_shader`'s own shape
/// (`VUID-VkGraphicsPipelineCreateInfo-pStages-06894`/neighbors).
TEST_F(GraphicsPipelineTest, AcceptsMissingFragmentStage) {
  VkShaderModule Vertex = createModule(VertexSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, VK_NULL_HANDLE);
  Info.stageCount = 1;
  Blend.attachmentCount = 0;
  Blend.pAttachments = nullptr;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;

  VkFormat DepthFormat = VK_FORMAT_D32_SFLOAT;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 0;
  Rendering.depthAttachmentFormat = DepthFormat;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  auto *Pipe2 = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  EXPECT_EQ(Pipe2->colorAttachmentCount(), 0u);
  EXPECT_FALSE(Pipe2->hasFragmentStage());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H9a: a pipeline whose render target has one or more color
/// attachments may still legally omit its fragment stage -- per the
/// spec's own "Valid Combinations of Stages for Graphics Pipelines" text,
/// "If a fragment shader is omitted, fragment color outputs have
/// undefined values", with no condition on the color attachment count.
/// Exactly `dEQP-VK.query_pool.statistics_query.*`'s own
/// `VertexShaderTestInstance` `vertexOnlyPipe` shape, which declares one
/// (necessarily unwritten) color attachment via `pColorBlendState` while
/// omitting the fragment stage from `pStages` entirely. Originally
/// rejected outright (`VK_ERROR_INITIALIZATION_FAILED`), which was
/// stricter than the spec allows.
TEST_F(GraphicsPipelineTest, AcceptsMissingFragmentStageWithColorAttachments) {
  VkShaderModule Vertex = createModule(VertexSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, VK_NULL_HANDLE);
  Info.stageCount = 1;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  auto *Pipe2 = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  EXPECT_EQ(Pipe2->colorAttachmentCount(), 1u);
  EXPECT_FALSE(Pipe2->hasFragmentStage());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H2j: when a pipeline has no fragment stage, it has no fragment
/// output interface, so per the Vulkan spec `pColorBlendState` -- including
/// its own `attachmentCount` -- must be entirely ignored rather than
/// validated against the render target's (necessarily empty) color
/// attachments. Exercises exactly the shape real CTS tests build (e.g.
/// `vktMultiViewRenderTests.cpp`'s `depth_without_fragment_shader` case),
/// which hardcodes `attachmentCount = 1` unconditionally even with zero
/// color attachments and no fragment shader.
TEST_F(GraphicsPipelineTest,
       AcceptsMissingFragmentStageWithMismatchedColorBlendState) {
  VkShaderModule Vertex = createModule(VertexSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, VK_NULL_HANDLE);
  Info.stageCount = 1;
  // Deliberately left at the fixture's default of 1, mismatching the zero
  // color attachments below -- this must be ignored, not rejected.
  ASSERT_EQ(Blend.attachmentCount, 1u);
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;

  VkFormat DepthFormat = VK_FORMAT_D32_SFLOAT;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 0;
  Rendering.depthAttachmentFormat = DepthFormat;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  auto *Pipe2 = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  EXPECT_EQ(Pipe2->colorAttachmentCount(), 0u);
  EXPECT_FALSE(Pipe2->hasFragmentStage());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H9a: `VUID-VkGraphicsPipelineCreateInfo-renderPass-07609` only
/// requires `pColorBlendState->attachmentCount` to match the render
/// target's own color attachment count when "the subpass uses color
/// attachments" -- unlike `AcceptsMissingFragmentStageWithMismatchedColor
/// BlendState` above, this pipeline has a real fragment stage (which
/// writes only `gl_FragDepth`, matching the render target's own lack of
/// any color attachment), confirming the same tolerance applies whether or
/// not a fragment stage is present, not only when one is missing entirely.
/// Exactly `dEQP-VK.query_pool.statistics_query.*`'s own
/// `GeometryShaderTestInstance`/`TessellationShaderTestInstance`-family
/// `noColorAttachments` shape, which keeps a real fragment stage while
/// still hardcoding `ColorBlendState(1, &attachmentState)` unconditionally.
TEST_F(GraphicsPipelineTest,
       AcceptsFragmentStageWithMismatchedColorBlendStateAndNoColorAttachments) {
  VkShaderModule Vertex = createModule(VertexSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  VkShaderModule Fragment = createModule(NoColorOutputFragmentSource);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  // Deliberately left at the fixture's default of 1, mismatching the zero
  // color attachments below -- this must be ignored, not rejected, exactly
  // like the fragment-less case above.
  ASSERT_EQ(Blend.attachmentCount, 1u);
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;

  VkFormat DepthFormat = VK_FORMAT_D32_SFLOAT;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 0;
  Rendering.depthAttachmentFormat = DepthFormat;
  Info.renderPass = VK_NULL_HANDLE;
  Info.pNext = &Rendering;

  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Pipe), VK_SUCCESS);
  auto *Pipe2 = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Pipe));
  EXPECT_EQ(Pipe2->colorAttachmentCount(), 0u);
  EXPECT_TRUE(Pipe2->hasFragmentStage());

  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap C1 ("Mandatory formats"): every format
/// `isSupportedColorAttachmentFormat` grants Vulkan 1.2's mandatory
/// `COLOR_ATTACHMENT_BIT | COLOR_ATTACHMENT_BLEND_BIT` status to must build
/// a pipeline the same way `VK_FORMAT_R8G8B8A8_UNORM` already does. Roadmap
/// E5 extends this same acceptance to `VK_KHR_maintenance5`'s two new
/// formats, `A8_UNORM`/`A1B5G5R5_UNORM_PACK16`, which are not mandatory but
/// are `COLOR_ATTACHMENT_BIT | COLOR_ATTACHMENT_BLEND_BIT` capable.
TEST_F(GraphicsPipelineTest, AcceptsMandatoryColorAttachmentFormats) {
  for (VkFormat Format :
       {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT,
        // Roadmap E5: `VK_KHR_maintenance5`'s two new formats.
        VK_FORMAT_A8_UNORM_KHR, VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR}) {
    VkShaderModule Vertex = createModule(VertexSource);
    VkShaderModule Fragment = createModule(FragmentSource);

    VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
    VkPipelineRenderingCreateInfo Rendering{};
    Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    Rendering.colorAttachmentCount = 1;
    Rendering.pColorAttachmentFormats = &Format;
    Info.renderPass = VK_NULL_HANDLE;
    Info.pNext = &Rendering;

    VkPipeline Pipe = VK_NULL_HANDLE;
    EXPECT_EQ(create(Info, Pipe), VK_SUCCESS) << "format " << Format;
    vkDestroyPipeline(Device, Pipe, nullptr);
    vkDestroyShaderModule(Device, Fragment, nullptr);
    vkDestroyShaderModule(Device, Vertex, nullptr);
  }
}

/// An identical `VkGraphicsPipelineCreateInfo` (same SPIR-V, same layout,
/// same fixed-function state) creates a cache hit that shares the compiled
/// stages rather than recompiling them.
TEST_F(GraphicsPipelineTest, CachedPipelineSharesCompiledStages) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipelineCacheCreateInfo CacheInfo{};
  VkPipelineCache Cache = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Cache),
            VK_SUCCESS);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline First = VK_NULL_HANDLE, Second = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, First, Cache), VK_SUCCESS);
  ASSERT_EQ(create(Info, Second, Cache), VK_SUCCESS);

  auto *FirstPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(First));
  auto *SecondPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Second));
  EXPECT_EQ(&FirstPipe->vertexStage(), &SecondPipe->vertexStage());
  EXPECT_EQ(&FirstPipe->fragmentStage(), &SecondPipe->fragmentStage());

  vkDestroyPipeline(Device, First, nullptr);
  vkDestroyPipeline(Device, Second, nullptr);
  vkDestroyPipelineCache(Device, Cache, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L89c: without a `VkPipelineCache`, two otherwise-identical
/// creations must still share one compiled artifact, via the device's
/// implicit cache -- the graphics counterpart of
/// `PipelineCacheTest.NoCacheStillSharesArtifactViaImplicitCache`, and
/// worth rather more here, since a graphics pipeline compiles two or more
/// stages per creation.
TEST_F(GraphicsPipelineTest, NoCacheStillSharesStagesViaImplicitCache) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline First = VK_NULL_HANDLE, Second = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, First), VK_SUCCESS);
  ASSERT_EQ(create(Info, Second), VK_SUCCESS);

  auto *FirstPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(First));
  auto *SecondPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Second));
  EXPECT_EQ(&FirstPipe->vertexStage(), &SecondPipe->vertexStage());

  vkDestroyPipeline(Device, First, nullptr);
  vkDestroyPipeline(Device, Second, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L89c: the implicit cache is keyed by exactly the same
/// `computeGraphicsPipelineCacheKey` an app-supplied cache is, so two
/// creations disagreeing in fixed-function state alone must still compile
/// independent artifacts even with no app cache in play -- the
/// no-app-cache counterpart of `DifferingFixedFunctionStateIsACacheMiss`.
TEST_F(GraphicsPipelineTest, ImplicitCacheDoesNotShareAcrossFixedFunction) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo FrontInfo = makeCreateInfo(Vertex, Fragment);
  VkPipeline Front = VK_NULL_HANDLE;
  ASSERT_EQ(create(FrontInfo, Front), VK_SUCCESS);

  VkGraphicsPipelineCreateInfo BackInfo = makeCreateInfo(Vertex, Fragment);
  auto Raster = *BackInfo.pRasterizationState;
  Raster.cullMode = VK_CULL_MODE_BACK_BIT;
  BackInfo.pRasterizationState = &Raster;
  VkPipeline Back = VK_NULL_HANDLE;
  ASSERT_EQ(create(BackInfo, Back), VK_SUCCESS);

  auto *FrontPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Front));
  auto *BackPipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Back));
  EXPECT_NE(&FrontPipe->vertexStage(), &BackPipe->vertexStage());

  vkDestroyPipeline(Device, Front, nullptr);
  vkDestroyPipeline(Device, Back, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Two pipelines built from the same SPIR-V but disagreeing fixed-function
/// state (here, cull mode) must not share a cache entry: the key covers the
/// whole normalized pipeline description, not only the two stages' bytes.
TEST_F(GraphicsPipelineTest, DifferingFixedFunctionStateIsACacheMiss) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipelineCacheCreateInfo CacheInfo{};
  VkPipelineCache Cache = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Cache),
            VK_SUCCESS);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipeline First = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, First, Cache), VK_SUCCESS);

  Info = makeCreateInfo(Vertex, Fragment);
  Raster.cullMode = VK_CULL_MODE_BACK_BIT;
  VkPipeline Second = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Second, Cache), VK_SUCCESS);

  auto *FirstPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(First));
  auto *SecondPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Second));
  EXPECT_NE(&FirstPipe->vertexStage(), &SecondPipe->vertexStage());

  vkDestroyPipeline(Device, First, nullptr);
  vkDestroyPipeline(Device, Second, nullptr);
  vkDestroyPipelineCache(Device, Cache, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L125(o): two pipelines built from the identical shader module
/// and entry point but disagreeing `VkSpecializationInfo` data must not
/// share a cache entry either -- `compileGraphicsStage` (see
/// `TranslatesGraphicsStageSpecializationConstants` above) really does
/// fold each stage's specialization data into the compiled result, so
/// `computeGraphicsPipelineCacheKey` omitting it (as it originally did)
/// let a second, differently-specialized pipeline silently reuse the
/// first's stale compiled artifact -- the specialization-data counterpart
/// of `DifferingFixedFunctionStateIsACacheMiss` above.
TEST_F(GraphicsPipelineTest, DifferingSpecializationDataIsACacheMiss) {
  constexpr llvm::StringLiteral SpecConstantFragmentSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @color {location = 0 : i32} : !spirv.ptr<vector<4xf32>, Output>
  spirv.SpecConstant @kMul spec_id(0) = 1.0 : f32
  spirv.func @main() -> () "None" {
    %one = spirv.Constant 1.0 : f32
    %mul = spirv.mlir.referenceof @kMul : f32
    %c = spirv.CompositeConstruct %mul, %one, %one, %one : (f32, f32, f32, f32) -> vector<4xf32>
    %p = spirv.mlir.addressof @color : !spirv.ptr<vector<4xf32>, Output>
    spirv.Store "Output" %p, %c : vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "Fragment" @main, @color
  spirv.ExecutionMode @main "OriginUpperLeft"
}
)mlir";
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(SpecConstantFragmentSource);
  VkPipelineCacheCreateInfo CacheInfo{};
  VkPipelineCache Cache = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Cache),
            VK_SUCCESS);

  VkSpecializationMapEntry MapEntry{/*constantID=*/0, /*offset=*/0,
                                    /*size=*/sizeof(float)};

  float FirstValue = 0.25f;
  VkSpecializationInfo FirstSpecInfo{};
  FirstSpecInfo.mapEntryCount = 1;
  FirstSpecInfo.pMapEntries = &MapEntry;
  FirstSpecInfo.dataSize = sizeof(float);
  FirstSpecInfo.pData = &FirstValue;
  VkGraphicsPipelineCreateInfo FirstInfo = makeCreateInfo(Vertex, Fragment);
  Stages[1].pSpecializationInfo = &FirstSpecInfo;
  VkPipeline First = VK_NULL_HANDLE;
  ASSERT_EQ(create(FirstInfo, First, Cache), VK_SUCCESS);

  float SecondValue = 0.75f;
  VkSpecializationInfo SecondSpecInfo{};
  SecondSpecInfo.mapEntryCount = 1;
  SecondSpecInfo.pMapEntries = &MapEntry;
  SecondSpecInfo.dataSize = sizeof(float);
  SecondSpecInfo.pData = &SecondValue;
  VkGraphicsPipelineCreateInfo SecondInfo = makeCreateInfo(Vertex, Fragment);
  Stages[1].pSpecializationInfo = &SecondSpecInfo;
  VkPipeline Second = VK_NULL_HANDLE;
  ASSERT_EQ(create(SecondInfo, Second, Cache), VK_SUCCESS);

  auto *FirstPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(First));
  auto *SecondPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Second));
  EXPECT_NE(&FirstPipe->fragmentStage(), &SecondPipe->fragmentStage());

  vkDestroyPipeline(Device, First, nullptr);
  vkDestroyPipeline(Device, Second, nullptr);
  vkDestroyPipelineCache(Device, Cache, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap E9: `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT`
/// with no cache at all must always report `VK_PIPELINE_COMPILE_REQUIRED`
/// and leave the pipeline null, the same as the compute path (see
/// `PipelineCacheTest.FailOnCompileRequiredWithNoCacheFailsWhenCold`).
TEST_F(GraphicsPipelineTest, FailOnCompileRequiredWithNoCacheAlwaysFails) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;

  VkPipeline Pipeline = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipeline), VK_PIPELINE_COMPILE_REQUIRED);
  EXPECT_EQ(Pipeline, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap E9: with a cache, a first creation carrying the bit misses (the
/// cache starts empty) without populating it; an ordinary creation then
/// compiles and populates it; a third creation with the bit set again now
/// hits and succeeds, reusing the second creation's compiled stages.
TEST_F(GraphicsPipelineTest, FailOnCompileRequiredSucceedsOnceCachePopulated) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipelineCacheCreateInfo CacheInfo{};
  VkPipelineCache Cache = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Cache),
            VK_SUCCESS);

  VkGraphicsPipelineCreateInfo NoCompileInfo = makeCreateInfo(Vertex, Fragment);
  NoCompileInfo.flags =
      VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
  VkPipeline Missed = VK_NULL_HANDLE;
  EXPECT_EQ(create(NoCompileInfo, Missed, Cache), VK_PIPELINE_COMPILE_REQUIRED);
  EXPECT_EQ(Missed, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo NormalInfo = makeCreateInfo(Vertex, Fragment);
  VkPipeline Compiled = VK_NULL_HANDLE;
  ASSERT_EQ(create(NormalInfo, Compiled, Cache), VK_SUCCESS);

  VkGraphicsPipelineCreateInfo HitInfo = makeCreateInfo(Vertex, Fragment);
  HitInfo.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
  VkPipeline Hit = VK_NULL_HANDLE;
  ASSERT_EQ(create(HitInfo, Hit, Cache), VK_SUCCESS);

  auto *CompiledPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Compiled));
  auto *HitPipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Hit));
  EXPECT_EQ(&CompiledPipe->vertexStage(), &HitPipe->vertexStage());

  vkDestroyPipeline(Device, Compiled, nullptr);
  vkDestroyPipeline(Device, Hit, nullptr);
  vkDestroyPipelineCache(Device, Cache, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L241) `VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT`: a batch
/// of pipeline create-infos where an earlier entry fails (here, a cache
/// miss under `FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT`, with no cache
/// supplied at all) must leave every entry from that point onward --
/// including this one -- `VK_NULL_HANDLE`, and the call must return the
/// first failure's own result without attempting the remaining entries at
/// all (a compiling third entry, which would otherwise succeed, is used to
/// confirm this: were it attempted, `Handles[2]` would be non-null).
TEST_F(GraphicsPipelineTest, BatchEarlyReturnOnFailureNullsRemainingHandles) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Infos[3] = {
      makeCreateInfo(Vertex, Fragment), makeCreateInfo(Vertex, Fragment),
      makeCreateInfo(Vertex, Fragment)};
  Infos[0].flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT |
                   VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT;

  VkPipeline Handles[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkResult Result = vkCreateGraphicsPipelines(Device, VK_NULL_HANDLE, 3, Infos,
                                              nullptr, Handles);
  EXPECT_EQ(Result, VK_PIPELINE_COMPILE_REQUIRED);
  EXPECT_EQ(Handles[0], VK_NULL_HANDLE);
  EXPECT_EQ(Handles[1], VK_NULL_HANDLE);
  EXPECT_EQ(Handles[2], VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L241) The same early-return semantics apply when the flags are
/// supplied through `VK_KHR_maintenance5`'s chained
/// `VkPipelineCreateFlags2CreateInfoKHR` rather than the legacy 32-bit
/// `flags` field (which this test zeroes, mirroring how the CTS's own
/// `_maintenance5` batch variants populate their create-infos).
TEST_F(GraphicsPipelineTest,
      BatchEarlyReturnOnFailureHonorsFlags2Maintenance5) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Infos[2] = {makeCreateInfo(Vertex, Fragment),
                                          makeCreateInfo(Vertex, Fragment)};
  VkPipelineCreateFlags2CreateInfoKHR Flags2Info{};
  Flags2Info.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
  Flags2Info.flags =
      VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT |
      VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT;
  Infos[0].flags = 0;
  Infos[0].pNext = &Flags2Info;

  VkPipeline Handles[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkResult Result = vkCreateGraphicsPipelines(Device, VK_NULL_HANDLE, 2, Infos,
                                              nullptr, Handles);
  EXPECT_EQ(Result, VK_PIPELINE_COMPILE_REQUIRED);
  EXPECT_EQ(Handles[0], VK_NULL_HANDLE);
  EXPECT_EQ(Handles[1], VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap F10) `VkPipelineRobustnessCreateInfo` is resolved independently
/// per stage: the vertex stage's own chained struct is honored for the
/// vertex stage, the pipeline-level one is the fragment stage's fallback
/// (it names no struct of its own here), matching the extension's own
/// "scoped to all accesses emanating from the shader code of this shader
/// stage" spec text.
TEST_F(GraphicsPipelineTest, ResolvesPipelineRobustnessPerStage) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkPipelineRobustnessCreateInfo PipelineRobustnessInfo{};
  PipelineRobustnessInfo.sType =
      VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO;
  PipelineRobustnessInfo.images =
      VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED;

  VkPipelineRobustnessCreateInfo VertexRobustnessInfo{};
  VertexRobustnessInfo.sType =
      VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO;
  VertexRobustnessInfo.vertexInputs =
      VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2;

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.pNext = &PipelineRobustnessInfo;
  Stages[0].pNext = &VertexRobustnessInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  EXPECT_EQ(Pipe->vertexRobustness().VertexInputs,
            VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2);
  EXPECT_EQ(Pipe->vertexRobustness().Images,
            VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT);
  EXPECT_EQ(Pipe->fragmentRobustness().Images,
            VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// An out-of-range behavior value in either the pipeline-level or a
/// stage-level `VkPipelineRobustnessCreateInfo` must fail pipeline
/// creation.
TEST_F(GraphicsPipelineTest, RejectsInvalidPipelineRobustnessBehavior) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkPipelineRobustnessCreateInfo Robustness{};
  Robustness.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO;
  Robustness.images = static_cast<VkPipelineRobustnessImageBehavior>(0xFFFF);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Stages[1].pNext = &Robustness;

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Handle, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4b: a real, four-stage `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST`
/// pipeline -- vertex, tessellation-control (splitting into control-point
/// and patch-constant phases at a real SPIR-V-imported
/// `spirv.ControlBarrier`), tessellation-evaluation, and fragment -- must
/// be accepted, and the resulting executor pipeline must carry all three
/// tessellation-stage `CompiledStage`s and the merged `TessellationState`
/// (`patchControlPoints` from the pipeline, `OutputControlPointCount`/
/// `Domain`/`Partitioning`/`OutputPrimitive` from the two stages' own
/// reflection).
TEST_F(GraphicsPipelineTest, AcceptsTessellationStages) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasTessellationStages());
  EXPECT_EQ(Executor.getTopology(),
            feme::graphics::PrimitiveTopology::PatchList);
  EXPECT_EQ(Executor.getTessellationState().InputControlPointCount, 3u);
  EXPECT_EQ(Executor.getTessellationState().OutputControlPointCount, 3u);
  EXPECT_EQ(Executor.getTessellationState().Domain,
            feme::graphics::TessellatorDomain::Triangle);
  EXPECT_EQ(Executor.getTessellationState().Partitioning,
            feme::graphics::TessPartitioning::FractionalOdd);
  EXPECT_EQ(Executor.getTessellationState().OutputPrimitive,
            feme::graphics::TessOutputPrimitive::TriangleCcw);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap H119) An `Isolines`-domain tessellation-evaluation entry that
/// also declares `VertexOrderCcw` (`TessEvalIsolineWithVertexOrderSource`,
/// the real shape glslang always emits) must still merge an
/// `OutputPrimitive` of `Line`, not `TriangleCcw`. Before this row's own
/// fix, `ConvertSPIRVToLLVMPass`'s entry-point-attribute collection wrote
/// `VertexOrderCcw` straight into the same field the isoline-domain
/// default fixup only applied when unset, so a spurious (but ubiquitous
/// in practice) vertex-order mode silently overrode the isoline domain's
/// own always-`Line` output primitive -- the tessellator's own
/// `tessellateIsoline` (`Tessellator.cpp`) only emits line-segment indices
/// when `OutputPrimitive == Line`, so this produced patches with points
/// but no connecting indices at all: a real, rendered-but-invisible
/// (fully culled) primitive, confirmed against several real
/// `dEQP-VK.tessellation.user_defined_io.*.isolines` CTS cases whose
/// entire framebuffer stayed background-colored.
TEST_F(GraphicsPipelineTest, IsolineDomainOutputsLineDespiteVertexOrderMode) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalIsolineWithVertexOrderSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasTessellationStages());
  EXPECT_EQ(Executor.getTessellationState().Domain,
            feme::graphics::TessellatorDomain::Isoline);
  EXPECT_EQ(Executor.getTessellationState().OutputPrimitive,
            feme::graphics::TessOutputPrimitive::Line);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L77: a tessellation-control entry point that declares the full
/// domain-shape execution-mode group itself (`TessControlWithDomainShape
/// Source`), paired with a tessellation-evaluation entry that only
/// duplicates `Triangles` (`TessEvalTrianglesOnlySource`) -- the real DXC
/// output shape this row's own named repros hit -- still merges a
/// complete `TessellationState`, falling back to the control entry's own
/// domain shape since the evaluation entry's is incomplete.
TEST_F(GraphicsPipelineTest, AcceptsTessellationDomainShapeDeclaredOnControlEntry) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlWithDomainShapeSource);
  VkShaderModule TessEval = createModule(TessEvalTrianglesOnlySource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasTessellationStages());
  EXPECT_EQ(Executor.getTessellationState().OutputControlPointCount, 3u);
  EXPECT_EQ(Executor.getTessellationState().Domain,
            feme::graphics::TessellatorDomain::Triangle);
  EXPECT_EQ(Executor.getTessellationState().Partitioning,
            feme::graphics::TessPartitioning::Integer);
  EXPECT_EQ(Executor.getTessellationState().OutputPrimitive,
            feme::graphics::TessOutputPrimitive::TriangleCw);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L77: when *neither* half of a tessellation-control/evaluation
/// pair declares a domain-shape execution mode at all (here, both use
/// `TessEvalTrianglesOnlySource`'s body but the control entry, unlike
/// `TessControlWithDomainShapeSource`, only declares `OutputVertices`,
/// mirroring `TessControlSource`), pipeline creation is still correctly
/// rejected -- the merge introduced for this row's real DXC shape must
/// not silently accept a genuinely malformed module missing tessellation
/// state entirely.
TEST_F(GraphicsPipelineTest, RejectsTessellationPipelineWithNoDomainShapeAnywhere) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalTrianglesOnlySource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Handle, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4i: `VkPipelineTessellationDomainOriginStateCreateInfo`
/// chained onto `pTessellationState`'s own `pNext`, requesting
/// `VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT`, must flip the merged
/// `TessellationState::OutputPrimitive` from what `TessEvalSource`'s own
/// `VertexOrderCcw` execution mode would otherwise produce
/// (`TriangleCcw`, confirmed unflipped by `AcceptsTessellationStages`
/// above) to its opposite (`TriangleCw`) -- the tessellator's own winding
/// convention (`Tessellator.cpp`'s `appendTriangle`) is only correct
/// relative to the spec's default, upper-left, domain origin; selecting
/// the lower-left one mirrors the domain's coordinate frame, which
/// reverses every generated triangle's winding as a side effect (a
/// mirror transform always reverses 2D orientation), so this restores
/// the shader's own declared vertex order relative to whichever domain
/// origin the pipeline actually requested.
TEST_F(GraphicsPipelineTest, FlipsTessellationWindingForLowerLeftDomainOrigin) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  VkPipelineTessellationDomainOriginStateCreateInfo DomainOrigin{};
  DomainOrigin.sType =
      VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO;
  DomainOrigin.domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT;
  Tessellation.pNext = &DomainOrigin;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  EXPECT_EQ(Executor.getTessellationState().OutputPrimitive,
            feme::graphics::TessOutputPrimitive::TriangleCw);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4i: an *explicit*
/// `VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT` must behave exactly like
/// omitting `VkPipelineTessellationDomainOriginStateCreateInfo` entirely
/// (`AcceptsTessellationStages`'s own unflipped `TriangleCcw`) -- confirms
/// `hasLowerLeftTessellationDomainOrigin` (GraphicsPipeline.cpp) checks
/// the chained struct's own `domainOrigin` field rather than merely its
/// presence.
TEST_F(GraphicsPipelineTest,
       KeepsTessellationWindingForExplicitUpperLeftDomainOrigin) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  VkPipelineTessellationDomainOriginStateCreateInfo DomainOrigin{};
  DomainOrigin.sType =
      VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO;
  DomainOrigin.domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT;
  Tessellation.pNext = &DomainOrigin;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  EXPECT_EQ(Executor.getTessellationState().OutputPrimitive,
            feme::graphics::TessOutputPrimitive::TriangleCcw);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4d: a tessellation-control entry point writing more than one
/// element of a bare (non-block) array-typed `BuiltIn` output --
/// `TessControlMultiElementArraySource`'s own `gl_TessLevelOuter`-shaped
/// global -- must compile (and JIT-link) successfully end to end: every
/// element's store, not just the first, has to resolve to a real
/// `feme.stage.output.store` rather than leaving a dangling reference to
/// the (never-defined) SPIR-V-imported global.
TEST_F(GraphicsPipelineTest,
       AcceptsTessellationControlMultiElementArrayOutput) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlMultiElementArraySource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H9c: a tessellation-control entry point whose patch-constant
/// (post-barrier) tessellation-factor store is guarded by
/// `if (gl_InvocationID == 0)` -- `TessControlMaskedPatchConstantStoreSource`
/// -- must still compile: this is the real shape every genuine
/// `dEQP-VK.tessellation.*`/pipeline-statistics tessellation-control
/// shader's patch-constant function takes.
TEST_F(GraphicsPipelineTest,
       AcceptsTessellationControlMaskedPatchConstantStore) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl =
      createModule(TessControlMaskedPatchConstantStoreSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H9c: the real, barrierless, mixed control-point/patch-constant
/// shape (`TessControlBarrierlessMixedStoreSource`) every genuine
/// `dEQP-VK.tessellation.*`/pipeline-statistics tessellation-control
/// shader actually compiles to must still compile.
TEST_F(GraphicsPipelineTest, AcceptsTessellationControlBarrierlessMixedStore) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl =
      createModule(TessControlBarrierlessMixedStoreSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H9c: the real, barrierless, dynamically-vertex-indexed mixed
/// control-point/patch-constant shape (`TessControlBarrierlessDynamic
/// VertexIndexedMixedStoreSource`) every genuine `dEQP-VK.query_pool.
/// statistics_query.clipping_invocations.*_tessellation*` tessellation-
/// control shader actually compiles to must still compile.
TEST_F(GraphicsPipelineTest,
       AcceptsTessellationControlBarrierlessDynamicVertexIndexedMixedStore) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl =
      createModule(TessControlBarrierlessDynamicVertexIndexedMixedStoreSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L217: a barrierless, mixed control-point/patch-constant
/// tessellation-control entry whose per-vertex `Position` write is
/// computed through a not-yet-inlined helper function that itself reads
/// an ordinary per-vertex `Input`
/// (`TessControlBarrierlessMixedStoreThroughHelperSource`) must still
/// compile -- the real shape driving every `dEQP-VK.spirv_assembly.
/// instruction.graphics.float16.opvectorshuffle.*_tessc` case's own
/// `feme-cpu-wrap-patch-constant: input load refers to an unknown
/// signature element` failure before this row's own fix (an earlier
/// `feme::cpu::InlineHelperFunctionsPass` run, letting
/// `pruneStageIOStoresByFrequency`'s own dead-input-load sweep see
/// through the helper call and remove the input load its pruned-away
/// per-vertex store used to keep alive).
TEST_F(GraphicsPipelineTest,
       AcceptsTessellationControlBarrierlessMixedStoreThroughHelper) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl =
      createModule(TessControlBarrierlessMixedStoreThroughHelperSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4h: a tessellation pipeline whose vertex stage is genuinely
/// empty (`EmptyVertexSource`, no stage-IO globals at all) must still be
/// accepted, since a tessellation-evaluation stage present in the pipeline
/// is the one whose own `SV_Position` output the rasterizer reads --
/// exactly `dEQP-VK.tessellation.winding.*`'s own real shape, previously
/// rejected with "vertex stage does not write a 4-component SV_Position
/// output" even though the *evaluation* stage (`TessEvalSource`) writes
/// one.
TEST_F(GraphicsPipelineTest, AcceptsTessellationPipelineWithEmptyVertexShader) {
  VkShaderModule Vertex = createModule(EmptyVertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap L238: without a tessellation-evaluation stage, an empty vertex
/// shader (no stage-IO globals at all, so it writes no `SV_Position`) is
/// still accepted -- the Vulkan spec only leaves the clip/rasterization
/// position *undefined* when the last pre-rasterization stage's interface
/// omits it (Shader Interfaces, "Position"), it does not make pipeline
/// creation fail. This was previously (incorrectly) rejected with "vertex
/// stage does not write a 4-component SV_Position output"; the executor's
/// own `RasterizePrimitives` already resolves the "undefined position"
/// case by rasterizing nothing for the pipeline's draws, exactly like
/// `dEQP-VK.pipeline.monolithic.no_position.*`'s own real shape.
TEST_F(GraphicsPipelineTest, AcceptsEmptyVertexShaderWithoutTessellation) {
  VkShaderModule Vertex = createModule(EmptyVertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4b: a tessellation-control stage without its
/// tessellation-evaluation sibling (and vice versa) is rejected -- neither
/// has a tessellator state to run with alone.
TEST_F(GraphicsPipelineTest, RejectsUnpairedTessellationStage) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  Info.stageCount = 3;
  VkPipelineShaderStageCreateInfo OnlyControl[3] = {
      TessStages[0], TessStages[1], TessStages[3]};
  Info.pStages = OnlyControl;
  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  VkPipelineShaderStageCreateInfo OnlyEval[3] = {TessStages[0], TessStages[2],
                                                 TessStages[3]};
  Info.pStages = OnlyEval;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4b: `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST` requires a
/// tessellation-control/evaluation stage pair, and that pair requires
/// `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST` -- each direction of the mismatch is
/// rejected.
TEST_F(GraphicsPipelineTest, RejectsTopologyTessellationStageMismatch) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  // A tessellating pipeline naming a non-patch-list topology.
  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkPipeline Pipe = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  // A patch-list topology with no tessellation stages at all.
  VkGraphicsPipelineCreateInfo NonTessInfo = makeCreateInfo(Vertex, Fragment);
  InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
  EXPECT_EQ(create(NonTessInfo, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H4b: a tessellating pipeline needs
/// `VkPipelineTessellationStateCreateInfo`, and its `patchControlPoints`
/// must be in `[1, maxTessellationPatchSize]` (32, `feme::graphics::
/// MaxPatchControlPoints`) -- zero, and one past the limit, are both
/// rejected; missing the struct entirely is too.
TEST_F(GraphicsPipelineTest, RejectsInvalidPatchControlPoints) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipeline Pipe = VK_NULL_HANDLE;

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  Info.pTessellationState = nullptr;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  Info = makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  Tessellation.patchControlPoints = 0;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  Info = makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  Tessellation.patchControlPoints = feme::graphics::MaxPatchControlPoints + 1;
  EXPECT_EQ(create(Info, Pipe), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Pipe, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H5e: `vkCreateGraphicsPipelines` now accepts
/// `VK_SHADER_STAGE_GEOMETRY_BIT`, compiling the module into a
/// `feme::ShaderStage::Geometry` `CompiledStage` and reflecting its
/// declared input/output primitive class, invocation count and maximum
/// output vertex count into `graphics::GraphicsPipeline::
/// setGeometryStage`/`getGeometryState` (which the executor has consumed
/// since roadmap H5d).
TEST_F(GraphicsPipelineTest, AcceptsGeometryStage) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Geometry = createModule(GeometrySource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeGeometryCreateInfo(Vertex, Geometry, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  EXPECT_TRUE(Pipe->hasGeometryStages());
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasGeometryStages());
  EXPECT_EQ(Executor.getGeometryStage().getStage(),
            feme::ShaderStage::Geometry);
  EXPECT_EQ(Executor.getGeometryState().InputPrimitive,
            feme::graphics::GeometryInputPrimitive::Triangles);
  EXPECT_EQ(Executor.getGeometryState().OutputPrimitive,
            feme::graphics::GeometryOutputPrimitive::TriangleStrip);
  EXPECT_EQ(Executor.getGeometryState().MaxOutputVertices, 3u);
  EXPECT_EQ(Executor.getGeometryState().Invocations, 1u);
  // `TriangleList` was left unchanged from `makeCreateInfo`'s own default
  // -- a geometry stage does not, by itself, require an adjacency
  // topology (`AcceptsAdjacencyTopologyWithGeometryStage` below covers the
  // topology this milestone actually adds).
  EXPECT_EQ(Executor.getTopology(),
            feme::graphics::PrimitiveTopology::TriangleList);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Geometry, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap L485) `dEQP-VK.spirv_assembly.instruction.graphics.module.
/// same_module_geom`'s real shape: a *single* `VkShaderModule`, bound to
/// every one of Vertex/Geometry/Fragment, whose Vertex and Geometry
/// entries share one literal `OpEntryPoint` Name ("main") -- unlike
/// `AcceptsGeometryStage` just above, which binds three distinct
/// modules, each with its own unshared `pName`. `compileGraphicsStage`
/// (`GraphicsPipeline.cpp`) previously resolved the module's own
/// `TessellationState`/`GeometryState`/`MeshState` readback via
/// `Module::getFunction(EntryPoint)` -- a raw, stage-agnostic lookup by
/// bare LLVM symbol -- which always found whichever entry happened to
/// still be named literally "main" (Vertex, the first one SPIR-V
/// deserialization leaves undisambiguated), regardless of which stage
/// was actually being compiled: the Geometry stage's own `GeometryState`
/// readback looked up Vertex's own entry instead, which naturally has no
/// `feme.geometry.*` attributes, producing a spurious "the geometry
/// stage declares no input/output primitive class execution mode"
/// rejection even though the real Geometry entry's own execution modes
/// were present and correct all along.
TEST_F(GraphicsPipelineTest, AcceptsGeometryStageInCombinedSameNameModule) {
  VkShaderModule Combined =
      createModuleFromWords(SameModuleCombinedVertexGeometryFragmentWords);

  VkGraphicsPipelineCreateInfo Info =
      makeGeometryCreateInfo(Combined, Combined, Combined);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  EXPECT_TRUE(Pipe->hasGeometryStages());
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasGeometryStages());
  EXPECT_EQ(Executor.getGeometryState().InputPrimitive,
            feme::graphics::GeometryInputPrimitive::Triangles);
  EXPECT_EQ(Executor.getGeometryState().OutputPrimitive,
            feme::graphics::GeometryOutputPrimitive::TriangleStrip);
  EXPECT_EQ(Executor.getGeometryState().MaxOutputVertices, 3u);
  EXPECT_EQ(Executor.getGeometryState().Invocations, 1u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Combined, nullptr);
}

/// `AcceptsGeometryStageInCombinedSameNameModule`'s tessellation sibling:
/// `dEQP-VK.spirv_assembly.instruction.graphics.module.
/// same_module_tessc_tesse`'s real shape, a single combined module bound
/// to every one of Vertex/TessellationControl/TessellationEvaluation/
/// Fragment. This exercises a second, distinct roadmap L485 bug:
/// `splitBarrierlessTessellationControlEntry`'s synthesized
/// `<entry>.patchconstant` clone was named (and, before this row's own
/// fix, entry-name-attributed) from the Hull entry's own LLVM symbol
/// (`"main_8.patchconstant"` here, Hull being the second entry SPIR-V
/// deserialization disambiguates past Vertex's own bare `@main`) rather
/// than from its *entry point* Name ("main.patchconstant") --
/// `compileAndValidateStages`'s own `findFunctionByEntryPointName` lookup
/// for "main.patchconstant" (built from the Hull stage's own `pName`,
/// "main") could therefore never find it, producing a spurious "no hull
/// entry point named 'main.patchconstant'" rejection even though the
/// clone existed and was otherwise entirely correct.
TEST_F(GraphicsPipelineTest, AcceptsTessellationStagesInCombinedSameNameModule) {
  VkShaderModule Combined = createModuleFromWords(
      SameModuleCombinedVertexTessellationFragmentWords);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Combined, Combined, Combined, Combined);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasTessellationStages());
  EXPECT_EQ(Executor.getTessellationState().OutputControlPointCount, 3u);
  EXPECT_EQ(Executor.getTessellationState().Domain,
            feme::graphics::TessellatorDomain::Triangle);
  EXPECT_EQ(Executor.getTessellationState().Partitioning,
            feme::graphics::TessPartitioning::FractionalOdd);
  EXPECT_EQ(Executor.getTessellationState().OutputPrimitive,
            feme::graphics::TessOutputPrimitive::TriangleCcw);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Combined, nullptr);
}

/// Roadmap H5e: the four `*_WITH_ADJACENCY` topologies, previously
/// rejected unconditionally by `mapTopology`, now succeed once a geometry
/// stage is bound -- the executor (roadmap H5d) has been ready to consume
/// adjacency-assembled primitives all along. (Roadmap H7l:
/// `AcceptsAdjacencyTopologyWithoutGeometryStage` below covers the
/// other, also-legal combination -- a geometry stage is never required.)
TEST_F(GraphicsPipelineTest, AcceptsAdjacencyTopologyWithGeometryStage) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Geometry = createModule(GeometrySource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeGeometryCreateInfo(Vertex, Geometry, Fragment);
  InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  EXPECT_EQ(Executor.getTopology(),
            feme::graphics::PrimitiveTopology::TriangleListWithAdjacency);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Geometry, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H7l: every one of the four adjacency topologies is accepted
/// *without* a bound geometry stage too -- `VUID-VkGraphicsPipelineCreate
/// Info-topology-00738`/neighbors require the `geometryShader` *device
/// feature* (this ICD always advertises it), not that this particular
/// pipeline itself binds a geometry stage; `AcceptsAdjacencyTopologyWith
/// GeometryStage` above covers the other, also-legal combination. Found
/// via a real `dEQP-VK.clipping.clip_volume.depth_clamp.{triangle,line}_
/// *_with_adjacency` reproduction, whose own vertex/fragment-only
/// pipelines are exactly this combination -- `vkCreateGraphicsPipelines`
/// used to fail all 4 with `VK_ERROR_INITIALIZATION_FAILED` before this
/// fix. `Executor.cpp`'s own runtime rejection of the same combination
/// (roadmap H5d) was corrected alongside this row; see
/// `ExecutorTest.cpp`'s `Renders{TriangleList,LineList}WithAdjacencyCore
/// {Triangle,Line}WithoutAGeometryStage`.
TEST_F(GraphicsPipelineTest, AcceptsAdjacencyTopologyWithoutGeometryStage) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  static constexpr VkPrimitiveTopology AdjacencyTopologies[] = {
      VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY,
      VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY,
      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY,
      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY,
  };
  static constexpr feme::graphics::PrimitiveTopology ExpectedTopologies[] = {
      feme::graphics::PrimitiveTopology::LineListWithAdjacency,
      feme::graphics::PrimitiveTopology::LineStripWithAdjacency,
      feme::graphics::PrimitiveTopology::TriangleListWithAdjacency,
      feme::graphics::PrimitiveTopology::TriangleStripWithAdjacency,
  };
  for (size_t I = 0;
       I != sizeof(AdjacencyTopologies) / sizeof(AdjacencyTopologies[0]); ++I) {
    VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
    InputAssembly.topology = AdjacencyTopologies[I];
    VkPipeline Handle = VK_NULL_HANDLE;
    ASSERT_EQ(create(Info, Handle), VK_SUCCESS)
        << "topology " << AdjacencyTopologies[I];

    auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
    const feme::graphics::GraphicsPipeline Executor =
        Pipe->buildExecutorPipeline(DynamicGraphicsState{});
    EXPECT_EQ(Executor.getTopology(), ExpectedTopologies[I])
        << "topology " << AdjacencyTopologies[I];

    vkDestroyPipeline(Device, Handle, nullptr);
  }

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H5e-b: `Executor.cpp`'s `executeDraws` implements
/// `primitiveRestartEnable` for every strip/fan topology
/// `feme::graphics::topologySupportsPrimitiveRestart` lists, not just
/// `VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP` -- `AcceptsPrimitiveRestartOn
/// TriangleStrip` above already covers that one; this covers the
/// remaining four, including the two adjacency topologies (bound to a
/// geometry stage here since H7l's own `AcceptsAdjacencyTopologyWithout
/// GeometryStage` above already covers the geometry-stage-free
/// combination; either is legal). Before this fix,
/// `GraphicsPipeline.cpp`'s creation-time gate rejected every one of
/// these four with `VK_ERROR_INITIALIZATION_FAILED` and no diagnostic.
/// (roadmap L241) That same gate has since been removed entirely --
/// `primitiveRestartEnable` on a list topology is now accepted at
/// creation too, since the VUID it enforced is a validation-layer-only
/// concern; see `RejectsUnimplementedStateCombinations`'s own
/// default-topology case, which now instead confirms creation succeeds
/// and the executor's draw-time `topologySupportsPrimitiveRestart` check
/// makes the flag a safe no-op there.
/// (roadmap H29o) Reflected geometry state -- the input/output primitive
/// class and `OutputVertices` count read off the compiled module's own
/// entry point -- must survive a pipeline-cache hit. Reflection needs the
/// un-JIT-ed `llvm::Function`, which only a real compile ever has, so a
/// cache hit that skipped compilation used to leave this state at its
/// defaults (`Points`, and a zero `MaxOutputVertices`), causing the draw to
/// be rejected later for a primitive-class mismatch that did not exist.
TEST_F(GraphicsPipelineTest, CachedGeometryPipelineKeepsItsReflectedState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Geometry = createModule(GeometrySource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipelineCacheCreateInfo CacheInfo{};
  VkPipelineCache Cache = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Cache),
            VK_SUCCESS);

  VkGraphicsPipelineCreateInfo Info =
      makeGeometryCreateInfo(Vertex, Geometry, Fragment);
  VkPipeline First = VK_NULL_HANDLE, Second = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, First, Cache), VK_SUCCESS);
  ASSERT_EQ(create(Info, Second, Cache), VK_SUCCESS);

  auto *FirstPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(First));
  auto *SecondPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Second));
  const feme::graphics::GraphicsPipeline FirstExec =
      FirstPipe->buildExecutorPipeline(DynamicGraphicsState{});
  const feme::graphics::GraphicsPipeline SecondExec =
      SecondPipe->buildExecutorPipeline(DynamicGraphicsState{});
  // The second creation really did hit the cache, so this is a test about
  // a cache hit and not two independent compiles.
  ASSERT_EQ(&FirstExec.getGeometryStage(), &SecondExec.getGeometryStage());

  // `GeometrySource` declares `Triangles`/`OutputTriangleStrip`/
  // `OutputVertices 3`; both pipelines must report exactly that.
  EXPECT_EQ(FirstExec.getGeometryState().InputPrimitive,
            feme::graphics::GeometryInputPrimitive::Triangles);
  EXPECT_EQ(SecondExec.getGeometryState().InputPrimitive,
            feme::graphics::GeometryInputPrimitive::Triangles);
  EXPECT_EQ(SecondExec.getGeometryState().OutputPrimitive,
            feme::graphics::GeometryOutputPrimitive::TriangleStrip);
  EXPECT_EQ(SecondExec.getGeometryState().MaxOutputVertices, 3u);

  vkDestroyPipeline(Device, Second, nullptr);
  vkDestroyPipeline(Device, First, nullptr);
  vkDestroyPipelineCache(Device, Cache, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Geometry, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29o) The geometry stage's sibling: a tessellation pipeline's
/// own reflected control-point counts and output primitive must survive a
/// cache hit too. They come from the same `compileAndValidateStages` call a
/// cache hit skips entirely, so this had the identical latent defect.
TEST_F(GraphicsPipelineTest, CachedTessellationPipelineKeepsItsReflectedState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkPipelineCacheCreateInfo CacheInfo{};
  VkPipelineCache Cache = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Cache),
            VK_SUCCESS);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  VkPipeline First = VK_NULL_HANDLE, Second = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, First, Cache), VK_SUCCESS);
  ASSERT_EQ(create(Info, Second, Cache), VK_SUCCESS);

  auto *FirstPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(First));
  auto *SecondPipe =
      static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Second));
  const feme::graphics::GraphicsPipeline FirstExec =
      FirstPipe->buildExecutorPipeline(DynamicGraphicsState{});
  const feme::graphics::GraphicsPipeline SecondExec =
      SecondPipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(SecondExec.hasTessellationStages());

  // `TessEvalSource` declares `SpacingFractionalOdd`, which differs from
  // `TessellationState::Partitioning`'s own `Integer` default -- unlike the
  // control-point counts and output primitive, whose declared values happen
  // to coincide with their defaults and so cannot detect the loss.
  EXPECT_EQ(FirstExec.getTessellationState().Partitioning,
            feme::graphics::TessPartitioning::FractionalOdd);
  EXPECT_EQ(SecondExec.getTessellationState().Partitioning,
            feme::graphics::TessPartitioning::FractionalOdd);
  EXPECT_EQ(SecondExec.getTessellationState().OutputControlPointCount, 3u);

  vkDestroyPipeline(Device, Second, nullptr);
  vkDestroyPipeline(Device, First, nullptr);
  vkDestroyPipelineCache(Device, Cache, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

TEST_F(GraphicsPipelineTest, AcceptsPrimitiveRestartOnStripAndFanTopologies) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Geometry = createModule(GeometrySource);
  VkShaderModule Fragment = createModule(FragmentSource);

  auto TestTopology = [&](VkPrimitiveTopology Topology, bool NeedsGeometry) {
    VkGraphicsPipelineCreateInfo Info =
        NeedsGeometry ? makeGeometryCreateInfo(Vertex, Geometry, Fragment)
                      : makeCreateInfo(Vertex, Fragment);
    InputAssembly.topology = Topology;
    InputAssembly.primitiveRestartEnable = VK_TRUE;
    VkPipeline Pipe = VK_NULL_HANDLE;
    EXPECT_EQ(create(Info, Pipe), VK_SUCCESS) << "topology " << Topology;
    if (Pipe != VK_NULL_HANDLE)
      vkDestroyPipeline(Device, Pipe, nullptr);
  };

  TestTopology(VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, /*NeedsGeometry=*/false);
  TestTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, /*NeedsGeometry=*/false);
  TestTopology(VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY,
               /*NeedsGeometry=*/true);
  TestTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY,
               /*NeedsGeometry=*/true);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Geometry, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Roadmap H5e-b: a geometry entry point that emits no vertices at all
/// (`dEQP-VK.geometry.emit.*_emit_0_end_0`'s degenerate shape) has an
/// entirely empty signature -- SPIR-V only lists an entry point's *used*
/// interface variables -- rather than one merely missing `SV_Position`.
/// Before this fix, `validateStageInterfaces` rejected this
/// unconditionally ("the geometry stage does not write a 4-component
/// SV_Position output"), and the fragment stage's own unmatched
/// location-0 varying input would have been rejected too ("fragment
/// input location 0 has no matching vertex stage output") once that
/// first check was relaxed. Nothing is ever rasterized from a stage that
/// emits nothing, regardless of whether it wrote a position or any
/// varying, so pipeline creation must succeed.
TEST_F(GraphicsPipelineTest, AcceptsGeometryStageThatNeverEmits) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Geometry = createModule(EmptyGeometrySource);
  VkShaderModule Fragment = createModule(VaryingFragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeGeometryCreateInfo(Vertex, Geometry, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Geometry, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H6f) `vkCreateGraphicsPipelines` accepts a mesh pipeline with
/// no task stage at all -- the mesh stage is dispatched directly, per
/// `PreparedDraw::MeshDraws`' own group count (`vkCmdDrawMeshTasksEXT`'s
/// shape, roadmap H6e).
TEST_F(GraphicsPipelineTest, AcceptsMeshPipelineWithNoTaskStage) {
  VkShaderModule Mesh = createModule(MeshSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  EXPECT_TRUE(Pipe->hasMeshStages());
  EXPECT_FALSE(Pipe->hasTaskStage());
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasMeshStages());
  EXPECT_FALSE(Executor.hasTaskStage());
  EXPECT_EQ(Executor.getMeshState().OutputTopology,
            feme::graphics::MeshOutputTopology::Triangles);
  EXPECT_EQ(Executor.getMeshState().MaxOutputVertices, 3u);
  EXPECT_EQ(Executor.getMeshState().MaxOutputPrimitives, 1u);
  // (roadmap H6f) The dispatch limits `buildExecutorPipeline` supplies are
  // this ICD's own honest, enforced ceilings -- the real counterpart of
  // `Executor.cpp`'s previous hardcoded placeholder -- shared with
  // `VkPhysicalDeviceMeshShaderPropertiesEXT`'s advertised
  // `maxMeshWorkGroupCount`/`maxMeshWorkGroupTotalCount`.
  EXPECT_EQ(Executor.getMeshDispatchLimits().MaxGroupCount,
            MaxMeshWorkGroupCount);
  EXPECT_EQ(Executor.getMeshDispatchLimits().MaxTotalGroupCount,
            MaxMeshWorkGroupTotalCount);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// (roadmap H6f) A mesh pipeline may also declare a task stage; it is
/// only ever legal alongside a mesh stage (`RejectsTaskStageWithoutMesh
/// Stage` below covers the converse).
TEST_F(GraphicsPipelineTest, AcceptsMeshPipelineWithTaskStage) {
  VkShaderModule Mesh = createModule(MeshSource);
  VkShaderModule Task = createModule(TaskSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment, Task);

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  EXPECT_TRUE(Pipe->hasMeshStages());
  EXPECT_TRUE(Pipe->hasTaskStage());
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  ASSERT_TRUE(Executor.hasTaskStage());
  EXPECT_EQ(Executor.getTaskDispatchLimits().MaxGroupCount,
            MaxTaskWorkGroupCount);
  EXPECT_EQ(Executor.getTaskDispatchLimits().MaxTotalGroupCount,
            MaxTaskWorkGroupTotalCount);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Task, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// (roadmap H6f) A mesh pipeline may not also declare a vertex stage --
/// the two are mutually exclusive ways to originate a pipeline's
/// vertices.
TEST_F(GraphicsPipelineTest, RejectsMeshAndVertexStageCombination) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Mesh = createModule(MeshSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment);
  VkPipelineShaderStageCreateInfo Combined[3]{};
  Combined[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  Combined[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  Combined[0].module = Vertex;
  Combined[0].pName = "main";
  Combined[1] = MeshStages[0]; // the mesh stage `makeMeshCreateInfo` built.
  Combined[2].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  Combined[2].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  Combined[2].module = Fragment;
  Combined[2].pName = "main";
  Info.stageCount = 3;
  Info.pStages = Combined;

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H6f) A task stage only ever drives a mesh stage's dispatch;
/// it is meaningless (and rejected) without one.
TEST_F(GraphicsPipelineTest, RejectsTaskStageWithoutMeshStage) {
  VkShaderModule Task = createModule(TaskSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkPipelineShaderStageCreateInfo TaskOnlyStages[2]{};
  TaskOnlyStages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  TaskOnlyStages[0].stage = VK_SHADER_STAGE_TASK_BIT_EXT;
  TaskOnlyStages[0].module = Task;
  TaskOnlyStages[0].pName = "main";
  TaskOnlyStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  TaskOnlyStages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  TaskOnlyStages[1].module = Fragment;
  TaskOnlyStages[1].pName = "main";

  VkGraphicsPipelineCreateInfo Info{};
  Info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  Info.stageCount = 2;
  Info.pStages = TaskOnlyStages;
  Info.pVertexInputState = nullptr;
  Info.pInputAssemblyState = nullptr;
  Viewport = {0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
  Scissor = {{0, 0}, {4, 4}};
  ViewportState = {};
  ViewportState.viewportCount = 1;
  ViewportState.pViewports = &Viewport;
  ViewportState.scissorCount = 1;
  ViewportState.pScissors = &Scissor;
  Raster = {};
  Raster.cullMode = VK_CULL_MODE_NONE;
  Raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  Raster.polygonMode = VK_POLYGON_MODE_FILL;
  Raster.lineWidth = 1.0f;
  Multisample = {};
  Multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  BlendAttachment = {};
  BlendAttachment.colorWriteMask = 0xF;
  Blend = {};
  Blend.attachmentCount = 1;
  Blend.pAttachments = &BlendAttachment;
  Info.pViewportState = &ViewportState;
  Info.pRasterizationState = &Raster;
  Info.pMultisampleState = &Multisample;
  Info.pColorBlendState = &Blend;
  Info.layout = Layout;
  Info.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Task, nullptr);
}

/// (roadmap H6g-b) A mesh pipeline's `pVertexInputState` is spec-ignored,
/// not rejected -- a non-null one (as a real caller's shared
/// `makeGraphicsPipeline`-style helper may well pass, unconditionally,
/// with no mesh-aware carve-out of its own) must still be accepted.
TEST_F(GraphicsPipelineTest, AcceptsMeshPipelineWithVertexInputState) {
  VkShaderModule Mesh = createModule(MeshSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment);
  VertexInput = {};
  VertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  Info.pVertexInputState = &VertexInput;

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_SUCCESS);
  vkDestroyPipeline(Device, Handle, nullptr);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// (roadmap H6g-b) Symmetric case for `pInputAssemblyState`: also
/// spec-ignored, not rejected, for a mesh pipeline.
TEST_F(GraphicsPipelineTest, AcceptsMeshPipelineWithInputAssemblyState) {
  VkShaderModule Mesh = createModule(MeshSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment);
  InputAssembly = {};
  InputAssembly.sType =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  Info.pInputAssemblyState = &InputAssembly;

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_SUCCESS);
  vkDestroyPipeline(Device, Handle, nullptr);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// (roadmap H6f) `maxMeshOutputVertices`/`maxMeshOutputPrimitives` are
/// enforced at pipeline creation, not left as an unchecked, merely-
/// advertised ceiling (mirroring `maxGeometryOutputVertices`'s own
/// enforcement, H5e).
TEST_F(GraphicsPipelineTest, RejectsMeshOutputCountsExceedingLimits) {
  // `MaxMeshOutputVertices` (256) declared as an `OutputVertices` of 257
  // -- one past the honest ceiling this ICD advertises and enforces.
  constexpr llvm::StringLiteral OverLimitMeshSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [MeshShadingEXT], [SPV_EXT_mesh_shader]> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "MeshEXT" @main
  spirv.ExecutionMode @main "OutputTrianglesEXT"
  spirv.ExecutionMode @main "OutputVertices", 257
  spirv.ExecutionMode @main "OutputPrimitivesEXT", 1
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";
  VkShaderModule Mesh = createModule(OverLimitMeshSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// (roadmap H6f) `maxMeshWorkGroupSize`/`maxMeshWorkGroupInvocations` are
/// enforced at pipeline creation too (`validateMeshOrTaskGroupSize`,
/// `GraphicsPipeline.cpp`), mirroring the compute pipeline path's own
/// `maxComputeWorkGroupSize`/`Invocations` check (`Pipeline.cpp`) -- a
/// mesh entry's declared `LocalSize` one past the advertised ceiling
/// (128 in every dimension) must be rejected, not silently accepted.
TEST_F(GraphicsPipelineTest, RejectsMeshWorkGroupSizeExceedingLimits) {
  constexpr llvm::StringLiteral OverLimitLocalSizeMeshSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [MeshShadingEXT], [SPV_EXT_mesh_shader]> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "MeshEXT" @main
  spirv.ExecutionMode @main "OutputTrianglesEXT"
  spirv.ExecutionMode @main "OutputVertices", 1
  spirv.ExecutionMode @main "OutputPrimitivesEXT", 1
  spirv.ExecutionMode @main "LocalSize", 129, 1, 1
}
)mlir";
  VkShaderModule Mesh = createModule(OverLimitLocalSizeMeshSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// (roadmap H6f) The task stage's own counterpart to the previous test:
/// `maxTaskWorkGroupSize`/`maxTaskWorkGroupInvocations` are enforced for a
/// task entry point exactly the way they are for a mesh one.
TEST_F(GraphicsPipelineTest, RejectsTaskWorkGroupSizeExceedingLimits) {
  constexpr llvm::StringLiteral OverLimitLocalSizeTaskSource = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [MeshShadingEXT], [SPV_EXT_mesh_shader]> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "TaskEXT" @main
  spirv.ExecutionMode @main "LocalSize", 1, 1, 129
}
)mlir";
  VkShaderModule Mesh = createModule(MeshSource);
  VkShaderModule Task = createModule(OverLimitLocalSizeTaskSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeMeshCreateInfo(Mesh, Fragment, Task);

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);

  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Task, nullptr);
  vkDestroyShaderModule(Device, Mesh, nullptr);
}

/// (roadmap H29b) `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` plus a chained
/// `VkGraphicsPipelineLibraryCreateInfoEXT` produces a
/// `GraphicsPipelineLibrary` object (`Pipeline::Kind::GraphicsLibrary`)
/// rather than a compiled, executable `GraphicsPipeline` -- confirmed
/// directly on the handle, mirroring H21a's own "decoder complete but
/// unwired" precedent: this recognition path is real and reachable
/// through the actual `vkCreateGraphicsPipelines` entry point, it is only
/// the extension's own advertisement (H29a) that stays off.
TEST_F(GraphicsPipelineTest,
       LibraryBitProducesAGraphicsPipelineLibraryNotAGraphicsPipeline) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags =
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
  Info.pNext = &LibraryInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);

  Pipeline *Obj = fromHandle<Pipeline>(Handle);
  EXPECT_EQ(Obj->kind(), Pipeline::Kind::GraphicsLibrary);
  auto *Library = static_cast<GraphicsPipelineLibrary *>(Obj);
  EXPECT_EQ(Library->state().Flags,
            static_cast<VkGraphicsPipelineLibraryFlagsEXT>(
                VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT));

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29b) `VERTEX_INPUT_INTERFACE_BIT` captures exactly the
/// vertex-input and input-assembly state -- nothing that belongs to one
/// of the other three parts.
TEST_F(GraphicsPipelineTest, LibraryCapturesVertexInputInterfaceState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkVertexInputBindingDescription Binding{0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription Attribute{0, 0,
                                              VK_FORMAT_R32G32B32A32_SFLOAT, 0};
  VertexInput.vertexBindingDescriptionCount = 1;
  VertexInput.pVertexBindingDescriptions = &Binding;
  VertexInput.vertexAttributeDescriptionCount = 1;
  VertexInput.pVertexAttributeDescriptions = &Attribute;
  InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  Info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags =
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
  Info.pNext = &LibraryInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  auto *Library =
      static_cast<GraphicsPipelineLibrary *>(fromHandle<Pipeline>(Handle));
  const GraphicsPipelineLibraryState &State = Library->state();

  ASSERT_EQ(State.VertexBindings.size(), 1u);
  EXPECT_EQ(State.VertexBindings[0].stride, 16u);
  ASSERT_EQ(State.VertexAttributes.size(), 1u);
  EXPECT_EQ(State.VertexAttributes[0].format, VK_FORMAT_R32G32B32A32_SFLOAT);
  ASSERT_TRUE(State.InputAssembly.has_value());
  EXPECT_EQ(State.InputAssembly->topology, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
  // None of the other three parts' own state was requested.
  EXPECT_TRUE(State.PreRasterizationStages.empty());
  EXPECT_FALSE(State.FragmentStage.has_value());
  EXPECT_FALSE(State.ViewportState.has_value());
  EXPECT_FALSE(State.DepthStencilState.has_value());
  EXPECT_FALSE(State.ColorBlendState.has_value());

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29b) `PRE_RASTERIZATION_SHADERS_BIT` captures every
/// non-fragment stage (vertex here) plus viewport/rasterization state --
/// the fragment stage and its own depth/stencil state stay uncaptured.
TEST_F(GraphicsPipelineTest, LibraryCapturesPreRasterizationShadersState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags =
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
  Info.pNext = &LibraryInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  auto *Library =
      static_cast<GraphicsPipelineLibrary *>(fromHandle<Pipeline>(Handle));
  const GraphicsPipelineLibraryState &State = Library->state();

  ASSERT_EQ(State.PreRasterizationStages.size(), 1u);
  EXPECT_EQ(State.PreRasterizationStages[0].Stage, VK_SHADER_STAGE_VERTEX_BIT);
  EXPECT_EQ(State.PreRasterizationStages[0].Module, Vertex);
  EXPECT_EQ(State.PreRasterizationStages[0].Name, "main");
  ASSERT_TRUE(State.ViewportState.has_value());
  EXPECT_EQ(State.Viewports.size(), 1u);
  EXPECT_EQ(State.Scissors.size(), 1u);
  ASSERT_TRUE(State.RasterizationState.has_value());
  EXPECT_EQ(State.RasterizationState->polygonMode, VK_POLYGON_MODE_FILL);
  EXPECT_FALSE(State.FragmentStage.has_value());
  EXPECT_FALSE(State.DepthStencilState.has_value());
  EXPECT_FALSE(State.ColorBlendState.has_value());
  EXPECT_TRUE(State.VertexBindings.empty());

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29b) `FRAGMENT_SHADER_BIT` captures only the fragment stage
/// and depth/stencil state -- the vertex stage and color-blend state stay
/// uncaptured.
TEST_F(GraphicsPipelineTest, LibraryCapturesFragmentShaderState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkPipelineDepthStencilStateCreateInfo DepthStencil{};
  DepthStencil.sType =
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  DepthStencil.depthTestEnable = VK_TRUE;
  DepthStencil.depthWriteEnable = VK_TRUE;
  Info.pDepthStencilState = &DepthStencil;
  Info.renderPass = PassWithDepth;
  Info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
  Info.pNext = &LibraryInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  auto *Library =
      static_cast<GraphicsPipelineLibrary *>(fromHandle<Pipeline>(Handle));
  const GraphicsPipelineLibraryState &State = Library->state();

  ASSERT_TRUE(State.FragmentStage.has_value());
  EXPECT_EQ(State.FragmentStage->Stage, VK_SHADER_STAGE_FRAGMENT_BIT);
  EXPECT_EQ(State.FragmentStage->Module, Fragment);
  ASSERT_TRUE(State.DepthStencilState.has_value());
  EXPECT_TRUE(State.DepthStencilState->depthTestEnable);
  EXPECT_TRUE(State.DepthStencilState->depthWriteEnable);
  EXPECT_TRUE(State.PreRasterizationStages.empty());
  EXPECT_FALSE(State.ColorBlendState.has_value());

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29b) `FRAGMENT_OUTPUT_INTERFACE_BIT` captures the color-blend
/// state (and the shared multisample state) -- the vertex/fragment stages
/// stay uncaptured.
TEST_F(GraphicsPipelineTest, LibraryCapturesFragmentOutputInterfaceState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  BlendAttachment.blendEnable = VK_TRUE;
  Info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags =
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
  Info.pNext = &LibraryInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  auto *Library =
      static_cast<GraphicsPipelineLibrary *>(fromHandle<Pipeline>(Handle));
  const GraphicsPipelineLibraryState &State = Library->state();

  ASSERT_TRUE(State.ColorBlendState.has_value());
  ASSERT_EQ(State.ColorBlendAttachments.size(), 1u);
  EXPECT_TRUE(State.ColorBlendAttachments[0].blendEnable);
  ASSERT_TRUE(State.MultisampleState.has_value());
  EXPECT_TRUE(State.PreRasterizationStages.empty());
  EXPECT_FALSE(State.FragmentStage.has_value());

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29b) Every array/struct the library captures is a real,
/// independent deep copy: overwriting the application's own arrays after
/// `vkCreateGraphicsPipelines` returns must not perturb the already-stored
/// state (the same hazard `ShaderModule`'s own owned-`Words` copy guards
/// against for SPIR-V, see Pipeline.h).
TEST_F(GraphicsPipelineTest, LibraryStateIsDeepCopied) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  VkVertexInputBindingDescription Binding{0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
  VertexInput.vertexBindingDescriptionCount = 1;
  VertexInput.pVertexBindingDescriptions = &Binding;
  Info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags =
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
  Info.pNext = &LibraryInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);
  auto *Library =
      static_cast<GraphicsPipelineLibrary *>(fromHandle<Pipeline>(Handle));

  // Mutate the application-owned binding *after* creation: a shallow copy
  // (a stored pointer into `Binding`) would observe this; a real deep copy
  // must not.
  Binding.stride = 999;
  EXPECT_EQ(Library->state().VertexBindings[0].stride, 16u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29b) A `GraphicsPipelineLibrary` is never a legal
/// `vkCmdBindPipeline` target: binding one must not crash, and must not
/// leave a library object recorded where later draw-time code expects a
/// real `GraphicsPipeline`/`ComputePipeline` (see that command's own
/// guard in CommandBuffer.cpp).
TEST_F(GraphicsPipelineTest, CmdBindPipelineRejectsAGraphicsPipelineLibrary) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags =
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
  Info.pNext = &LibraryInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Handle), VK_SUCCESS);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo AllocInfo{};
  AllocInfo.commandPool = Pool;
  AllocInfo.commandBufferCount = 1;
  VkCommandBuffer Cmd = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &Cmd), VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(Cmd, &BeginInfo), VK_SUCCESS);
  // Must not crash; the bind is simply dropped (mirroring how a
  // protected-access-only pipeline or the ray-tracing bind point are
  // silently rejected by the same command).
  vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, Handle);
  ASSERT_EQ(vkEndCommandBuffer(Cmd), VK_SUCCESS);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Creates a `GraphicsPipelineLibrary` capturing exactly the state \p
/// LibraryFlags names, starting from \p Info (a full `makeCreateInfo`-
/// shaped `VkGraphicsPipelineCreateInfo`, so every field a given flag bit
/// might read is already populated) -- a small helper shared by this
/// file's own H29c link-time-merge tests below, which each need several
/// such libraries alive at once. \p ExtraNext, when non-null, is chained
/// after the `VkGraphicsPipelineLibraryCreateInfoEXT` so a caller can hang
/// per-part state (e.g. roadmap H29m's own `VkPipelineRenderingCreateInfo`)
/// off this part alone.
static VkPipeline createLibrary(VkDevice Device,
                                const VkGraphicsPipelineCreateInfo &Info,
                                VkGraphicsPipelineLibraryFlagsEXT LibraryFlags,
                                const void *ExtraNext = nullptr) {
  VkGraphicsPipelineCreateInfo LibInfo = Info;
  LibInfo.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
  VkGraphicsPipelineLibraryCreateInfoEXT LibraryInfo{};
  LibraryInfo.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
  LibraryInfo.flags = LibraryFlags;
  LibraryInfo.pNext = ExtraNext;
  LibInfo.pNext = &LibraryInfo;
  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateGraphicsPipelines(Device, VK_NULL_HANDLE, 1, &LibInfo,
                                      nullptr, &Handle),
            VK_SUCCESS);
  return Handle;
}

/// (roadmap H29c) Linking all four `VkGraphicsPipelineLibraryFlagBitsEXT`
/// parts (each its own separately created library) through a chained
/// `VkPipelineLibraryCreateInfoKHR::pLibraries` on a non-library call
/// produces a real, executable `GraphicsPipeline` -- not another
/// `GraphicsPipelineLibrary` -- by merging every linked library's own
/// captured state into one complete pipeline and running it through the
/// existing, unmodified `compileGraphicsPipeline`.
TEST_F(GraphicsPipelineTest, LinksAllFourLibraryPartsIntoAnExecutablePipeline) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);
  EXPECT_EQ(fromHandle<Pipeline>(Handle)->kind(), Pipeline::Kind::Graphics);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap ENV6(b)) A `VK_EXT_graphics_pipeline_library` linked pipeline
/// bound to a subpass with no attachments at all (`AcceptsMultisampledNo
/// AttachmentRenderPass`'s own monolithic shape, linked instead of built in
/// one call) must trust its own `rasterizationSamples` the same way the
/// monolithic path does. `pMultisampleState` is only meaningful for the
/// `FRAGMENT_SHADER_BIT`/`FRAGMENT_OUTPUT_INTERFACE_BIT` library parts per
/// the spec's own "Dividing A Monolithic Pipeline" table -- the
/// vertex-input and pre-rasterization-shader-state parts below are built
/// with no `pMultisampleState` at all, exactly as a real caller's own
/// per-part `VkGraphicsPipelineCreateInfo` would omit it -- so this
/// reproduces `dEQP-VK.pipeline.fast_linked_library.multisample.
/// mixed_count.*`'s own genuine `VK_ERROR_INITIALIZATION_FAILED`: before
/// this fix, whichever library happened to be captured as this link's
/// `PrecomputedRenderTargets` (the vertex-input library here, the first
/// entry in `pLibraries` with a resolvable `RenderPass`) carried a stale,
/// single-sample `SampleCount` from a create call that never saw the
/// pipeline's real multisample state, rejecting this otherwise-legal
/// linked pipeline as "disagreeing" with its own no-attachment render
/// target.
TEST_F(GraphicsPipelineTest,
       LinksLibraryWithMultisampledNoAttachmentRenderPass) {
  VkSubpassDescription Subpass{};
  Subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  VkRenderPassCreateInfo PassInfo{};
  PassInfo.subpassCount = 1;
  PassInfo.pSubpasses = &Subpass;
  VkRenderPass NoAttachmentPass = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateRenderPass(Device, &PassInfo, nullptr, &NoAttachmentPass),
            VK_SUCCESS);

  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = NoAttachmentPass;
  Multisample.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;

  // The vertex-input and pre-rasterization-shader-state library parts
  // never see multisample state, matching a real caller's own per-part
  // create info.
  VkGraphicsPipelineCreateInfo InfoNoMultisample = Info;
  InfoNoMultisample.pMultisampleState = nullptr;

  VkPipeline VertexInputLib = createLibrary(
      Device, InfoNoMultisample,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, InfoNoMultisample,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = NoAttachmentPass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle))
                ->sampleCount(),
            4u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
  vkDestroyRenderPass(Device, NoAttachmentPass, nullptr);
}

/// (roadmap L249) A linked pipeline bound to a subpass other than `0` must
/// still resolve `getRenderTargets` against *that* subpass, not subpass
/// `0`, even though a pure-link call's own `VkGraphicsPipelineCreateInfo`
/// never names a `subpass` field of its own (every library part supplied
/// it instead, per the spec's "Multiple Pipeline Creation" table).
/// `dEQP-VK.pipeline.fast_linked_library.depth.depth_only.
/// subpasses_postpass`'s own genuine `DeviceLost` was exactly this: each
/// library part (including the fragment-output-interface one, whose own
/// zero-attachment `VkPipelineColorBlendStateCreateInfo` correctly
/// declared no color output) named subpass `1` of a two-subpass render
/// pass whose subpass `1` has no color attachment at all -- but the
/// linked pipeline's `renderPass` was inherited from a library while its
/// `subpass` silently stayed at the pure-link call's own default-
/// initialized `0`, so `getRenderTargets` resolved subpass `0`'s one
/// color attachment instead, and every draw through the linked pipeline
/// failed `resolveDrawAttachments`'s "declared count matches render
/// target" check and marked the device lost.
TEST_F(GraphicsPipelineTest, LinksSubpassFromLibraryNotJustRenderPass) {
  VkAttachmentDescription Attachments[2]{};
  Attachments[0].format = VK_FORMAT_R8G8B8A8_UNORM;
  Attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
  Attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  Attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  Attachments[1].format = VK_FORMAT_D32_SFLOAT;
  Attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
  Attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  Attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;

  VkAttachmentReference ColorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference DepthRef{
      1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

  VkSubpassDescription Subpasses[2]{};
  // Subpass 0: color + depth, matching the failing CTS case's own
  // `depthColorRefs`-bound first subpass.
  Subpasses[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  Subpasses[0].colorAttachmentCount = 1;
  Subpasses[0].pColorAttachments = &ColorRef;
  Subpasses[0].pDepthStencilAttachment = &DepthRef;
  // Subpass 1: depth only, matching the failing case's own
  // `depthOnlySubpassRefs`-bound second subpass -- the one the linked
  // pipeline below actually targets.
  Subpasses[1].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  Subpasses[1].colorAttachmentCount = 0;
  Subpasses[1].pDepthStencilAttachment = &DepthRef;

  VkSubpassDependency Dependency{};
  Dependency.srcSubpass = 0;
  Dependency.dstSubpass = 1;
  Dependency.srcStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  Dependency.dstStageMask = Dependency.srcStageMask;
  Dependency.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  Dependency.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

  VkRenderPassCreateInfo PassInfo{};
  PassInfo.attachmentCount = 2;
  PassInfo.pAttachments = Attachments;
  PassInfo.subpassCount = 2;
  PassInfo.pSubpasses = Subpasses;
  PassInfo.dependencyCount = 1;
  PassInfo.pDependencies = &Dependency;
  VkRenderPass TwoSubpassPass = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateRenderPass(Device, &PassInfo, nullptr, &TwoSubpassPass),
            VK_SUCCESS);

  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(NoColorOutputFragmentSource);
  ASSERT_NE(Vertex, VK_NULL_HANDLE);
  ASSERT_NE(Fragment, VK_NULL_HANDLE);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = TwoSubpassPass;
  Info.subpass = 1;
  Blend.attachmentCount = 0;
  Blend.pAttachments = nullptr;
  VkPipelineDepthStencilStateCreateInfo DepthInfo{};
  DepthInfo.depthTestEnable = VK_TRUE;
  DepthInfo.depthWriteEnable = VK_TRUE;
  DepthInfo.depthCompareOp = VK_COMPARE_OP_LESS;
  Info.pDepthStencilState = &DepthInfo;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  // The pure-link call below deliberately supplies neither `renderPass`
  // nor `subpass` of its own -- exactly `finalPipelineCreateInfo`'s own
  // zero-initialized shape in the failing CTS case -- so the linked
  // pipeline's `subpass` can only come from folding in the libraries
  // above.
  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);
  EXPECT_EQ(fromHandle<Pipeline>(Handle)->kind(), Pipeline::Kind::Graphics);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle))
                ->colorAttachmentCount(),
            0u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
  vkDestroyRenderPass(Device, TwoSubpassPass, nullptr);
}

TEST_F(GraphicsPipelineTest, LinksDynamicDepthBiasEnableState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Raster.depthBiasEnable = VK_TRUE;
  VkDynamicState Dynamic = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE;
  VkPipelineDynamicStateCreateInfo DynamicInfo{};
  DynamicInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  DynamicInfo.dynamicStateCount = 1;
  DynamicInfo.pDynamicStates = &Dynamic;
  Info.pDynamicState = &DynamicInfo;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;
  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  auto *Graphics = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  DynamicGraphicsState DynamicState;
  DynamicState.DepthBiasEnable = false;
  EXPECT_FALSE(Graphics->buildExecutorPipeline(DynamicState)
                   .getRasterState()
                   .DepthBiasEnable);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// Regression test for roadmap L381: per the Vulkan spec's "Multiple
/// Pipeline Creation" rules, an application may destroy a `VkRenderPass`
/// as soon as every graphics-pipeline-library part needing it has been
/// built -- the final, pure-link call is not required to keep it alive,
/// and in practice a test framework's own internal state-tracking struct
/// may still carry the (now stale) handle in its `renderPass` field at
/// that point, exactly as `CreateInfo.renderPass` does below.
/// `getRenderTargets` used to always prefer this field, re-dereferencing
/// the dangling `VkRenderPass` handle at link time --
/// `dEQP-VK.pipeline.{fast_linked_library,pipeline_library}.misc.
/// compatible_render_pass`'s own genuine `SIGSEGV`. The fix caches each
/// library's own render target shape (format/sample-count, not the raw
/// handle) at library-build time, while the handle is still guaranteed
/// valid, and threads that cached value through linking instead.
TEST_F(GraphicsPipelineTest, LinksAfterOriginalRenderPassIsDestroyed) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  // A render pass private to this test (format-compatible with, but a
  // distinct object from, the fixture's own `Pass`), so it can be
  // destroyed mid-test without double-destroying the fixture's copy.
  VkAttachmentDescription Attachment{};
  Attachment.format = VK_FORMAT_R8G8B8A8_UNORM;
  Attachment.samples = VK_SAMPLE_COUNT_1_BIT;
  Attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  Attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkAttachmentReference ColorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription Subpass{};
  Subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  Subpass.colorAttachmentCount = 1;
  Subpass.pColorAttachments = &ColorRef;
  VkRenderPassCreateInfo PassInfo{};
  PassInfo.attachmentCount = 1;
  PassInfo.pAttachments = &Attachment;
  PassInfo.subpassCount = 1;
  PassInfo.pSubpasses = &Subpass;
  VkRenderPass TempPass = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateRenderPass(Device, &PassInfo, nullptr, &TempPass),
            VK_SUCCESS);

  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = TempPass;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  // Destroy the original render pass *before* linking -- the link call
  // below still carries its (now stale) handle in `LinkedCreateInfo.
  // renderPass`, matching the exact shape the failing CTS case's own
  // `GraphicsPipelineWrapper` leaves behind.
  vkDestroyRenderPass(Device, TempPass, nullptr);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = TempPass; // Stale; must not be dereferenced.

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);
  EXPECT_EQ(fromHandle<Pipeline>(Handle)->kind(), Pipeline::Kind::Graphics);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle))
                ->colorAttachmentCount(),
            1u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29m) A graphics-pipeline-library link whose render target was
/// declared through *dynamic rendering* rather than a `VkRenderPass`: the
/// fragment-output-interface part -- the one part
/// `VkGraphicsPipelineLibraryFlagBitsEXT` gives ownership of the render
/// target's attachment formats -- chains the only
/// `VkPipelineRenderingCreateInfo` in the whole build, and the linking call
/// itself supplies neither a render pass nor a rendering create info of its
/// own. Reproduces `dEQP-VK.pipeline.pipeline_library.graphics_library.
/// misc.other.null_rendering_create_info_ptr`'s own shape: before this row
/// the captured rendering info was dropped on the floor and the merged
/// pipeline was rejected outright for having no render target at all.
TEST_F(GraphicsPipelineTest, LinksADynamicRenderingFragmentOutputLibrary) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = VK_NULL_HANDLE;

  VkFormat ColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 1;
  Rendering.pColorAttachmentFormats = &ColorFormat;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
      &Rendering);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = VK_NULL_HANDLE;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle))
                ->colorAttachmentCount(),
            1u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (Roadmap L388) The library-linked counterpart of `L387`'s own
/// `AcceptsRemappedColorAttachmentLocationsFromPipelineCreateInfo`: CTS's
/// `GraphicsPipelineWrapper` chains a `VkRenderingAttachmentLocationInfo`
/// onto the fragment-output-interface library part's own create info (via
/// `setupFragmentOutputState`), never onto the final link call's -- so a
/// linked (as opposed to monolithic) pipeline must capture that remap at
/// library-creation time and thread it through the synthesized create
/// info, the same way `L381`'s `RenderTargets` is already threaded through
/// for the render-pass handle itself. Before this fix, `compileGraphics
/// Pipeline`'s own `findRenderingAttachmentLocationInfo(CreateInfo.pNext)`
/// search always came up empty for a linked pipeline (the synthesized
/// `CreateInfo` never carries the chain forward), so this exact shape was
/// rejected with "fragment stage has no integer output of 1-4 components
/// at location 0 (SV_Target0)" -- `dEQP-VK.renderpasses.dynamic_rendering.
/// graphics_pipeline_library.{suballocation,dedicated_allocation}.
/// attachment_allocation.roll.*`'s own 278 failures.
TEST_F(GraphicsPipelineTest,
       LinksRemappedColorAttachmentLocationsFromLibraryPart) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = VK_NULL_HANDLE;

  VkFormat ColorFormats[2] = {VK_FORMAT_R16_UINT, VK_FORMAT_R8G8B8A8_UNORM};
  std::array<VkPipelineColorBlendAttachmentState, 2> BlendAttachments{};
  for (auto &A : BlendAttachments)
    A.colorWriteMask = 0xF;
  Blend.attachmentCount = 2;
  Blend.pAttachments = BlendAttachments.data();

  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 2;
  Rendering.pColorAttachmentFormats = ColorFormats;

  // Attachment index 0 (the integer format) is unused by this subpass;
  // index 1 (`R8G8B8A8_UNORM`) is fed by the shader's own location-0
  // output -- without consulting this remap, `validateStageInterfaces`
  // assumes attachment index == location and looks up location 0 for the
  // *integer* attachment instead, exactly `L387`'s own error.
  uint32_t Locations[2] = {VK_ATTACHMENT_UNUSED, 0};
  VkRenderingAttachmentLocationInfo LocationInfo{};
  LocationInfo.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO;
  LocationInfo.colorAttachmentCount = 2;
  LocationInfo.pColorAttachmentLocations = Locations;
  LocationInfo.pNext = &Rendering;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  // The remap is chained onto the fragment-output-interface part alone,
  // mirroring CTS's own `setupFragmentOutputState` call site.
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
      &LocationInfo);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = VK_NULL_HANDLE;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle))
                ->colorAttachmentCount(),
            2u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L388 regression) A null `pColorAttachmentLocations` with a
/// nonzero `colorAttachmentCount` is the spec-legal way of spelling the
/// identity mapping (no remap) -- see `VkRenderingAttachmentLocationInfo`'s
/// own documentation. This is distinct from the struct being entirely
/// absent (also the identity mapping, handled by the `if` not matching at
/// all). Found via `dEQP-VK.renderpasses.dynamic_rendering.
/// graphics_pipeline_library.local_read.
/// null_color_attachment_location_with_locationinfo`: this session's first
/// `ColorAttachmentLocations` capture-side fix unconditionally read
/// `LocationInfo->pColorAttachmentLocations` without checking it for null,
/// so `std::vector::assign(nullptr, nullptr + N)` was undefined behavior
/// and crashed with `SIGSEGV` on this exact CTS case, a regression
/// introduced (and caught, within the same session) by the `L388` fix
/// itself.
TEST_F(GraphicsPipelineTest,
       LinksALibraryWithANullColorAttachmentLocationsArray) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = VK_NULL_HANDLE;

  VkFormat ColorFormats[1] = {VK_FORMAT_R8G8B8A8_UNORM};
  VkPipelineColorBlendAttachmentState BlendAttachment{};
  BlendAttachment.colorWriteMask = 0xF;
  Blend.attachmentCount = 1;
  Blend.pAttachments = &BlendAttachment;

  VkPipelineRenderingCreateInfo Rendering{};
  Rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  Rendering.colorAttachmentCount = 1;
  Rendering.pColorAttachmentFormats = ColorFormats;

  // `pColorAttachmentLocations == nullptr` with a nonzero
  // `colorAttachmentCount` means "identity mapping" per the spec -- must
  // not be dereferenced.
  VkRenderingAttachmentLocationInfo LocationInfo{};
  LocationInfo.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO;
  LocationInfo.colorAttachmentCount = 1;
  LocationInfo.pColorAttachmentLocations = nullptr;
  LocationInfo.pNext = &Rendering;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
      &LocationInfo);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = VK_NULL_HANDLE;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle))
                ->colorAttachmentCount(),
            1u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29m) Only the fragment-output-interface part owns the render
/// target's attachment formats, so a `VkPipelineRenderingCreateInfo`
/// chained onto any *other* part must be ignored entirely rather than
/// merged. `dEQP-VK.pipeline.pipeline_library.graphics_library.misc.other.
/// bad_rendering_create_info` makes this observable by chaining one whose
/// `pColorAttachmentFormats` is a non-null junk pointer with a nonzero
/// `colorAttachmentCount`: reading it at all would fault, and preferring it
/// over the fragment-output part's own would silently give the merged
/// pipeline the wrong attachment count.
TEST_F(GraphicsPipelineTest, IgnoresARenderingCreateInfoOnANonOutputLibrary) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);
  Info.renderPass = VK_NULL_HANDLE;

  VkPipelineRenderingCreateInfo BadRendering{};
  BadRendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  BadRendering.colorAttachmentCount = 2;
  BadRendering.pColorAttachmentFormats =
      reinterpret_cast<VkFormat *>(0xdeadbeef);

  VkFormat ColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo GoodRendering{};
  GoodRendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
  GoodRendering.colorAttachmentCount = 1;
  GoodRendering.pColorAttachmentFormats = &ColorFormat;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
      &BadRendering);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
      &BadRendering);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
      &GoodRendering);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = VK_NULL_HANDLE;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  EXPECT_EQ(static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle))
                ->colorAttachmentCount(),
            1u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29n) `VK_EXT_graphics_pipeline_library` lets a library itself
/// be built by *linking other libraries* -- a library create call may chain
/// its own `VkPipelineLibraryCreateInfoKHR` -- so a real pipeline-library
/// build is a tree, not a flat list. This is the intermediate node's own
/// shape: a library declaring no `VkGraphicsPipelineLibraryCreateInfoEXT::
/// flags` at all, whose entire contents come from two linked children.
/// Reproduces `dEQP-VK.pipeline.pipeline_library.graphics_library.fast.
/// 0_00_11_11`'s own inner nodes, where before this row the child state was
/// dropped and the eventual root link failed for want of a vertex stage.
TEST_F(GraphicsPipelineTest, CapturesStateOfLibrariesLinkedIntoALibrary) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);

  // An intermediate library owning no part of its own, aggregating the two
  // above.
  VkPipeline Children[2] = {VertexInputLib, PreRasterLib};
  VkPipelineLibraryCreateInfoKHR ChildLinkInfo{};
  ChildLinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  ChildLinkInfo.libraryCount = 2;
  ChildLinkInfo.pLibraries = Children;
  VkPipeline AggregateLib = createLibrary(Device, Info, 0, &ChildLinkInfo);

  auto *Lib = static_cast<GraphicsPipelineLibrary *>(
      fromHandle<Pipeline>(AggregateLib));
  EXPECT_EQ(
      Lib->state().Flags,
      static_cast<VkGraphicsPipelineLibraryFlagsEXT>(
          VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT |
          VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT));
  EXPECT_FALSE(Lib->state().PreRasterizationStages.empty());

  vkDestroyPipeline(Device, AggregateLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29n) The whole point of the capture above: a root link against
/// a *nested* library tree must produce the same executable pipeline a flat
/// four-library link does. Here each of two intermediate libraries owns one
/// part and links one leaf that owns another, so no library in the build
/// declares more than one bit itself and the root declares none.
TEST_F(GraphicsPipelineTest, LinksANestedLibraryTreeIntoAnExecutablePipeline) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  VkPipelineLibraryCreateInfoKHR PreRasterLinkInfo{};
  PreRasterLinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  PreRasterLinkInfo.libraryCount = 1;
  PreRasterLinkInfo.pLibraries = &VertexInputLib;
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
      &PreRasterLinkInfo);

  VkPipelineLibraryCreateInfoKHR FragmentLinkInfo{};
  FragmentLinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  FragmentLinkInfo.libraryCount = 1;
  FragmentLinkInfo.pLibraries = &FragmentOutputLib;
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
      &FragmentLinkInfo);

  VkPipeline Roots[2] = {PreRasterLib, FragmentLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 2;
  LinkInfo.pLibraries = Roots;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  EXPECT_EQ(fromHandle<Pipeline>(Handle)->kind(), Pipeline::Kind::Graphics);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29c) A pipeline linked from libraries is a real, bindable
/// `GraphicsPipeline` -- `vkCmdBindPipeline`'s own `Kind::GraphicsLibrary`
/// guard (`CommandBuffer.cpp`) must not reject it the way it rejects an
/// unlinked library.
TEST_F(GraphicsPipelineTest, LinkedPipelineIsBindable) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);

  VkCommandPoolCreateInfo PoolInfo{};
  VkCommandPool Pool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo AllocInfo{};
  AllocInfo.commandPool = Pool;
  AllocInfo.commandBufferCount = 1;
  VkCommandBuffer Cmd = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &Cmd), VK_SUCCESS);
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(Cmd, &BeginInfo), VK_SUCCESS);
  vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, Handle);
  ASSERT_EQ(vkEndCommandBuffer(Cmd), VK_SUCCESS);

  vkDestroyCommandPool(Device, Pool, nullptr);
  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29c) The spec permits a pipeline that is partially monolithic
/// and partially library: this links only the vertex-input-interface and
/// pre-rasterization-shaders parts from libraries, while supplying the
/// fragment stage and color-blend state directly on the linking call
/// itself.
TEST_F(GraphicsPipelineTest, LinksPartiallyMonolithicPartiallyLibraryMix) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);

  VkPipeline Libraries[2] = {VertexInputLib, PreRasterLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 2;
  LinkInfo.pLibraries = Libraries;

  // Supply the fragment stage and its state directly, unlinked.
  VkPipelineShaderStageCreateInfo FragmentStage{};
  FragmentStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  FragmentStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  FragmentStage.module = Fragment;
  FragmentStage.pName = "main";

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.stageCount = 1;
  LinkedCreateInfo.pStages = &FragmentStage;
  LinkedCreateInfo.pColorBlendState = &Blend;
  LinkedCreateInfo.pMultisampleState = &Multisample;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);
  EXPECT_EQ(fromHandle<Pipeline>(Handle)->kind(), Pipeline::Kind::Graphics);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29i) A `PRE_RASTERIZATION_SHADERS_BIT` library part whose
/// vertex stage used H29d's own inline-shader-module path (a null
/// `module` with a chained `VkShaderModuleCreateInfo`, rather than a
/// separately-created `VkShaderModule`) must still compile correctly once
/// linked -- `captureGraphicsPipelineLibraryState`'s own deep copy of each
/// stage (`captureLibraryStage`) must capture the inline module's SPIR-V
/// words themselves, not just `VkPipelineShaderStageCreateInfo::module`
/// (null in this case) and drop the chained `VkShaderModuleCreateInfo` the
/// application's own `pCreateInfos[I]` need not outlive. Reproduces the
/// exact "pipeline stage has a null VkShaderModule and no chained
/// VkShaderModuleCreateInfo to compile inline" failure real CTS
/// `graphics_library.*` `fast.*` cases hit before this fix.
TEST_F(GraphicsPipelineTest, LinksLibraryWithInlineVertexShaderModule) {
  std::vector<uint32_t> VertexWords = assembleSPIRV(VertexSource);
  ASSERT_FALSE(VertexWords.empty());
  VkShaderModuleCreateInfo InlineVertexModuleInfo{};
  InlineVertexModuleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  InlineVertexModuleInfo.codeSize = VertexWords.size() * sizeof(uint32_t);
  InlineVertexModuleInfo.pCode = VertexWords.data();

  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(VK_NULL_HANDLE, Fragment);
  Stages[0].pNext = &InlineVertexModuleInfo;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  // The originating VkGraphicsPipelineCreateInfo (and everything it
  // points to, including InlineVertexModuleInfo/VertexWords) need not
  // outlive vkCreateGraphicsPipelines: dropping Stages[0].pNext here
  // mirrors the application freeing its own pCreateInfos[I] contents
  // before this call links the libraries together.
  Stages[0].pNext = nullptr;

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);
  ASSERT_NE(Handle, VK_NULL_HANDLE);
  EXPECT_EQ(fromHandle<Pipeline>(Handle)->kind(), Pipeline::Kind::Graphics);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
}

/// (roadmap L340) A `PRE_RASTERIZATION_SHADERS_BIT` library part whose
/// `pTessellationState` chains a
/// `VkPipelineTessellationDomainOriginStateCreateInfo` requesting
/// `VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT` must still produce the
/// winding-flip `FlipsTessellationWindingForLowerLeftDomainOrigin` (above)
/// confirms for a monolithic pipeline, once linked. Before this fix,
/// `captureGraphicsPipelineLibraryState` stripped `pTessellationState`'s
/// entire `pNext` chain when deep-copying it for later relinking --
/// including this very struct -- so the domain origin request was
/// silently dropped and the linked pipeline fell back to the spec
/// default (`UPPER_LEFT`), reproducing the real CTS failure in
/// `dEQP-VK.tessellation.misc_draw.switch_domain_origin_*_fast_lib`.
TEST_F(GraphicsPipelineTest,
       LinksLibraryWithLowerLeftTessellationDomainOrigin) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule TessControl = createModule(TessControlSource);
  VkShaderModule TessEval = createModule(TessEvalSource);
  VkShaderModule Fragment = createModule(FragmentSource);

  VkGraphicsPipelineCreateInfo Info =
      makeTessellationCreateInfo(Vertex, TessControl, TessEval, Fragment);
  VkPipelineTessellationDomainOriginStateCreateInfo DomainOrigin{};
  DomainOrigin.sType =
      VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO;
  DomainOrigin.domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT;
  Tessellation.pNext = &DomainOrigin;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  // Mirrors an application freeing its own pCreateInfos[I] (and
  // everything it points to, including DomainOrigin) before linking --
  // the library part's own capture must have already deep-copied
  // whatever it needs from this struct.
  Tessellation.pNext = nullptr;

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  const feme::graphics::GraphicsPipeline Executor =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{});
  EXPECT_EQ(Executor.getTessellationState().OutputPrimitive,
            feme::graphics::TessOutputPrimitive::TriangleCw);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, TessEval, nullptr);
  vkDestroyShaderModule(Device, TessControl, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap L419(s)) A `PRE_RASTERIZATION_SHADERS_BIT` library part whose
/// `pRasterizationState` chains a
/// `VkPipelineRasterizationStateStreamCreateInfoEXT` requesting a
/// non-zero `rasterizationStream` must still resolve to that same
/// `RasterState::RasterizationStream` once linked, exactly as
/// `TranslatesRasterizationStateStream` (above) confirms for a monolithic
/// pipeline. Before this fix, `captureGraphicsPipelineLibraryState`
/// stripped `pRasterizationState`'s entire `pNext` chain when
/// deep-copying it for later relinking -- including this very struct --
/// so the requested stream was silently dropped and the linked pipeline
/// fell back to the spec default (stream 0), reproducing the real CTS
/// failure in `dEQP-VK.transform_feedback.simple_{fast,optimized}_gpl.
/// streams_*` (roadmap `H173(c)`).
TEST_F(GraphicsPipelineTest, LinksLibraryWithNonZeroRasterizationStream) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipelineRasterizationStateStreamCreateInfoEXT StreamState{};
  StreamState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT;
  StreamState.rasterizationStream = 2;
  Raster.pNext = &StreamState;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  // Mirrors an application freeing its own pCreateInfos[I] (and
  // everything it points to, including StreamState) before linking --
  // the library part's own capture must have already deep-copied
  // whatever it needs from this struct.
  Raster.pNext = nullptr;

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  feme::graphics::RasterState Resolved =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{}).getRasterState();
  EXPECT_EQ(Resolved.RasterizationStream, 2u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap ENV6(b)) A `PRE_RASTERIZATION_SHADERS_BIT` library part whose
/// `pRasterizationState` chains a
/// `VkPipelineRasterizationLineStateCreateInfoKHR` requesting a non-default
/// line rasterization mode and stipple pattern must still resolve to that
/// same `RasterState::LineMode`/`StippledLineEnable`/`StippleFactor`/
/// `StipplePattern` once linked, mirroring
/// `LinksLibraryWithNonZeroRasterizationStream` (above) for this other
/// `pRasterizationState`-chained struct. Before this fix,
/// `captureGraphicsPipelineLibraryState` stripped `pRasterizationState`'s
/// entire `pNext` chain when deep-copying it for later relinking --
/// including this struct -- so the requested line state was silently
/// dropped once linked, reproducing the real CTS failure in
/// `dEQP-VK.pipeline.{fast_linked_library,pipeline_library}.extended_
/// dynamic_state.*.line_stipple_params`.
TEST_F(GraphicsPipelineTest, LinksLibraryWithLineStippleState) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipelineRasterizationLineStateCreateInfoKHR LineState{};
  LineState.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR;
  LineState.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_BRESENHAM_KHR;
  LineState.stippledLineEnable = VK_TRUE;
  LineState.lineStippleFactor = 3;
  LineState.lineStipplePattern = 0x5555;
  Raster.pNext = &LineState;

  VkPipeline VertexInputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
  VkPipeline PreRasterLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
  VkPipeline FragmentLib = createLibrary(
      Device, Info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
  VkPipeline FragmentOutputLib = createLibrary(
      Device, Info,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);

  // Mirrors an application freeing its own pCreateInfos[I] (and
  // everything it points to, including LineState) before linking -- the
  // library part's own capture must have already deep-copied whatever it
  // needs from this struct.
  Raster.pNext = nullptr;

  VkPipeline Libraries[4] = {VertexInputLib, PreRasterLib, FragmentLib,
                             FragmentOutputLib};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 4;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo{};
  LinkedCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  LinkedCreateInfo.pNext = &LinkInfo;
  LinkedCreateInfo.layout = Layout;
  LinkedCreateInfo.renderPass = Pass;

  VkPipeline Handle = VK_NULL_HANDLE;
  ASSERT_EQ(create(LinkedCreateInfo, Handle), VK_SUCCESS);

  auto *Pipe = static_cast<GraphicsPipeline *>(fromHandle<Pipeline>(Handle));
  feme::graphics::RasterState Resolved =
      Pipe->buildExecutorPipeline(DynamicGraphicsState{}).getRasterState();
  EXPECT_EQ(Resolved.LineMode, feme::graphics::LineRasterizationMode::Bresenham);
  EXPECT_TRUE(Resolved.StippledLineEnable);
  EXPECT_EQ(Resolved.StippleFactor, 3u);
  EXPECT_EQ(Resolved.StipplePattern, 0x5555u);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyPipeline(Device, FragmentOutputLib, nullptr);
  vkDestroyPipeline(Device, FragmentLib, nullptr);
  vkDestroyPipeline(Device, PreRasterLib, nullptr);
  vkDestroyPipeline(Device, VertexInputLib, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29c) `VkPipelineLibraryCreateInfoKHR::pLibraries` must each
/// name a real `GraphicsPipelineLibrary` -- naming an already-complete,
/// non-library `VkPipeline` is a creation-time error, not something the
/// merge silently tolerates.
TEST_F(GraphicsPipelineTest, RejectsLinkingANonLibraryPipelineHandle) {
  VkShaderModule Vertex = createModule(VertexSource);
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(Vertex, Fragment);

  VkPipeline Monolithic = VK_NULL_HANDLE;
  ASSERT_EQ(create(Info, Monolithic), VK_SUCCESS);

  VkPipeline Libraries[1] = {Monolithic};
  VkPipelineLibraryCreateInfoKHR LinkInfo{};
  LinkInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
  LinkInfo.libraryCount = 1;
  LinkInfo.pLibraries = Libraries;

  VkGraphicsPipelineCreateInfo LinkedCreateInfo = Info;
  LinkedCreateInfo.pNext = &LinkInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(LinkedCreateInfo, Handle), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Handle, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Monolithic, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
  vkDestroyShaderModule(Device, Vertex, nullptr);
}

/// (roadmap H29d) `VK_EXT_graphics_pipeline_library` legalizes a null
/// `VkPipelineShaderStageCreateInfo::module` with a chained
/// `VkShaderModuleCreateInfo` for a graphics stage too, not just compute --
/// exercises `resolveShaderStageModule`'s inline path through
/// `compileGraphicsStage` (via the real `vkCreateGraphicsPipelines` entry
/// point), mixed with a normal, separately-created fragment module (the
/// spec permits mixing inline and handle-based stage modules freely within
/// one pipeline).
TEST_F(GraphicsPipelineTest, CompilesInlineShaderModuleVertexStage) {
  std::vector<uint32_t> VertexWords = assembleSPIRV(VertexSource);
  ASSERT_FALSE(VertexWords.empty());
  VkShaderModuleCreateInfo InlineVertexModuleInfo{};
  InlineVertexModuleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  InlineVertexModuleInfo.codeSize = VertexWords.size() * sizeof(uint32_t);
  InlineVertexModuleInfo.pCode = VertexWords.data();

  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(VK_NULL_HANDLE, Fragment);
  Stages[0].pNext = &InlineVertexModuleInfo;

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_SUCCESS);
  EXPECT_NE(Handle, VK_NULL_HANDLE);

  vkDestroyPipeline(Device, Handle, nullptr);
  vkDestroyShaderModule(Device, Fragment, nullptr);
}

/// A null vertex-stage `module` with no chained `VkShaderModuleCreateInfo`
/// at all is still rejected cleanly, not treated as an inline-module
/// request with nothing to compile.
TEST_F(GraphicsPipelineTest, RejectsNullVertexModuleWithNoInlineShaderInfo) {
  VkShaderModule Fragment = createModule(FragmentSource);
  VkGraphicsPipelineCreateInfo Info = makeCreateInfo(VK_NULL_HANDLE, Fragment);

  VkPipeline Handle = VK_NULL_HANDLE;
  EXPECT_EQ(create(Info, Handle), VK_ERROR_INITIALIZATION_FAILED);
  EXPECT_EQ(Handle, VK_NULL_HANDLE);

  vkDestroyShaderModule(Device, Fragment, nullptr);
}

} // namespace
