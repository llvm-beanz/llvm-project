//===- CommandBufferTest.cpp - Command pool/buffer + dispatch tests -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#define VK_NO_PROTOTYPES
#include "CommandBuffer.h"
#include "Buffer.h"
#include "Descriptor.h"
#include "EntryPoints.h"
#include "Icd.h"
#include "Objects.h"
#include "Pipeline.h"

#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/CPU/JITEngine.h"

#include "mlir/Dialect/SPIRV/IR/SPIRVDialect.h"
#include "mlir/Dialect/SPIRV/IR/SPIRVOps.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/IR/OwningOpRef.h"
#include "mlir/Parser/Parser.h"
#include "mlir/Target/SPIRV/Serialization.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/Error.h"
#include "llvm/Testing/Support/Error.h"

#include "gtest/gtest.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>

using namespace feme::vulkan;

namespace {

std::vector<uint32_t> assembleSPIRV(llvm::StringRef Source) {
  mlir::MLIRContext Ctx;
  Ctx.loadDialect<mlir::spirv::SPIRVDialect>();
  mlir::OwningOpRef<mlir::spirv::ModuleOp> Module =
      mlir::parseSourceString<mlir::spirv::ModuleOp>(Source, &Ctx);
  if (!Module)
    return {};
  llvm::SmallVector<uint32_t, 64> Binary;
  if (mlir::failed(mlir::spirv::serialize(*Module, Binary)))
    return {};
  return std::vector<uint32_t>(Binary.begin(), Binary.end());
}

const char *kEmptyComputeShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.func @main() -> () "None" {
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// V4 ("broader subgroup ... coverage"): reads the `SubgroupSize` and
/// `SubgroupLocalInvocationId` builtins and writes both into a
/// `StorageBuffer` -- exercises the CPU target's lowering of
/// `llvm.spv.subgroup.size`/`llvm.spv.subgroup.local.invocation.id`
/// (feme::cpu::SIMDizePass's `classifyWaveCall`/`classifyBuiltin`) end to
/// end through a real dispatch, closing a gap where those two builtins
/// converted to intrinsic calls with no CPU-target lowering at all (see
/// "Builtin and execution-shape mapping" in feme/docs/FeMeVulkanDesign.md).
const char *kSubgroupBuiltinShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, GroupNonUniform], []> {
  spirv.GlobalVariable @size built_in("SubgroupSize") : !spirv.ptr<i32, Input>
  spirv.GlobalVariable @lane built_in("SubgroupLocalInvocationId") : !spirv.ptr<i32, Input>
  spirv.GlobalVariable @out bind(0, 0) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @size : !spirv.ptr<i32, Input>
    %size = spirv.Load "Input" %0 : i32
    %1 = spirv.mlir.addressof @lane : !spirv.ptr<i32, Input>
    %lane = spirv.Load "Input" %1 : i32
    %2 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %ac0 = spirv.AccessChain %2[%c0, %c0] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<i32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac0, %size : i32
    %ac1 = spirv.AccessChain %2[%c0, %c1] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<i32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac1, %lane : i32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @size, @lane, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// (roadmap L106) Writes `LocalInvocationId` (always `(0, 0, 0)` since the
/// `LocalSizeId` spec constants' *default* values are all `1`) into
/// `out[idx]`, where `idx` is `WorkgroupId` linearized against a fixed
/// `(2, 7, 3)` group count -- reproduces `dEQP-VK.compute.pipeline.
/// builtin_var.local_invocation_id`'s own shape exactly: a `LocalSizeId`
/// (not a literal `LocalSize`) execution mode with unoverridden spec
/// constants, since glslang emits both a literal `local_size_x = 1` *and*
/// a `local_size_x_id = 0` for this family (see genBuiltinVarSource's
/// "force it to be specialized" comment) -- merging into a `LocalSizeId`
/// execution mode whose spec constants simply default to the literal
/// value when the pipeline never overrides them.
const char *kLocalSizeOneBuiltinVarShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.SpecConstant @wgx = 1 : i32
  spirv.SpecConstant @wgy = 1 : i32
  spirv.SpecConstant @wgz = 1 : i32
  spirv.GlobalVariable @lid built_in("LocalInvocationId") : !spirv.ptr<vector<3xi32>, Input>
  spirv.GlobalVariable @gid built_in("GlobalInvocationId") : !spirv.ptr<vector<3xi32>, Input>
  spirv.GlobalVariable @stride bind(0, 0) : !spirv.ptr<!spirv.struct<(vector<2xi32> [0]), Block>, Uniform>
  spirv.GlobalVariable @out bind(0, 1) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<vector<3xi32>, stride=16> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %lidp = spirv.mlir.addressof @lid : !spirv.ptr<vector<3xi32>, Input>
    %lidv = spirv.Load "Input" %lidp : vector<3xi32>
    %gidp = spirv.mlir.addressof @gid : !spirv.ptr<vector<3xi32>, Input>
    %gidv = spirv.Load "Input" %gidp : vector<3xi32>
    %gx = spirv.CompositeExtract %gidv[0 : i32] : vector<3xi32>
    %gy = spirv.CompositeExtract %gidv[1 : i32] : vector<3xi32>
    %gz = spirv.CompositeExtract %gidv[2 : i32] : vector<3xi32>
    %c0 = spirv.Constant 0 : i32
    %stridep = spirv.mlir.addressof @stride : !spirv.ptr<!spirv.struct<(vector<2xi32> [0]), Block>, Uniform>
    %strideac = spirv.AccessChain %stridep[%c0] : !spirv.ptr<!spirv.struct<(vector<2xi32> [0]), Block>, Uniform>, i32 -> !spirv.ptr<vector<2xi32>, Uniform>
    %stridev = spirv.Load "Uniform" %strideac : vector<2xi32>
    %sx = spirv.CompositeExtract %stridev[0 : i32] : vector<2xi32>
    %sy = spirv.CompositeExtract %stridev[1 : i32] : vector<2xi32>
    %t1 = spirv.IMul %sx, %gz : i32
    %t2 = spirv.IMul %sy, %gy : i32
    %t3 = spirv.IAdd %t1, %t2 : i32
    %idx = spirv.IAdd %t3, %gx : i32
    %outp = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<vector<3xi32>, stride=16> [0]), Block>, StorageBuffer>
    %ac = spirv.AccessChain %outp[%c0, %idx] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<vector<3xi32>, stride=16> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<vector<3xi32>, StorageBuffer>
    spirv.Store "StorageBuffer" %ac, %lidv : vector<3xi32>
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @lid, @gid, @stride, @out
  spirv.ExecutionModeId @main "LocalSizeId" @wgx, @wgy, @wgz
}
)mlir";

/// Reads `in[gid.x]`, adds one, and writes the result to `out[gid.x]` --
/// two flat (non-aggregate) `i32` `StorageBuffer` bindings in one
/// descriptor set, matching V2's own "run a Vulkan compute shader that
/// reads and writes storage buffers" scenario.
const char *kStorageBufferCopyShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @gid built_in("GlobalInvocationId") : !spirv.ptr<vector<3xi32>, Input>
  spirv.GlobalVariable @in bind(0, 0) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
  spirv.GlobalVariable @out bind(0, 1) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @gid : !spirv.ptr<vector<3xi32>, Input>
    %1 = spirv.Load "Input" %0 : vector<3xi32>
    %idx = spirv.CompositeExtract %1[0 : i32] : vector<3xi32>
    %2 = spirv.mlir.addressof @in : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
    %c0 = spirv.Constant 0 : i32
    %ac_in = spirv.AccessChain %2[%c0, %idx] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<i32, StorageBuffer>
    %v = spirv.Load "StorageBuffer" %ac_in : i32
    %c1 = spirv.Constant 1 : i32
    %v2 = spirv.IAdd %v, %c1 : i32
    %3 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
    %ac_out = spirv.AccessChain %3[%c0, %idx] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<i32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac_out, %v2 : i32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @gid, @in, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// (Roadmap R30 / V5) Samples a bound 2D sampled image through a separate
/// bound sampler and writes the four resulting components to a
/// `StorageBuffer` -- the first shader in this ICD that *consumes* an
/// image, which V5 could only create and copy. An explicit LOD is used
/// rather than an implicit one because a compute shader has no fragment
/// derivatives to compute one from.
const char *kSampledImageShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @img bind(0, 0) : !spirv.ptr<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
  spirv.GlobalVariable @samp bind(0, 1) : !spirv.ptr<!spirv.sampler, UniformConstant>
  spirv.GlobalVariable @out bind(0, 2) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @img : !spirv.ptr<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
    %image = spirv.Load "UniformConstant" %0 : !spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>
    %1 = spirv.mlir.addressof @samp : !spirv.ptr<!spirv.sampler, UniformConstant>
    %sampler = spirv.Load "UniformConstant" %1 : !spirv.sampler
    %si = spirv.SampledImage %image, %sampler : !spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, !spirv.sampler -> !spirv.sampled_image<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>>
    %uv = spirv.Constant dense<[7.500000e-01, 7.500000e-01]> : vector<2xf32>
    %lod = spirv.Constant 0.000000e+00 : f32
    %texel = spirv.ImageSampleExplicitLod %si, %uv ["Lod"], %lod : !spirv.sampled_image<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>>, vector<2xf32>, f32 -> vector<4xf32>
    %2 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %c2 = spirv.Constant 2 : i32
    %c3 = spirv.Constant 3 : i32
    %r = spirv.CompositeExtract %texel[0 : i32] : vector<4xf32>
    %g = spirv.CompositeExtract %texel[1 : i32] : vector<4xf32>
    %b = spirv.CompositeExtract %texel[2 : i32] : vector<4xf32>
    %a = spirv.CompositeExtract %texel[3 : i32] : vector<4xf32>
    %ac0 = spirv.AccessChain %2[%c0, %c0] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac0, %r : f32
    %ac1 = spirv.AccessChain %2[%c0, %c1] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac1, %g : f32
    %ac2 = spirv.AccessChain %2[%c0, %c2] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac2, %b : f32
    %ac3 = spirv.AccessChain %2[%c0, %c3] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac3, %a : f32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @img, @samp, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// (Roadmap H7b-a) The `TextureCubeArray` counterpart of
/// `kSampledImageShader`: samples a bound `Dim::Cube`, `Arrayed` sampled
/// image at a fixed direction vector (+Z axis) and cube-array element 1,
/// writing the four resulting components to a `StorageBuffer`. This is
/// the first shader in this ICD with a real `Cube`/`CubeArray`-dimensioned
/// SPIR-V handle -- `SPIRVResourceLowering.cpp`'s `classifySampledImage2DHandle`
/// rejected every such handle before this roadmap row.
const char *kCubeArraySampledImageShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader, ImageCubeArray], []> {
  spirv.GlobalVariable @img bind(0, 0) : !spirv.ptr<!spirv.image<f32, Cube, NoDepth, Arrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
  spirv.GlobalVariable @samp bind(0, 1) : !spirv.ptr<!spirv.sampler, UniformConstant>
  spirv.GlobalVariable @out bind(0, 2) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @img : !spirv.ptr<!spirv.image<f32, Cube, NoDepth, Arrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
    %image = spirv.Load "UniformConstant" %0 : !spirv.image<f32, Cube, NoDepth, Arrayed, SingleSampled, NeedSampler, Unknown>
    %1 = spirv.mlir.addressof @samp : !spirv.ptr<!spirv.sampler, UniformConstant>
    %sampler = spirv.Load "UniformConstant" %1 : !spirv.sampler
    %si = spirv.SampledImage %image, %sampler : !spirv.image<f32, Cube, NoDepth, Arrayed, SingleSampled, NeedSampler, Unknown>, !spirv.sampler -> !spirv.sampled_image<!spirv.image<f32, Cube, NoDepth, Arrayed, SingleSampled, NeedSampler, Unknown>>
    %dirandlayer = spirv.Constant dense<[0.000000e+00, 0.000000e+00, 1.000000e+00, 1.000000e+00]> : vector<4xf32>
    %lod = spirv.Constant 0.000000e+00 : f32
    %texel = spirv.ImageSampleExplicitLod %si, %dirandlayer ["Lod"], %lod : !spirv.sampled_image<!spirv.image<f32, Cube, NoDepth, Arrayed, SingleSampled, NeedSampler, Unknown>>, vector<4xf32>, f32 -> vector<4xf32>
    %2 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %c2 = spirv.Constant 2 : i32
    %c3 = spirv.Constant 3 : i32
    %r = spirv.CompositeExtract %texel[0 : i32] : vector<4xf32>
    %g = spirv.CompositeExtract %texel[1 : i32] : vector<4xf32>
    %b = spirv.CompositeExtract %texel[2 : i32] : vector<4xf32>
    %a = spirv.CompositeExtract %texel[3 : i32] : vector<4xf32>
    %ac0 = spirv.AccessChain %2[%c0, %c0] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac0, %r : f32
    %ac1 = spirv.AccessChain %2[%c0, %c1] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac1, %g : f32
    %ac2 = spirv.AccessChain %2[%c0, %c2] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac2, %b : f32
    %ac3 = spirv.AccessChain %2[%c0, %c3] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac3, %a : f32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @img, @samp, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// V3: reads a single `StorageBuffer` element, adds a `PushConstant`
/// block's sole `i32` member, and writes the result back -- exercises the
/// "combined" push-constant + bound-resource lowering path end to end
/// through a real dispatch (see
/// `feme::cpu::SPIRVResourceLoweringPass`'s own header comment for that
/// combination).
const char *kPushConstantAddShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @buf bind(0, 0) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
  spirv.GlobalVariable @pc : !spirv.ptr<!spirv.struct<(i32 [0])>, PushConstant>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @buf : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
    %c0 = spirv.Constant 0 : i32
    %ac = spirv.AccessChain %0[%c0, %c0] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<i32, StorageBuffer>
    %v = spirv.Load "StorageBuffer" %ac : i32
    %1 = spirv.mlir.addressof @pc : !spirv.ptr<!spirv.struct<(i32 [0])>, PushConstant>
    %pcac = spirv.AccessChain %1[%c0] : !spirv.ptr<!spirv.struct<(i32 [0])>, PushConstant>, i32 -> !spirv.ptr<i32, PushConstant>
    %pcv = spirv.Load "PushConstant" %pcac : i32
    %v2 = spirv.IAdd %v, %pcv : i32
    spirv.Store "StorageBuffer" %ac, %v2 : i32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @buf, @pc
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// V4: reads one texel (a compile-time-constant coordinate: this milestone
/// stops at "widening a divergent, vector-valued resource result" being a
/// pre-existing, documented `feme::cpu::SIMDizePass` gap -- see the
/// `Deviation` note in FeMeVulkanDesign.md's V4 status for the full
/// writeup) from a uniform texel buffer (`Buffer<float4>` in HLSL --
/// `OpImageFetch`, Sampled == 1), adds a constant, and writes the result to
/// a storage texel buffer (`RWBuffer<float4>` -- `OpImageWrite`,
/// Sampled == 2). Exercises both texel-buffer descriptor kinds' shader-side
/// lowering (`classifyTexelBufferHandle`'s `TexelUniform`/`TexelStorage`) in
/// one real dispatch.
const char *kTexelBufferAddShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @in bind(0, 0) : !spirv.ptr<!spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>, UniformConstant>
  spirv.GlobalVariable @out bind(0, 1) : !spirv.ptr<!spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>, UniformConstant>
  spirv.func @main() -> () "None" {
    %idx = spirv.Constant 0 : i32
    %2 = spirv.mlir.addressof @in : !spirv.ptr<!spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>, UniformConstant>
    %img_in = spirv.Load "UniformConstant" %2 : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>
    %v = spirv.ImageFetch %img_in, %idx : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>, i32 -> vector<4xf32>
    %one = spirv.Constant dense<1.0> : vector<4xf32>
    %v2 = spirv.FAdd %v, %one : vector<4xf32>
    %3 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>, UniformConstant>
    %img_out = spirv.Load "UniformConstant" %3 : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>
    spirv.ImageWrite %img_out, %idx, %v2 : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>, i32, vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @in, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// V4: the `<4 x i32>` (integer-format) counterpart of
/// `kTexelBufferAddShader` above -- reads one texel from a `Rgba32ui`
/// uniform texel buffer, adds a constant, and writes it to a `Rgba32i`
/// storage texel buffer, exercising `isSupportedTexelElementType`'s (V4)
/// `<4 x i32>` acceptance and `femeCpuResourceLoadTypedV4I32`/
/// `StoreTypedV4I32` end to end. The in/out images intentionally use
/// different (both 32-bit-identity) integer formats to prove the
/// conversion is keyed off each descriptor's own bound `Format`, not
/// baked into the shader.
const char *kIntTexelBufferAddShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @in bind(0, 0) : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32ui>, UniformConstant>
  spirv.GlobalVariable @out bind(0, 1) : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32i>, UniformConstant>
  spirv.func @main() -> () "None" {
    %idx = spirv.Constant 0 : i32
    %2 = spirv.mlir.addressof @in : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32ui>, UniformConstant>
    %img_in = spirv.Load "UniformConstant" %2 : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32ui>
    %v = spirv.ImageFetch %img_in, %idx : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32ui>, i32 -> vector<4xi32>
    %one = spirv.Constant dense<1> : vector<4xi32>
    %v2 = spirv.IAdd %v, %one : vector<4xi32>
    %3 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32i>, UniformConstant>
    %img_out = spirv.Load "UniformConstant" %3 : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32i>
    spirv.ImageWrite %img_out, %idx, %v2 : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32i>, i32, vector<4xi32>
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @in, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// (Roadmap L9) The *scalar* (single-channel-format) counterpart of
/// `kIntTexelBufferAddShader` above -- reads one texel from an `R32ui`
/// uniform texel buffer and writes it to an `R32i` storage texel buffer,
/// exercising `isSupportedTexelElementType`'s scalar `i32` acceptance and
/// the new `femeCpuResourceLoadTypedI32`/`StoreTypedI32` runtime helpers
/// end to end. Unlike `kIntTexelBufferAddShader`'s `vector<4xi32>` shape,
/// `OpImageFetch` still returns a full `vector<4xi32>` per SPIR-V's own
/// spec regardless of the single-channel format (so the fetch result is
/// narrowed with `spirv.CompositeExtract`), but `OpImageWrite`'s own Texel
/// operand takes exactly the shader-declared scalar `i32` -- the real
/// SPIR-V asymmetry roadmap L9's own investigation found.
const char *kIntScalarTexelBufferAddShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @in bind(0, 0) : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, R32ui>, UniformConstant>
  spirv.GlobalVariable @out bind(0, 1) : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, R32i>, UniformConstant>
  spirv.func @main() -> () "None" {
    %idx = spirv.Constant 0 : i32
    %2 = spirv.mlir.addressof @in : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, R32ui>, UniformConstant>
    %img_in = spirv.Load "UniformConstant" %2 : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, R32ui>
    %v4 = spirv.ImageFetch %img_in, %idx : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, R32ui>, i32 -> vector<4xi32>
    %v = spirv.CompositeExtract %v4[0 : i32] : vector<4xi32>
    %one = spirv.Constant 1 : i32
    %v2 = spirv.IAdd %v, %one : i32
    %3 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, R32i>, UniformConstant>
    %img_out = spirv.Load "UniformConstant" %3 : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, R32i>
    spirv.ImageWrite %img_out, %idx, %v2 : !spirv.image<i32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, R32i>, i32, i32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @in, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// (Roadmap L12b) An *array* of two uniform texel buffers (binding 0),
/// dynamically indexed by a `PushConstant`-supplied index -- not a
/// compile-time constant -- confirming `shaderUniformTexelBufferArray
/// DynamicIndexing`'s real end-to-end support: `ResourceArrayAccessChain
/// Pattern` (roadmap L12a) already threads an arbitrary SSA index value
/// through to `llvm.spv.resource.handlefrombinding`'s own `Index` operand,
/// and `SPIRVResourceLowering.cpp`'s `BoundHandle::Handle`'s own comment
/// already documents that this array index is deliberately re-read at
/// lowering time rather than cached, precisely because it may be dynamic.
/// Reads texel 0 of `in[idx]` and writes it, unmodified, to a single
/// (non-arrayed) storage texel buffer (binding 1).
const char *kTexelBufferArrayDynamicIndexShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @in bind(0, 0) : !spirv.ptr<!spirv.array<2 x !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>>, UniformConstant>
  spirv.GlobalVariable @out bind(0, 1) : !spirv.ptr<!spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>, UniformConstant>
  spirv.GlobalVariable @pc : !spirv.ptr<!spirv.struct<(i32 [0])>, PushConstant>
  spirv.func @main() -> () "None" {
    %c0 = spirv.Constant 0 : i32
    %1 = spirv.mlir.addressof @pc : !spirv.ptr<!spirv.struct<(i32 [0])>, PushConstant>
    %pcac = spirv.AccessChain %1[%c0] : !spirv.ptr<!spirv.struct<(i32 [0])>, PushConstant>, i32 -> !spirv.ptr<i32, PushConstant>
    %idx = spirv.Load "PushConstant" %pcac : i32
    %coord = spirv.Constant 0 : i32
    %2 = spirv.mlir.addressof @in : !spirv.ptr<!spirv.array<2 x !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>>, UniformConstant>
    %ac = spirv.AccessChain %2[%idx] : !spirv.ptr<!spirv.array<2 x !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>>, UniformConstant>, i32 -> !spirv.ptr<!spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>, UniformConstant>
    %img_in = spirv.Load "UniformConstant" %ac : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>
    %v = spirv.ImageFetch %img_in, %coord : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NeedSampler, Rgba32f>, i32 -> vector<4xf32>
    %3 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>, UniformConstant>
    %img_out = spirv.Load "UniformConstant" %3 : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>
    spirv.ImageWrite %img_out, %coord, %v : !spirv.image<f32, Buffer, NoDepth, NonArrayed, SingleSampled, NoSampler, Rgba32f>, i32, vector<4xf32>
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @in, @out, @pc
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

/// V3: reads the second field of a `Uniform` storage-class block --
/// `cbuffer`/`ConstantBuffer<T>` in HLSL -- and writes it to a
/// `StorageBuffer` element, exercising the SPIR-V shader-side uniform-
/// buffer lowering (`feme::spirv::UniformBufferAccessChainPattern`,
/// `feme::cpu::SPIRVResourceLoweringPass`'s uniform-buffer handling) end to
/// end. Reading the *second* field (rather than the first) confirms the
/// field resolves to its own struct-layout byte offset, not just field 0's.
const char *kUniformBufferReadShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @cb bind(0, 0) : !spirv.ptr<!spirv.struct<(!spirv.struct<(i32 [0], i32 [4])> [0])>, Uniform>
  spirv.GlobalVariable @out bind(0, 1) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @cb : !spirv.ptr<!spirv.struct<(!spirv.struct<(i32 [0], i32 [4])> [0])>, Uniform>
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %ac = spirv.AccessChain %0[%c0, %c1] : !spirv.ptr<!spirv.struct<(!spirv.struct<(i32 [0], i32 [4])> [0])>, Uniform>, i32, i32 -> !spirv.ptr<i32, Uniform>
    %v = spirv.Load "Uniform" %ac : i32
    %1 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>
    %ac_out = spirv.AccessChain %1[%c0, %c0] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<i32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac_out, %v : i32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @cb, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

class CommandBufferTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    float Priority = 1.0f;
    VkDeviceQueueCreateInfo QueueInfo{};
    QueueInfo.queueCount = 1;
    QueueInfo.pQueuePriorities = &Priority;
    DevInfo.queueCreateInfoCount = 1;
    DevInfo.pQueueCreateInfos = &QueueInfo;
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(kEmptyComputeShader);
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkCommandPoolCreateInfo PoolInfo{};
    PoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &PoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  void replaceComputeShader(llvm::StringRef Source) {
    auto Words = assembleSPIRV(Source);
    ASSERT_FALSE(Words.empty());
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    Pipeline = VK_NULL_HANDLE;
    Module = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);
    VkComputePipelineCreateInfo Info{};
    Info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    Info.stage.module = Module;
    Info.stage.pName = "main";
    Info.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &Info,
                                       nullptr, &Pipeline),
              VK_SUCCESS);
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(CommandBufferTest, RecordAndExecuteDispatch) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  ASSERT_NE(CmdBuf, VK_NULL_HANDLE);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(CmdBuf, 2, 3, 1);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_EQ(Recorded->commands().size(), 2u);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
}

TEST_F(CommandBufferTest, PhysicalBufferPointerPreservesInactiveLanes) {
  vkDestroyPipelineLayout(Device, Layout, nullptr);
  VkPushConstantRange Range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
  VkPipelineLayoutCreateInfo LayoutInfo{};
  LayoutInfo.pushConstantRangeCount = 1;
  LayoutInfo.pPushConstantRanges = &Range;
  ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(replaceComputeShader(R"mlir(
!buffer = !spirv.struct<(!spirv.rtarray<i32, stride=4> [0]), Block>
!address = !spirv.ptr<!buffer, PhysicalStorageBuffer>
!push = !spirv.ptr<!spirv.struct<(!address [0]), Block>, PushConstant>
spirv.module PhysicalStorageBuffer64 GLSL450 requires #spirv.vce<v1.5,
    [Shader, PhysicalStorageBufferAddresses], [SPV_KHR_physical_storage_buffer]> {
  spirv.GlobalVariable @push : !push
  spirv.GlobalVariable @lane built_in("LocalInvocationIndex") : !spirv.ptr<i32, Input>
  spirv.func @main() "None" {
    %zero = spirv.Constant 0 : i32
    %five = spirv.Constant 5 : i32
    %increment = spirv.Constant 37 : i32
    %pc = spirv.mlir.addressof @push : !push
    %slot = spirv.AccessChain %pc[%zero] : !push, i32 -> !spirv.ptr<!address, PushConstant>
    %lane_ptr = spirv.mlir.addressof @lane : !spirv.ptr<i32, Input>
    %i = spirv.Load "Input" %lane_ptr : i32
    %active = spirv.ULessThan %i, %five : i32
    spirv.mlir.selection {
      spirv.BranchConditional %active, ^write, ^merge
    ^write:
      %address = spirv.Load "PushConstant" %slot : !address
      %element = spirv.AccessChain %address[%zero, %i] : !address, i32, i32 -> !spirv.ptr<i32, PhysicalStorageBuffer>
      %two = spirv.Constant 2 : i32
      %atomic_old = spirv.AtomicIAdd <Device> <None> %element, %two : !spirv.ptr<i32, PhysicalStorageBuffer>
      %old = spirv.Load "PhysicalStorageBuffer" %element ["Aligned", 4] : i32
      %new = spirv.IAdd %old, %increment : i32
      spirv.Store "PhysicalStorageBuffer" %element, %new ["Aligned", 4] : i32
      spirv.Branch ^merge
    ^merge:
      spirv.mlir.merge
    }
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @push, @lane
  spirv.ExecutionMode @main "LocalSize", 8, 1, 1
}
)mlir"));
  std::array<uint32_t, 8> Values{10, 11, 12, 13, 14, 15, 16, 17};
  VkDeviceAddress Address = reinterpret_cast<VkDeviceAddress>(Values.data());
  VkCommandBuffer Cmd = allocateCommandBuffer();
  VkCommandBufferBeginInfo Begin{};
  ASSERT_EQ(vkBeginCommandBuffer(Cmd, &Begin), VK_SUCCESS);
  vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushConstants(Cmd, Layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                     sizeof(Address), &Address);
  vkCmdDispatch(Cmd, 1, 1, 1);
  ASSERT_EQ(vkEndCommandBuffer(Cmd), VK_SUCCESS);
  ASSERT_THAT_ERROR(executeCommandBuffer(*fromHandle<CommandBuffer>(Cmd)),
                    llvm::Succeeded());
  for (unsigned I = 0; I != Values.size(); ++I)
    EXPECT_EQ(Values[I], 10u + I + (I < 5 ? 39u : 0u));
}

TEST_F(CommandBufferTest, InfiniteComputeDispatchLosesDeviceAndDrainsQueue) {
  ASSERT_NO_FATAL_FAILURE(replaceComputeShader(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.func @main() "None" {
    %zero = spirv.Constant 0 : i32
    %one = spirv.Constant 1 : i32
    %four = spirv.Constant 4 : i32
    spirv.mlir.loop {
      spirv.Branch ^header(%four : i32)
    ^header(%i : i32):
      %more = spirv.INotEqual %i, %zero : i32
      spirv.BranchConditional %more, ^body, ^merge
    ^body:
      spirv.ControlBarrier <Workgroup>, <Workgroup>, <AcquireRelease|WorkgroupMemory>
      spirv.Branch ^continue
    ^continue:
      %next = spirv.IAdd %i, %one : i32
      %wrapped = spirv.IEqual %next, %zero : i32
      %counter = spirv.Select %wrapped, %four, %next : i1, i32
      spirv.Branch ^header(%counter : i32)
    ^merge:
      spirv.mlir.merge
    }
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir"));
  ASSERT_NE(Pipeline, VK_NULL_HANDLE);
  auto Cmd = allocateCommandBuffer();
  VkCommandBufferBeginInfo Begin{};
  ASSERT_EQ(vkBeginCommandBuffer(Cmd, &Begin), VK_SUCCESS);
  vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(Cmd, 4, 1, 1);
  ASSERT_EQ(vkEndCommandBuffer(Cmd), VK_SUCCESS);
  VkQueue Queue;
  vkGetDeviceQueue(Device, 0, 0, &Queue);
  ASSERT_NE(Queue, VK_NULL_HANDLE);
  VkFenceCreateInfo FenceInfo{};
  VkFence Fence;
  ASSERT_EQ(vkCreateFence(Device, &FenceInfo, nullptr, &Fence), VK_SUCCESS);
  VkSubmitInfo Submit{};
  Submit.commandBufferCount = 1;
  Submit.pCommandBuffers = &Cmd;
  ASSERT_EQ(vkQueueSubmit(Queue, 1, &Submit, Fence), VK_SUCCESS);
  EXPECT_EQ(vkWaitForFences(Device, 1, &Fence, VK_TRUE, UINT64_MAX),
            VK_ERROR_DEVICE_LOST);
  EXPECT_TRUE(fromHandle<feme::vulkan::Device>(Device)->isLost());
  EXPECT_TRUE(fromHandle<feme::vulkan::Queue>(Queue)->getExecutor().waitIdle());
  EXPECT_EQ(vkQueueSubmit(Queue, 1, &Submit, Fence), VK_ERROR_DEVICE_LOST);
  vkDestroyFence(Device, Fence, nullptr);
}

TEST_F(CommandBufferTest, ConstantBoundedComputeLoopRetainsUnguardedExecution) {
  ASSERT_NO_FATAL_FAILURE(replaceComputeShader(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.func @main() "None" {
    %zero = spirv.Constant 0 : i32
    %one = spirv.Constant 1 : i32
    %limit = spirv.Constant 32 : i32
    spirv.mlir.loop {
      spirv.Branch ^header(%zero : i32)
    ^header(%i : i32):
      %more = spirv.ULessThan %i, %limit : i32
      spirv.BranchConditional %more, ^body, ^merge
    ^body:
      spirv.ControlBarrier <Workgroup>, <Workgroup>, <AcquireRelease|WorkgroupMemory>
      spirv.Branch ^continue
    ^continue:
      %next = spirv.IAdd %i, %one : i32
      spirv.Branch ^header(%next : i32)
    ^merge:
      spirv.mlir.merge
    }
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main
  spirv.ExecutionMode @main "LocalSize", 5, 1, 1
}
)mlir"));
  ASSERT_NE(Pipeline, VK_NULL_HANDLE);
  EXPECT_FALSE(
      fromHandle<ComputePipeline>(Pipeline)->getStage().SupportsExecutionGuard);
  auto Cmd = allocateCommandBuffer();
  VkCommandBufferBeginInfo Begin{};
  ASSERT_EQ(vkBeginCommandBuffer(Cmd, &Begin), VK_SUCCESS);
  vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(Cmd, 2, 1, 1);
  ASSERT_EQ(vkEndCommandBuffer(Cmd), VK_SUCCESS);
  ASSERT_THAT_ERROR(
      executeCommandBuffer(*fromHandle<CommandBuffer>(Cmd),
                           fromHandle<feme::vulkan::Device>(Device)),
      llvm::Succeeded());
  EXPECT_FALSE(fromHandle<feme::vulkan::Device>(Device)->isLost());
}

TEST_F(CommandBufferTest, ResourceBoundedCounterDoesNotAcquireWatchdogPolls) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  Binding.descriptorCount = 1;
  Binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutCreateInfo SetInfo{};
  SetInfo.bindingCount = 1;
  SetInfo.pBindings = &Binding;
  VkDescriptorSetLayout SetLayout;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetInfo, nullptr, &SetLayout),
            VK_SUCCESS);
  vkDestroyPipelineLayout(Device, Layout, nullptr);
  Layout = VK_NULL_HANDLE;
  VkPipelineLayoutCreateInfo LayoutInfo{};
  LayoutInfo.setLayoutCount = 1;
  LayoutInfo.pSetLayouts = &SetLayout;
  ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
            VK_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(replaceComputeShader(R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @bounds bind(0, 0) : !spirv.ptr<!spirv.struct<(i32 [0]), Block>, Uniform>
  spirv.func @main() "None" {
    %counter = spirv.Variable : !spirv.ptr<i32, Function>
    %base = spirv.mlir.addressof @bounds : !spirv.ptr<!spirv.struct<(i32 [0]), Block>, Uniform>
    %zero = spirv.Constant 0 : i32
    %one = spirv.Constant 1 : i32
    %addr = spirv.AccessChain %base[%zero] : !spirv.ptr<!spirv.struct<(i32 [0]), Block>, Uniform>, i32 -> !spirv.ptr<i32, Uniform>
    spirv.Store "Function" %counter, %zero : i32
    spirv.mlir.loop {
      spirv.Branch ^header
    ^header:
      %i = spirv.Load "Function" %counter : i32
      %limit = spirv.Load "Uniform" %addr : i32
      %more = spirv.SLessThan %i, %limit : i32
      spirv.BranchConditional %more, ^body, ^merge
    ^body:
      spirv.ControlBarrier <Workgroup>, <Workgroup>, <AcquireRelease|WorkgroupMemory>
      spirv.Branch ^continue
    ^continue:
      %next = spirv.IAdd %i, %one : i32
      spirv.Store "Function" %counter, %next : i32
      spirv.Branch ^header
    ^merge:
      spirv.mlir.merge
    }
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @bounds
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir"));
  ASSERT_NE(Pipeline, VK_NULL_HANDLE);
  EXPECT_FALSE(
      fromHandle<ComputePipeline>(Pipeline)->getStage().SupportsExecutionGuard);
  vkDestroyPipeline(Device, Pipeline, nullptr);
  Pipeline = VK_NULL_HANDLE;
  vkDestroyPipelineLayout(Device, Layout, nullptr);
  Layout = VK_NULL_HANDLE;
  vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
}

struct ParallelDispatchProbe {
  std::mutex Mutex;
  std::condition_variable Ready;
  unsigned Arrived = 0;
  bool Concurrent = true;
  bool PrivateShared = true;
  bool ValidGrid = true;
  std::array<unsigned, 16> Visits{};
};

void probeParallelDispatch(const feme::cpu::FemeDispatchArgs *Args) {
  ParallelDispatchProbe *Probe;
  std::memcpy(&Probe, Args->Resources.RootConstants, sizeof(Probe));
  std::unique_lock<std::mutex> Lock(Probe->Mutex);
  uint32_t X = Args->GroupID[0] - 3;
  uint32_t Y = Args->GroupID[1] - 5;
  uint32_t Z = Args->GroupID[2] - 7;
  if (X >= 4 || Y >= 2 || Z >= 2 || Args->GroupCount[0] != 4 ||
      Args->GroupCount[1] != 2 || Args->GroupCount[2] != 2) {
    Probe->ValidGrid = false;
    return;
  }
  unsigned Index = X + 4 * (Y + 2 * Z);
  ++Probe->Visits[Index];
  if (!Args->GroupShared) {
    Probe->PrivateShared = false;
    return;
  }
  auto *Shared = static_cast<uint32_t *>(Args->GroupShared);
  *Shared = Index;
  ++Probe->Arrived;
  Probe->Ready.notify_all();
  Probe->Concurrent &= Probe->Ready.wait_for(
      Lock, std::chrono::seconds(3), [&] { return Probe->Arrived >= 4; });
  Probe->PrivateShared &= *Shared == Index;
}

TEST_F(CommandBufferTest, DispatchGroupsOverlapWithPrivateScratchAndBaseIDs) {
  if (!LLVM_ENABLE_THREADS || fromHandle<feme::vulkan::Device>(Device)
                                      ->getComputePool()
                                      .getMaxConcurrency() < 2)
    GTEST_SKIP() << "requires worker threads";
  auto &Stage = fromHandle<ComputePipeline>(Pipeline)->getStage();
  Stage.EntryFn = reinterpret_cast<void *>(&probeParallelDispatch);
  Stage.GroupSharedReqs = {32768, 16};
  ParallelDispatchProbe Probe;
  auto *ProbePtr = &Probe;
  std::vector<uint8_t> Constants(sizeof(ProbePtr));
  std::memcpy(Constants.data(), &ProbePtr, sizeof(ProbePtr));
  auto *Recorded = fromHandle<CommandBuffer>(allocateCommandBuffer());
  Recorded->begin();
  Recorded->bindPipeline(fromHandle<ComputePipeline>(Pipeline));
  Recorded->pushConstants(0, std::move(Constants), VK_SHADER_STAGE_COMPUTE_BIT);
  Recorded->dispatch({0, 2, 2});
  Recorded->dispatchBase({3, 5, 7}, {4, 2, 2});
  Recorded->end();
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
  EXPECT_TRUE(Probe.Concurrent);
  EXPECT_TRUE(Probe.PrivateShared);
  EXPECT_TRUE(Probe.ValidGrid);
  EXPECT_EQ(Probe.Arrived, 16u);
  for (unsigned Visits : Probe.Visits)
    EXPECT_EQ(Visits, 1u);
}

TEST_F(CommandBufferTest, ParallelDispatchPropagatesInvocationErrors) {
  auto &Stage = fromHandle<ComputePipeline>(Pipeline)->getStage();
  Stage.Stage = feme::ShaderStage::Hull;
  auto *Recorded = fromHandle<CommandBuffer>(allocateCommandBuffer());
  Recorded->begin();
  Recorded->bindPipeline(fromHandle<ComputePipeline>(Pipeline));
  Recorded->dispatch({4, 2, 2});
  Recorded->end();
  EXPECT_EQ(llvm::toString(executeCommandBuffer(*Recorded)),
            "invokeGroup is only legal for compute stages");
}

TEST_F(CommandBufferTest, DispatchSchedulerRejectsGroupCountOverflow) {
  auto &Stage = fromHandle<ComputePipeline>(Pipeline)->getStage();
  std::array<uint32_t, 3> Count{UINT32_MAX, UINT32_MAX, UINT32_MAX};
  auto Prepared = feme::cpu::PreparedDispatch::create(
      Stage.getResourceInfo(), feme::cpu::DispatchResources{}, Count);
  EXPECT_EQ(llvm::toString(feme::cpu::dispatchGroups(Stage, Prepared, {0, 0, 0},
                                                     Count, nullptr)),
            "dispatch group count product overflows");
}

// Roadmap L412: each of these commands is promoted to core at or before
// 1.4 (this driver's advertised `apiVersion`), so the plain name is a thin
// alias of the `EXT`/`KHR`-suffixed one `dEQP-VK.dynamic_state.*` already
// exercises -- `dEQP-VK.api.version_check.entry_points` resolves each
// plain name through `vkGetDeviceProcAddr` too, so both names must record
// an identical command.
TEST_F(CommandBufferTest, CoreNamedDynamicStateAliasesRecordSameCommand) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  ASSERT_NE(CmdBuf, VK_NULL_HANDLE);

  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  vkCmdSetCullMode(CmdBuf, VK_CULL_MODE_FRONT_BIT);
  vkCmdSetFrontFace(CmdBuf, VK_FRONT_FACE_CLOCKWISE);
  vkCmdSetDepthTestEnable(CmdBuf, VK_TRUE);
  vkCmdSetDepthWriteEnable(CmdBuf, VK_TRUE);
  vkCmdSetDepthCompareOp(CmdBuf, VK_COMPARE_OP_GREATER);
  vkCmdSetDepthBoundsTestEnable(CmdBuf, VK_TRUE);
  vkCmdSetStencilTestEnable(CmdBuf, VK_TRUE);
  vkCmdSetStencilOp(CmdBuf, VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_OP_KEEP,
                    VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP,
                    VK_COMPARE_OP_ALWAYS);
  vkCmdSetPrimitiveTopology(CmdBuf, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
  vkCmdSetLineStipple(CmdBuf, 3, 0xAAAA);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  const auto &Commands = Recorded->commands();
  ASSERT_EQ(Commands.size(), 10u);
  EXPECT_EQ(Commands[0].Op, RecordedCommand::Kind::SetCullMode);
  EXPECT_EQ(Commands[0].CullModeValue,
            static_cast<VkCullModeFlags>(VK_CULL_MODE_FRONT_BIT));
  EXPECT_EQ(Commands[1].Op, RecordedCommand::Kind::SetFrontFace);
  EXPECT_EQ(Commands[1].FrontFaceValue, VK_FRONT_FACE_CLOCKWISE);
  EXPECT_EQ(Commands[2].Op, RecordedCommand::Kind::SetDepthTestEnable);
  EXPECT_EQ(Commands[3].Op, RecordedCommand::Kind::SetDepthWriteEnable);
  EXPECT_EQ(Commands[4].Op, RecordedCommand::Kind::SetDepthCompareOp);
  EXPECT_EQ(Commands[5].Op, RecordedCommand::Kind::SetDepthBoundsTestEnable);
  EXPECT_EQ(Commands[6].Op, RecordedCommand::Kind::SetStencilTestEnable);
  EXPECT_EQ(Commands[7].Op, RecordedCommand::Kind::SetStencilOp);
  EXPECT_EQ(Commands[8].Op, RecordedCommand::Kind::SetPrimitiveTopology);
  EXPECT_EQ(Commands[9].Op, RecordedCommand::Kind::SetLineStipple);
}

TEST_F(CommandBufferTest, RecordDepthBiasEnable) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  vkCmdSetDepthBiasEnable(CmdBuf, VK_TRUE);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_EQ(Recorded->commands().size(), 1u);
  EXPECT_EQ(Recorded->commands().front().Op,
            RecordedCommand::Kind::SetDepthBiasEnable);
  EXPECT_EQ(Recorded->commands().front().Bool32Value, VK_TRUE);
}

TEST_F(CommandBufferTest, RecordRasterizerDiscardEnable) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  vkCmdSetRasterizerDiscardEnable(CmdBuf, VK_TRUE);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_EQ(Recorded->commands().size(), 1u);
  EXPECT_EQ(Recorded->commands().front().Op,
            RecordedCommand::Kind::SetRasterizerDiscardEnable);
  EXPECT_EQ(Recorded->commands().front().Bool32Value, VK_TRUE);
}

TEST_F(CommandBufferTest, RecordPrimitiveRestartEnable) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  vkCmdSetPrimitiveRestartEnable(CmdBuf, VK_TRUE);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_EQ(Recorded->commands().size(), 1u);
  EXPECT_EQ(Recorded->commands().front().Op,
            RecordedCommand::Kind::SetPrimitiveRestartEnable);
  EXPECT_EQ(Recorded->commands().front().Bool32Value, VK_TRUE);
}

TEST_F(CommandBufferTest, DispatchBaseOffsetsGroupID) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatchBase(CmdBuf, 4, 5, 6, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
}

TEST_F(CommandBufferTest, DispatchIndirectReadsBuffer) {
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 16;
  BufferInfo.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
  VkBuffer IndirectBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &IndirectBuf),
            VK_SUCCESS);

  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 16;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory), VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, IndirectBuf, Memory, 0), VK_SUCCESS);

  void *Data = nullptr;
  ASSERT_EQ(vkMapMemory(Device, Memory, 0, VK_WHOLE_SIZE, 0, &Data),
            VK_SUCCESS);
  uint32_t Dims[3] = {2, 1, 1};
  std::memcpy(Data, Dims, sizeof(Dims));
  vkUnmapMemory(Device, Memory);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatchIndirect(CmdBuf, IndirectBuf, 0);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  vkDestroyBuffer(Device, IndirectBuf, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

TEST_F(CommandBufferTest, DispatchWithoutBoundPipelineFails) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Failed());
}

/// Roadmap F9 (`VK_EXT_pipeline_protected_access`): a pipeline created with
/// `VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT` can never be legally bound
/// anywhere in this ICD (`VUID-vkCmdBindPipeline-pipelineProtectedAccess-
/// 07409`: no `VkCommandBuffer` it hands out is ever protected, since
/// `protectedMemory` always reports `VK_FALSE`), so `vkCmdBindPipeline`
/// silently skips recording the bind -- proven here the same way
/// `DispatchWithoutBoundPipelineFails` above proves no pipeline was ever
/// bound: only the dispatch itself is recorded, and executing it fails for
/// lack of a bound pipeline.
TEST_F(CommandBufferTest,
       BindingAProtectedAccessOnlyPipelineIsSilentlyRejected) {
  VkComputePipelineCreateInfo PipelineInfo{};
  PipelineInfo.flags = VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT;
  PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  PipelineInfo.stage.module = Module;
  PipelineInfo.stage.pName = "main";
  PipelineInfo.layout = Layout;
  VkPipeline ProtectedOnlyPipeline = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                     nullptr, &ProtectedOnlyPipeline),
            VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE,
                    ProtectedOnlyPipeline);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  EXPECT_EQ(Recorded->commands().size(), 1u); // The bind was never recorded.
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Failed());

  vkDestroyPipeline(Device, ProtectedOnlyPipeline, nullptr);
}

/// Roadmap F9: the other restriction bit, `VK_PIPELINE_CREATE_NO_PROTECTED_
/// ACCESS_BIT`, trivially satisfies its own bind-time rule instead (every
/// command buffer this ICD creates is already unprotected), so it binds and
/// dispatches exactly like an unflagged pipeline.
TEST_F(CommandBufferTest, BindingANoProtectedAccessPipelineSucceeds) {
  VkComputePipelineCreateInfo PipelineInfo{};
  PipelineInfo.flags = VK_PIPELINE_CREATE_NO_PROTECTED_ACCESS_BIT;
  PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  PipelineInfo.stage.module = Module;
  PipelineInfo.stage.pName = "main";
  PipelineInfo.layout = Layout;
  VkPipeline NoProtectedAccessPipeline = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                     nullptr, &NoProtectedAccessPipeline),
            VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  ASSERT_EQ(vkBeginCommandBuffer(CmdBuf, &BeginInfo), VK_SUCCESS);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE,
                    NoProtectedAccessPipeline);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  ASSERT_EQ(vkEndCommandBuffer(CmdBuf), VK_SUCCESS);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  EXPECT_EQ(Recorded->commands().size(), 2u);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  vkDestroyPipeline(Device, NoProtectedAccessPipeline, nullptr);
}

TEST_F(CommandBufferTest, ResetCommandPoolClearsCommands) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  ASSERT_EQ(vkResetCommandPool(Device, Pool, 0), VK_SUCCESS);
  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  EXPECT_TRUE(Recorded->commands().empty());
}

/// A movable host-mapped `VkBuffer` + its backing `VkDeviceMemory`, used by
/// the buffer-command and storage-buffer-dispatch tests below.
struct HostBuffer {
  VkBuffer Buf = VK_NULL_HANDLE;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  void *Data = nullptr;
};

TEST_F(CommandBufferTest, CopyBufferCopiesData) {
  HostBuffer Src, Dst;
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 16;
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Src.Buf), VK_SUCCESS);
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Dst.Buf), VK_SUCCESS);

  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 16;
  AllocInfo.memoryTypeIndex = 0;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Src.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Dst.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Src.Buf, Src.Memory, 0), VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Dst.Buf, Dst.Memory, 0), VK_SUCCESS);

  ASSERT_EQ(vkMapMemory(Device, Src.Memory, 0, VK_WHOLE_SIZE, 0, &Src.Data),
            VK_SUCCESS);
  uint32_t Payload[4] = {1, 2, 3, 4};
  std::memcpy(Src.Data, Payload, sizeof(Payload));

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  VkBufferCopy Region{0, 0, 16};
  vkCmdCopyBuffer(CmdBuf, Src.Buf, Dst.Buf, 1, &Region);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  void *DstData = nullptr;
  ASSERT_EQ(vkMapMemory(Device, Dst.Memory, 0, VK_WHOLE_SIZE, 0, &DstData),
            VK_SUCCESS);
  EXPECT_EQ(std::memcmp(DstData, Payload, sizeof(Payload)), 0);

  vkDestroyBuffer(Device, Src.Buf, nullptr);
  vkDestroyBuffer(Device, Dst.Buf, nullptr);
  vkFreeMemory(Device, Src.Memory, nullptr);
  vkFreeMemory(Device, Dst.Memory, nullptr);
}

// Roadmap D0: `vkCmdCopyBuffer2` (core in Vulkan 1.3, once this driver
// bumped its advertised apiVersion to 1.4) must produce exactly the copy
// `vkCmdCopyBuffer` already does -- it is the same command with its
// region array wrapped in a `pNext`-extensible info struct instead of
// passed as separate parameters. See "Roadmap D0: measured impact" in
// VulkanCTSReport.md for the crash this closes.
TEST_F(CommandBufferTest, CopyBuffer2CopiesData) {
  HostBuffer Src, Dst;
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 16;
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Src.Buf), VK_SUCCESS);
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Dst.Buf), VK_SUCCESS);

  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 16;
  AllocInfo.memoryTypeIndex = 0;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Src.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Dst.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Src.Buf, Src.Memory, 0), VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Dst.Buf, Dst.Memory, 0), VK_SUCCESS);

  ASSERT_EQ(vkMapMemory(Device, Src.Memory, 0, VK_WHOLE_SIZE, 0, &Src.Data),
            VK_SUCCESS);
  uint32_t Payload[4] = {5, 6, 7, 8};
  std::memcpy(Src.Data, Payload, sizeof(Payload));

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  VkBufferCopy2 Region{};
  Region.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
  Region.size = 16;
  VkCopyBufferInfo2 CopyInfo{};
  CopyInfo.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2;
  CopyInfo.srcBuffer = Src.Buf;
  CopyInfo.dstBuffer = Dst.Buf;
  CopyInfo.regionCount = 1;
  CopyInfo.pRegions = &Region;
  vkCmdCopyBuffer2(CmdBuf, &CopyInfo);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  void *DstData = nullptr;
  ASSERT_EQ(vkMapMemory(Device, Dst.Memory, 0, VK_WHOLE_SIZE, 0, &DstData),
            VK_SUCCESS);
  EXPECT_EQ(std::memcmp(DstData, Payload, sizeof(Payload)), 0);

  vkDestroyBuffer(Device, Src.Buf, nullptr);
  vkDestroyBuffer(Device, Dst.Buf, nullptr);
  vkFreeMemory(Device, Src.Memory, nullptr);
  vkFreeMemory(Device, Dst.Memory, nullptr);
}

TEST_F(CommandBufferTest, FillBufferFillsRegion) {
  HostBuffer Dst;
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 16;
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Dst.Buf), VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 16;
  AllocInfo.memoryTypeIndex = 0;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Dst.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Dst.Buf, Dst.Memory, 0), VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdFillBuffer(CmdBuf, Dst.Buf, 0, VK_WHOLE_SIZE, 0xAAAAAAAA);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Words[4];
  ASSERT_EQ(vkMapMemory(Device, Dst.Memory, 0, VK_WHOLE_SIZE, 0, &Dst.Data),
            VK_SUCCESS);
  std::memcpy(Words, Dst.Data, sizeof(Words));
  for (uint32_t W : Words)
    EXPECT_EQ(W, 0xAAAAAAAAu);

  vkDestroyBuffer(Device, Dst.Buf, nullptr);
  vkFreeMemory(Device, Dst.Memory, nullptr);
}

TEST_F(CommandBufferTest, UpdateBufferWritesPayload) {
  HostBuffer Dst;
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 8;
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Dst.Buf), VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 8;
  AllocInfo.memoryTypeIndex = 0;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Dst.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Dst.Buf, Dst.Memory, 0), VK_SUCCESS);

  uint32_t Payload[2] = {0x11223344, 0x55667788};
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdUpdateBuffer(CmdBuf, Dst.Buf, 0, sizeof(Payload), Payload);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  ASSERT_EQ(vkMapMemory(Device, Dst.Memory, 0, VK_WHOLE_SIZE, 0, &Dst.Data),
            VK_SUCCESS);
  EXPECT_EQ(std::memcmp(Dst.Data, Payload, sizeof(Payload)), 0);

  vkDestroyBuffer(Device, Dst.Buf, nullptr);
  vkFreeMemory(Device, Dst.Memory, nullptr);
}

TEST_F(CommandBufferTest, PipelineBarrierRecordsAsNoOpJoin) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPipelineBarrier(CmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                       nullptr, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_EQ(Recorded->commands().size(), 3u);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
}

// Roadmap E3: `vkCmdPipelineBarrier2`'s empty `VkDependencyInfo` (no
// image/buffer/memory barriers) mirrors `PipelineBarrierRecordsAsNoOpJoin`
// above -- recorded the same way its non-`2` counterpart's own no-op join
// is.
TEST_F(CommandBufferTest, PipelineBarrier2RecordsAsNoOpJoin) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  VkDependencyInfo DepInfo{};
  DepInfo.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
  vkCmdPipelineBarrier2(CmdBuf, &DepInfo);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_EQ(Recorded->commands().size(), 3u);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
}

/// End-to-end V2 scenario: bind a descriptor set over two storage buffers,
/// dispatch a shader that reads one and writes the other, and observe the
/// host-visible result -- "run a Vulkan compute shader that reads and
/// writes storage buffers".
class StorageBufferDispatchTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkDescriptorSetLayoutBinding Bindings[2]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    Bindings[1].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 2;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(kStorageBufferCopyShader);
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 2;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  HostBuffer createStorageBuffer(VkDeviceSize Size) {
    HostBuffer Result;
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Result.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Result.Memory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, Result.Buf, Result.Memory, 0),
              VK_SUCCESS);
    EXPECT_EQ(
        vkMapMemory(Device, Result.Memory, 0, VK_WHOLE_SIZE, 0, &Result.Data),
        VK_SUCCESS);
    return Result;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(StorageBufferDispatchTest, ReadsAndWritesThroughBoundDescriptorSet) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(4);
  uint32_t InitialValue = 41;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  uint32_t DynamicOffset = 0;
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 1, &DynamicOffset);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + 1);

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// (roadmap L125(t)) Regression test for the bind-point state-isolation
/// bug VK-GL-CTS's `pipeline.monolithic.bind_point.graphics_compute.*`
/// family exists to catch: per Vulkan spec ("Descriptor Set Binding"),
/// "there is a separate set of bound descriptor sets for each of graphics
/// and compute", so a bind recorded against `VK_PIPELINE_BIND_POINT_
/// GRAPHICS` must never be visible to a dispatch against `_COMPUTE`
/// (or vice versa), even when both target the same set index. This test
/// binds the real (in/out) descriptor set at the compute bind point,
/// then -- interleaved, exactly like the CTS family's own draw/dispatch
/// interleaving -- binds a second, unrelated descriptor set at the
/// *graphics* bind point to the very same set index, and confirms the
/// dispatch that follows still reads/writes through its own compute-bind-
/// point set rather than the interleaved graphics bind clobbering it (the
/// bug this session found: both bind points previously shared one
/// `BoundSets` vector with no bind-point routing at all).
TEST_F(StorageBufferDispatchTest,
       GraphicsBindDoesNotClobberComputeBoundDescriptorSets) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(4);
  uint32_t InitialValue = 41;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  // A second, unrelated descriptor set -- from its own pool, so the fixture's
  // own `maxSets=1` pool need not change -- that a real application would
  // never legally read through this pipeline layout at all (it targets
  // `VK_PIPELINE_BIND_POINT_GRAPHICS`, and no graphics pipeline is ever
  // bound in this test), but which must still land in a completely
  // separate bind-point slot than `Set` above.
  HostBuffer GraphicsIn = createStorageBuffer(4);
  HostBuffer GraphicsOut = createStorageBuffer(4);
  uint32_t GraphicsSentinel = 0xDEAD;
  std::memcpy(GraphicsIn.Data, &GraphicsSentinel, sizeof(GraphicsSentinel));
  // A distinct, easily-recognized sentinel written before the dispatch --
  // this buffer's memory isn't otherwise zero-initialized, so checking for
  // "untouched" below needs a known starting value to compare back against
  // rather than assuming zero.
  uint32_t GraphicsOutSentinel = 0xCAFEF00D;
  std::memcpy(GraphicsOut.Data, &GraphicsOutSentinel,
             sizeof(GraphicsOutSentinel));
  VkDescriptorPoolSize GraphicsPoolSizes[2] = {
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1},
  };
  VkDescriptorPoolCreateInfo GraphicsPoolInfo{};
  GraphicsPoolInfo.maxSets = 1;
  GraphicsPoolInfo.poolSizeCount = 2;
  GraphicsPoolInfo.pPoolSizes = GraphicsPoolSizes;
  VkDescriptorPool GraphicsPool = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateDescriptorPool(Device, &GraphicsPoolInfo, nullptr, &GraphicsPool),
      VK_SUCCESS);
  VkDescriptorSetAllocateInfo GraphicsDSAllocInfo{};
  GraphicsDSAllocInfo.descriptorPool = GraphicsPool;
  GraphicsDSAllocInfo.descriptorSetCount = 1;
  GraphicsDSAllocInfo.pSetLayouts = &SetLayout;
  VkDescriptorSet GraphicsSet = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &GraphicsDSAllocInfo,
                                     &GraphicsSet),
            VK_SUCCESS);
  VkDescriptorBufferInfo GraphicsInInfo{GraphicsIn.Buf, 0, 4};
  VkDescriptorBufferInfo GraphicsOutInfo{GraphicsOut.Buf, 0, 4};
  VkWriteDescriptorSet GraphicsWrites[2]{};
  GraphicsWrites[0].dstSet = GraphicsSet;
  GraphicsWrites[0].dstBinding = 0;
  GraphicsWrites[0].descriptorCount = 1;
  GraphicsWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  GraphicsWrites[0].pBufferInfo = &GraphicsInInfo;
  GraphicsWrites[1].dstSet = GraphicsSet;
  GraphicsWrites[1].dstBinding = 1;
  GraphicsWrites[1].descriptorCount = 1;
  GraphicsWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
  GraphicsWrites[1].pBufferInfo = &GraphicsOutInfo;
  vkUpdateDescriptorSets(Device, 2, GraphicsWrites, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  uint32_t DynamicOffset = 0;
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 1, &DynamicOffset);
  // Interleave a bind for the *other* bind point at the same set index,
  // exactly like the CTS family's own scenario -- this must not disturb
  // the compute bind just recorded above.
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, Layout, 0,
                          1, &GraphicsSet, 1, &DynamicOffset);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + 1);
  // The graphics-bind-point set must be entirely untouched by the dispatch
  // -- if the bind-point bug regressed, the dispatch would have run
  // against `GraphicsSet` instead, overwriting the sentinel here.
  uint32_t GraphicsOutResult = 0;
  std::memcpy(&GraphicsOutResult, GraphicsOut.Data, sizeof(GraphicsOutResult));
  EXPECT_EQ(GraphicsOutResult, GraphicsOutSentinel);

  vkDestroyDescriptorPool(Device, GraphicsPool, nullptr);
  vkDestroyBuffer(Device, GraphicsIn.Buf, nullptr);
  vkDestroyBuffer(Device, GraphicsOut.Buf, nullptr);
  vkFreeMemory(Device, GraphicsIn.Memory, nullptr);
  vkFreeMemory(Device, GraphicsOut.Memory, nullptr);
  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

TEST_F(StorageBufferDispatchTest, DynamicOffsetShiftsBoundBinding) {
  // Two i32 elements; the descriptor declares a 4-byte range starting at
  // buffer offset 0, and the dynamic offset shifts it to the second
  // element -- the write must land there, not at element 0.
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(8);
  uint32_t InitialValue = 9;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));
  uint32_t Sentinel[2] = {0xDEADBEEF, 0xDEADBEEF};
  std::memcpy(Out.Data, Sentinel, sizeof(Sentinel));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  uint32_t DynamicOffset = 4; // Shift binding 1 to the second i32 element.
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 1, &DynamicOffset);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result[2];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result[0], 0xDEADBEEFu); // Untouched.
  EXPECT_EQ(Result[1], InitialValue + 1);

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// V4 ("broader ... robustness coverage"): a descriptor's *declared* range
/// (4 bytes -- one element), not the underlying buffer's real size (8
/// bytes -- two), is what bounds every access through it (see "Bounds
/// checking" in feme/docs/FeMeCPUDesign.md). Dispatching two groups reads
/// element 0 (in range) normally but must read element 1 as zero and drop
/// its write entirely, exactly as `robustBufferAccess` requires -- see
/// PhysicalDeviceInfoTest.cpp's `OnlyRobustBufferAccessIsAdvertised` for
/// why this ICD can advertise that feature unconditionally.
TEST_F(StorageBufferDispatchTest,
       OutOfRangeDescriptorAccessReadsZeroAndDropsWrite) {
  HostBuffer In = createStorageBuffer(8);
  HostBuffer Out = createStorageBuffer(8);
  uint32_t InValues[2] = {41, 99};
  std::memcpy(In.Data, InValues, sizeof(InValues));
  uint32_t OutSentinel[2] = {0xDEADBEEF, 0xDEADBEEF};
  std::memcpy(Out.Data, OutSentinel, sizeof(OutSentinel));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  uint32_t DynamicOffset = 0;
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 1, &DynamicOffset);
  vkCmdDispatch(CmdBuf, 2, 1, 1); // GlobalInvocationId.x in {0, 1}.
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result[2];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result[0], InValues[0] + 1); // In range: reads/writes normally.
  EXPECT_EQ(Result[1], OutSentinel[1]);  // Out of range: write dropped.

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// End-to-end V4 scenario ("broader subgroup ... coverage"): compiles and
/// dispatches `kSubgroupBuiltinShader`, observing `SubgroupSize`/
/// `SubgroupLocalInvocationId` through a real `StorageBuffer` write. A
/// single-invocation dispatch (`LocalSize 1, 1, 1`) keeps the expected
/// values simple (lane 0 of a one-lane-active wave) without depending on
/// the host's own pinned wave size for the assertion itself.
TEST_F(CommandBufferTest, SubgroupBuiltinsWriteThroughStorageBuffer) {
  VkDescriptorSetLayoutBinding Binding{};
  Binding.binding = 0;
  Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Binding.descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
  SetLayoutInfo.bindingCount = 1;
  SetLayoutInfo.pBindings = &Binding;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr, &SetLayout),
      VK_SUCCESS);

  VkPipelineLayoutCreateInfo LayoutInfo{};
  LayoutInfo.setLayoutCount = 1;
  LayoutInfo.pSetLayouts = &SetLayout;
  VkPipelineLayout SubgroupLayout = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &SubgroupLayout),
      VK_SUCCESS);

  std::vector<uint32_t> Words = assembleSPIRV(kSubgroupBuiltinShader);
  ASSERT_FALSE(Words.empty());
  VkShaderModuleCreateInfo ShaderInfo{};
  ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
  ShaderInfo.pCode = Words.data();
  VkShaderModule SubgroupModule = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &SubgroupModule),
            VK_SUCCESS);

  VkComputePipelineCreateInfo PipelineInfo{};
  PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  PipelineInfo.stage.module = SubgroupModule;
  PipelineInfo.stage.pName = "main";
  PipelineInfo.layout = SubgroupLayout;
  VkPipeline SubgroupPipeline = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                     nullptr, &SubgroupPipeline),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 1;
  PoolInfo.pPoolSizes = &PoolSize;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
            VK_SUCCESS);
  VkDescriptorSetAllocateInfo DSAllocInfo{};
  DSAllocInfo.descriptorPool = DescPool;
  DSAllocInfo.descriptorSetCount = 1;
  DSAllocInfo.pSetLayouts = &SetLayout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

  HostBuffer Out;
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 8;
  BufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Out.Buf), VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 8;
  AllocInfo.memoryTypeIndex = 0;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Out.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Out.Buf, Out.Memory, 0), VK_SUCCESS);
  ASSERT_EQ(vkMapMemory(Device, Out.Memory, 0, VK_WHOLE_SIZE, 0, &Out.Data),
            VK_SUCCESS);

  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 8};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Write.pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, SubgroupPipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE,
                          SubgroupLayout, 0, 1, &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result[2];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_GE(Result[0], 1u); // SubgroupSize: at least one lane.
  EXPECT_EQ(Result[1], 0u); // SubgroupLocalInvocationId: the only invocation.

  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
  vkDestroyDescriptorPool(Device, DescPool, nullptr);
  vkDestroyPipeline(Device, SubgroupPipeline, nullptr);
  vkDestroyShaderModule(Device, SubgroupModule, nullptr);
  vkDestroyPipelineLayout(Device, SubgroupLayout, nullptr);
  vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
}

/// (roadmap L106) Reproduces `dEQP-VK.compute.pipeline.builtin_var.
/// local_invocation_id`'s failure without CTS: `LocalSize 1, 1, 1` means
/// every workgroup has exactly one invocation, so `LocalInvocationId` must
/// be `(0, 0, 0)` for every one of the 42 (`2x7x3`) dispatched workgroups.
TEST_F(CommandBufferTest, LocalSizeOneManyWorkgroupsReadsCorrectBuiltins) {
  VkDescriptorSetLayoutBinding Bindings[2]{};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  Bindings[0].descriptorCount = 1;
  Bindings[1].binding = 1;
  Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[1].descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
  SetLayoutInfo.bindingCount = 2;
  SetLayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr, &SetLayout),
      VK_SUCCESS);

  VkPipelineLayoutCreateInfo LayoutInfo{};
  LayoutInfo.setLayoutCount = 1;
  LayoutInfo.pSetLayouts = &SetLayout;
  VkPipelineLayout PLayout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &PLayout),
            VK_SUCCESS);

  std::vector<uint32_t> Words = assembleSPIRV(kLocalSizeOneBuiltinVarShader);
  ASSERT_FALSE(Words.empty());

  VkShaderModuleCreateInfo ShaderInfo{};
  ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
  ShaderInfo.pCode = Words.data();
  VkShaderModule ShaderMod = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &ShaderMod),
            VK_SUCCESS);

  VkComputePipelineCreateInfo PipelineInfo{};
  PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  PipelineInfo.stage.module = ShaderMod;
  PipelineInfo.stage.pName = "main";
  PipelineInfo.layout = PLayout;
  VkPipeline Pipe = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                     nullptr, &Pipe),
            VK_SUCCESS);

  VkDescriptorPoolSize PoolSizes[2] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
  };
  VkDescriptorPoolCreateInfo PoolInfo{};
  PoolInfo.maxSets = 1;
  PoolInfo.poolSizeCount = 2;
  PoolInfo.pPoolSizes = PoolSizes;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
            VK_SUCCESS);
  VkDescriptorSetAllocateInfo DSAllocInfo{};
  DSAllocInfo.descriptorPool = DescPool;
  DSAllocInfo.descriptorSetCount = 1;
  DSAllocInfo.pSetLayouts = &SetLayout;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

  // `Stride` uniform buffer: (u_stride.x, u_stride.y) = (globalSize.x *
  // globalSize.y, globalSize.x) = (2 * 7, 2) = (14, 2), the same
  // `vktComputeShaderBuiltinVarTests.cpp` formula the real CTS test uses.
  HostBuffer Stride;
  VkBufferCreateInfo StrideBufInfo{};
  StrideBufInfo.size = 8;
  StrideBufInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &StrideBufInfo, nullptr, &Stride.Buf),
            VK_SUCCESS);
  VkMemoryAllocateInfo StrideAllocInfo{};
  StrideAllocInfo.allocationSize = 8;
  StrideAllocInfo.memoryTypeIndex = 0;
  ASSERT_EQ(
      vkAllocateMemory(Device, &StrideAllocInfo, nullptr, &Stride.Memory),
      VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Stride.Buf, Stride.Memory, 0),
            VK_SUCCESS);
  ASSERT_EQ(
      vkMapMemory(Device, Stride.Memory, 0, VK_WHOLE_SIZE, 0, &Stride.Data),
      VK_SUCCESS);
  uint32_t StrideValues[2] = {14, 2};
  std::memcpy(Stride.Data, StrideValues, sizeof(StrideValues));

  // 42 workgroups (2 x 7 x 3), each a vector<4xi32> (16 bytes) slot.
  constexpr uint32_t NumGroups = 42;
  constexpr uint32_t BufSize = NumGroups * 16;
  HostBuffer Out;
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = BufSize;
  BufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Out.Buf),
            VK_SUCCESS);
  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = BufSize;
  AllocInfo.memoryTypeIndex = 0;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Out.Memory),
            VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, Out.Buf, Out.Memory, 0), VK_SUCCESS);
  ASSERT_EQ(
      vkMapMemory(Device, Out.Memory, 0, VK_WHOLE_SIZE, 0, &Out.Data),
      VK_SUCCESS);
  // Poison the buffer so an un-written slot is easy to distinguish from a
  // wrongly-computed one.
  std::memset(Out.Data, 0xCD, BufSize);

  VkDescriptorBufferInfo StrideInfo{Stride.Buf, 0, 8};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, BufSize};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  Writes[0].pBufferInfo = &StrideInfo;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipe);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, PLayout, 0,
                          1, &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 2, 7, 3);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  for (uint32_t I = 0; I != NumGroups; ++I) {
    uint32_t Result[4];
    std::memcpy(Result, static_cast<uint8_t *>(Out.Data) + I * 16,
               sizeof(Result));
    EXPECT_EQ(Result[0], 0u) << "workgroup slot " << I;
    EXPECT_EQ(Result[1], 0u) << "workgroup slot " << I;
    EXPECT_EQ(Result[2], 0u) << "workgroup slot " << I;
  }

  vkDestroyBuffer(Device, Stride.Buf, nullptr);
  vkFreeMemory(Device, Stride.Memory, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
  vkDestroyDescriptorPool(Device, DescPool, nullptr);
  vkDestroyPipeline(Device, Pipe, nullptr);
  vkDestroyShaderModule(Device, ShaderMod, nullptr);
  vkDestroyPipelineLayout(Device, PLayout, nullptr);
  vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
}

/// (roadmap F12) End-to-end `VK_KHR_push_descriptor` scenario: no
/// `VkDescriptorPool`/`VkDescriptorSet` object exists at all -- every write
/// goes straight into the command buffer's own recorded state through
/// `vkCmdPushDescriptorSet`/`vkCmdPushDescriptorSetWithTemplate`, sharing
/// `kStorageBufferCopyShader`'s own two-binding (`in`/`out` storage buffer)
/// layout with `StorageBufferDispatchTest` above.
class PushDescriptorSetDispatchTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkDescriptorSetLayoutBinding Bindings[2]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[1].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
    SetLayoutInfo.bindingCount = 2;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(kStorageBufferCopyShader);
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  HostBuffer createStorageBuffer(VkDeviceSize Size) {
    HostBuffer Result;
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Result.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Result.Memory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, Result.Buf, Result.Memory, 0),
              VK_SUCCESS);
    EXPECT_EQ(
        vkMapMemory(Device, Result.Memory, 0, VK_WHOLE_SIZE, 0, &Result.Data),
        VK_SUCCESS);
    return Result;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(PushDescriptorSetDispatchTest, ReadsAndWritesWithNoDescriptorSetObject) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(4);
  uint32_t InitialValue = 41;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushDescriptorSet(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 2,
                         Writes);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + 1);

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// Per `vkCmdPushDescriptorSet`'s own spec text, pushes "can be updated
/// incrementally": a second push to the same slot that only rewrites
/// binding 1 must leave binding 0's earlier write in place, rather than the
/// whole slot reverting to undefined -- matching VK-GL-CTS's own
/// `PushDescriptorIncrementalUpdatesComputeTest` scenario.
TEST_F(PushDescriptorSetDispatchTest,
       WritesToOneBindingAccumulateAcrossPushes) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out1 = createStorageBuffer(4);
  HostBuffer Out2 = createStorageBuffer(4);
  uint32_t InitialValue = 7;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo Out1Info{Out1.Buf, 0, 4};
  VkDescriptorBufferInfo Out2Info{Out2.Buf, 0, 4};
  VkWriteDescriptorSet FirstWrites[2]{};
  FirstWrites[0].dstBinding = 0;
  FirstWrites[0].descriptorCount = 1;
  FirstWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  FirstWrites[0].pBufferInfo = &InInfo;
  FirstWrites[1].dstBinding = 1;
  FirstWrites[1].descriptorCount = 1;
  FirstWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  FirstWrites[1].pBufferInfo = &Out1Info;
  VkWriteDescriptorSet SecondWrite{};
  SecondWrite.dstBinding = 1;
  SecondWrite.descriptorCount = 1;
  SecondWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  SecondWrite.pBufferInfo = &Out2Info;

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushDescriptorSet(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 2,
                         FirstWrites);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  // Only binding 1 is rewritten; binding 0 (the `in` buffer) must still be
  // whatever the first push left there.
  vkCmdPushDescriptorSet(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                         &SecondWrite);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result1 = 0, Result2 = 0;
  std::memcpy(&Result1, Out1.Data, sizeof(Result1));
  std::memcpy(&Result2, Out2.Data, sizeof(Result2));
  EXPECT_EQ(Result1, InitialValue + 1);
  EXPECT_EQ(Result2, InitialValue + 1);

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out1.Buf, nullptr);
  vkDestroyBuffer(Device, Out2.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out1.Memory, nullptr);
  vkFreeMemory(Device, Out2.Memory, nullptr);
}

TEST_F(PushDescriptorSetDispatchTest, WithTemplateReadsAndWrites) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(4);
  uint32_t InitialValue = 99;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorUpdateTemplateEntry Entries[2] = {
      {0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0,
       sizeof(VkDescriptorBufferInfo)},
      {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
       sizeof(VkDescriptorBufferInfo), sizeof(VkDescriptorBufferInfo)},
  };
  VkDescriptorUpdateTemplateCreateInfo TemplateInfo{};
  TemplateInfo.descriptorUpdateEntryCount = 2;
  TemplateInfo.pDescriptorUpdateEntries = Entries;
  TemplateInfo.templateType =
      VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS;
  // This template's push targets a compute dispatch below, so its own
  // bind point must say so -- `vkCmdPushDescriptorSetWithTemplate` itself
  // takes no `pipelineBindPoint` argument and instead reads it from here
  // (see `DescriptorUpdateTemplate::bindPoint`'s own comment).
  TemplateInfo.pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
  VkDescriptorUpdateTemplate Template = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorUpdateTemplate(Device, &TemplateInfo, nullptr,
                                             &Template),
            VK_SUCCESS);

  struct {
    VkDescriptorBufferInfo In;
    VkDescriptorBufferInfo Out;
  } Data{{In.Buf, 0, 4}, {Out.Buf, 0, 4}};

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushDescriptorSetWithTemplate(CmdBuf, Template, Layout, 0, &Data);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + 1);

  vkDestroyDescriptorUpdateTemplate(Device, Template, nullptr);
  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

TEST_F(PushDescriptorSetDispatchTest, PushDescriptorSet2ProducesTheSameResult) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(4);
  uint32_t InitialValue = 12;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;

  VkPushDescriptorSetInfo PushInfo{};
  PushInfo.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  PushInfo.layout = Layout;
  PushInfo.set = 0;
  PushInfo.descriptorWriteCount = 2;
  PushInfo.pDescriptorWrites = Writes;

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushDescriptorSet2(CmdBuf, &PushInfo);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + 1);

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// (roadmap H7u) `vkCmdPushDescriptorSetKHR`/
/// `vkCmdPushDescriptorSetWithTemplateKHR` must resolve to and behave
/// identically to the core, non-`KHR`-suffixed pair above -- confirmed via a
/// real `dEQP-VK...with_push...storage_buffer.vertex*` case that previously
/// SIGSEGV'd through a null `vkGetDeviceProcAddr("vkCmdPushDescriptorSetKHR")`
/// result once roadmap H7g's own feature-bit flip let it reach this path for
/// the first time (`ImplementedEntrypoints.txt`/`vk_gen_entrypoints.py`'s own
/// `SUPPORTED_EXTENSIONS` previously omitted `VK_KHR_push_descriptor`, so
/// only the core alias was ever registered in the dispatch table).
TEST_F(PushDescriptorSetDispatchTest, KHRSuffixedEntryPointsProduceTheSameResult) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(4);
  uint32_t InitialValue = 7;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushDescriptorSetKHR(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0,
                            2, Writes);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + 1);

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// (roadmap F12) "When a command buffer begins recording, all push
/// descriptors are undefined" (`vkCmdPushDescriptorSet`'s own spec text):
/// re-beginning a command buffer must drop a previously-pushed binding
/// entirely, not merely leave it stale -- pushing only binding 1 the
/// second time around must see binding 0 (`in`) read back as zero, the
/// same "unwritten descriptor reads zero" behavior an ordinary,
/// never-written `DescriptorSet` binding already has (see
/// `StorageBufferDispatchTest`'s file-level scope), rather than the first
/// recording's own `in` value leaking through.
TEST_F(PushDescriptorSetDispatchTest,
       BeginCommandBufferDropsEveryPushDescriptorSet) {
  HostBuffer In = createStorageBuffer(4);
  HostBuffer Out = createStorageBuffer(4);
  uint32_t InitialValue = 5;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo InInfo{In.Buf, 0, 4};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[0].pBufferInfo = &InInfo;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushDescriptorSet(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 2,
                         Writes);
  vkEndCommandBuffer(CmdBuf);

  // Re-begin and push only binding 1 this time; if binding 0's push from
  // the recording above survived, `in` would still read `InitialValue`
  // instead of the zero an unwritten binding produces.
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdPushDescriptorSet(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                         &Writes[1]);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, 0u + 1); // in reads zero: not the earlier InitialValue.

  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// End-to-end V4 scenario: bind a uniform texel buffer and a storage texel
/// buffer over `VK_FORMAT_R32G32B32A32_SFLOAT` `VkBufferView`s, dispatch a
/// shader that reads one texel, adds a constant, and writes it to the
/// other, and observe the host-visible result -- "Implement uniform/storage
/// texel buffers" (see Descriptor.h's file comment for this milestone's
/// format scope).
class TexelBufferDispatchTest : public ::testing::Test {
protected:
  /// The shader `SetUp` assembles and dispatches; overridden by
  /// `IntTexelBufferDispatchTest` below to exercise the `<4 x i32>` shape
  /// instead of the default `<4 x float>` one.
  virtual const char *getShaderSource() { return kTexelBufferAddShader; }

  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkDescriptorSetLayoutBinding Bindings[2]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    Bindings[1].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 2;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(getShaderSource());
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 2;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  HostBuffer createTexelBuffer(VkDeviceSize Size) {
    HostBuffer Result;
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                       VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Result.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Result.Memory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, Result.Buf, Result.Memory, 0),
              VK_SUCCESS);
    EXPECT_EQ(
        vkMapMemory(Device, Result.Memory, 0, VK_WHOLE_SIZE, 0, &Result.Data),
        VK_SUCCESS);
    return Result;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(TexelBufferDispatchTest, ReadsAndWritesThroughBoundBufferViews) {
  HostBuffer In = createTexelBuffer(16); // One <4 x float> texel.
  HostBuffer Out = createTexelBuffer(16);
  float InitialValue[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  std::memcpy(In.Data, InitialValue, sizeof(InitialValue));

  VkBufferViewCreateInfo InViewInfo{};
  InViewInfo.buffer = In.Buf;
  InViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  InViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView InView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &InViewInfo, nullptr, &InView),
            VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &InView;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], InitialValue[0] + 1.0f);
  EXPECT_FLOAT_EQ(Result[1], InitialValue[1] + 1.0f);
  EXPECT_FLOAT_EQ(Result[2], InitialValue[2] + 1.0f);
  EXPECT_FLOAT_EQ(Result[3], InitialValue[3] + 1.0f);

  vkDestroyBufferView(Device, InView, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// V4 follow-up: the packed `R8G8B8A8_SNORM` counterpart of
/// `ReadsAndWritesThroughBoundBufferViews` above, reusing the same
/// `<4 x float>` shader (`kTexelBufferAddShader`) and only swapping the
/// bound `VkFormat` and buffer size (one packed `uint32_t` texel instead of
/// one `<4 x float>` texel) -- proving `femeCpuResourceLoadTypedV4F32`/
/// `StoreTypedV4F32`'s `R8G8B8A8_SNORM` conversion end to end through a
/// real compiled-and-dispatched SPIR-V shader.
TEST_F(TexelBufferDispatchTest, ReadsAndWritesThroughSnormBufferViews) {
  HostBuffer In = createTexelBuffer(4); // One packed R8G8B8A8_SNORM texel.
  HostBuffer Out = createTexelBuffer(4);
  // R=1.0 (0x7F), G=-1.0 (0x81), B=0.5 (~0x40), A=-0.5 (~0xC0).
  uint32_t InitialValue = 0xC0u << 24 | 0x40u << 16 | 0x81u << 8 | 0x7Fu;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkBufferViewCreateInfo InViewInfo{};
  InViewInfo.buffer = In.Buf;
  InViewInfo.format = VK_FORMAT_R8G8B8A8_SNORM;
  InViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView InView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &InViewInfo, nullptr, &InView),
            VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R8G8B8A8_SNORM;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &InView;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // The shader adds 1.0 to every lane before writing back; SNORM clamps
  // the result to [-1.0, 1.0]: R (1.0+1.0) and B (~0.504+1.0) both
  // saturate to 1.0 (127), G (-1.0+1.0) lands exactly at 0.0 (0), and A
  // (~-0.504+1.0) lands at ~0.496 (63).
  uint32_t RawResult;
  std::memcpy(&RawResult, Out.Data, sizeof(RawResult));
  int8_t R = (int8_t)(uint8_t)RawResult;
  int8_t G = (int8_t)(uint8_t)(RawResult >> 8);
  int8_t B = (int8_t)(uint8_t)(RawResult >> 16);
  int8_t A = (int8_t)(uint8_t)(RawResult >> 24);
  EXPECT_EQ(R, 127);
  EXPECT_EQ(G, 0);
  EXPECT_EQ(B, 127);
  EXPECT_NEAR(A, 63, 1);

  vkDestroyBufferView(Device, InView, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// `TexelBufferDispatchTest` above -- see `kIntTexelBufferAddShader`'s
/// comment. Reuses the base fixture's object-model setup, only swapping the
/// dispatched shader.
class IntTexelBufferDispatchTest : public TexelBufferDispatchTest {
protected:
  const char *getShaderSource() override { return kIntTexelBufferAddShader; }
};

TEST_F(IntTexelBufferDispatchTest, ReadsAndWritesThroughIntegerBufferViews) {
  HostBuffer In = createTexelBuffer(16); // One <4 x i32> texel.
  HostBuffer Out = createTexelBuffer(16);
  int32_t InitialValue[4] = {1, -2, 3, -4};
  std::memcpy(In.Data, InitialValue, sizeof(InitialValue));

  VkBufferViewCreateInfo InViewInfo{};
  InViewInfo.buffer = In.Buf;
  InViewInfo.format = VK_FORMAT_R32G32B32A32_UINT;
  InViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView InView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &InViewInfo, nullptr, &InView),
            VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R32G32B32A32_SINT;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &InView;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  int32_t Result[4];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result[0], InitialValue[0] + 1);
  EXPECT_EQ(Result[1], InitialValue[1] + 1);
  EXPECT_EQ(Result[2], InitialValue[2] + 1);
  EXPECT_EQ(Result[3], InitialValue[3] + 1);

  vkDestroyBufferView(Device, InView, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// V4 follow-up: the packed `R8G8B8A8_UINT`/`_SINT` counterpart of
/// `ReadsAndWritesThroughIntegerBufferViews` above -- same
/// `kIntTexelBufferAddShader`, only bound over the packed 8-bit-per-
/// component formats (one packed `uint32_t` texel each) instead of the
/// 32-bit identity ones, proving `femeCpuResourceLoadTypedV4I32`/
/// `StoreTypedV4I32`'s packed-byte conversion end to end.
TEST_F(IntTexelBufferDispatchTest, ReadsAndWritesThroughPackedByteBufferViews) {
  HostBuffer In = createTexelBuffer(4);  // One packed R8G8B8A8_UINT texel.
  HostBuffer Out = createTexelBuffer(4); // One packed R8G8B8A8_SINT texel.
  uint8_t InitialValue[4] = {1, 200, 3, 250};
  std::memcpy(In.Data, InitialValue, sizeof(InitialValue));

  VkBufferViewCreateInfo InViewInfo{};
  InViewInfo.buffer = In.Buf;
  InViewInfo.format = VK_FORMAT_R8G8B8A8_UINT;
  InViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView InView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &InViewInfo, nullptr, &InView),
            VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R8G8B8A8_SINT;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &InView;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // Read as unsigned bytes (255 + 1 == 0 read as UINT), zero-extended by
  // the load, incremented, and truncated back to one byte on store --
  // matching plain modular byte arithmetic, not signed saturation.
  int8_t Result[4];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result[0], 2);
  EXPECT_EQ((uint8_t)Result[1], 201u);
  EXPECT_EQ(Result[2], 4);
  EXPECT_EQ((uint8_t)Result[3], 251u);

  vkDestroyBufferView(Device, InView, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// (Roadmap L9) The scalar single-channel-format counterpart of
/// `IntTexelBufferDispatchTest` above -- same fixture, only bound over
/// `R32_UINT`/`R32_SINT` (one 4-byte scalar texel each) instead of the
/// 4-component `R32G32B32A32_*` identity formats, proving the new
/// `femeCpuResourceLoadTypedI32`/`StoreTypedI32` runtime helpers'
/// conversion end to end through a real compiled-and-dispatched SPIR-V
/// shader with a scalar `OpImageWrite` Texel operand -- exactly the shape
/// this milestone's own real `RWBuffer<int>` CTS reduction hit.
class ScalarIntTexelBufferDispatchTest : public TexelBufferDispatchTest {
protected:
  const char *getShaderSource() override {
    return kIntScalarTexelBufferAddShader;
  }
};

TEST_F(ScalarIntTexelBufferDispatchTest,
       ReadsAndWritesThroughScalarBufferViews) {
  HostBuffer In = createTexelBuffer(4);  // One scalar R32_UINT texel.
  HostBuffer Out = createTexelBuffer(4); // One scalar R32_SINT texel.
  uint32_t InitialValue = 41;
  std::memcpy(In.Data, &InitialValue, sizeof(InitialValue));

  VkBufferViewCreateInfo InViewInfo{};
  InViewInfo.buffer = In.Buf;
  InViewInfo.format = VK_FORMAT_R32_UINT;
  InViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView InView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &InViewInfo, nullptr, &InView),
            VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R32_SINT;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &InView;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  int32_t Result;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, (int32_t)InitialValue + 1);

  vkDestroyBufferView(Device, InView, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// (Roadmap L12b) A real dispatch confirming `shaderUniformTexelBufferArray
/// DynamicIndexing`/`shaderStorageTexelBufferArrayDynamicIndexing`: binds a
/// two-element array of uniform texel buffers plus a single storage texel
/// buffer, and dispatches `kTexelBufferArrayDynamicIndexShader` once per
/// array index with a `PushConstant`-supplied (not compile-time-constant)
/// index, confirming each dispatch reads the array element the runtime
/// index actually names rather than always element 0.
class TexelBufferArrayDynamicIndexDispatchTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkDescriptorSetLayoutBinding Bindings[2]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    Bindings[0].descriptorCount = 2;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    Bindings[1].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 2;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPushConstantRange Range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    LayoutInfo.pushConstantRangeCount = 1;
    LayoutInfo.pPushConstantRanges = &Range;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words =
        assembleSPIRV(kTexelBufferArrayDynamicIndexShader);
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 2},
        {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 2;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  HostBuffer createTexelBuffer(VkDeviceSize Size) {
    HostBuffer Result;
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                       VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Result.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Result.Memory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, Result.Buf, Result.Memory, 0),
              VK_SUCCESS);
    EXPECT_EQ(
        vkMapMemory(Device, Result.Memory, 0, VK_WHOLE_SIZE, 0, &Result.Data),
        VK_SUCCESS);
    return Result;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(TexelBufferArrayDynamicIndexDispatchTest,
       PushConstantIndexSelectsTheRightArrayElement) {
  HostBuffer In0 = createTexelBuffer(16); // Array element 0.
  HostBuffer In1 = createTexelBuffer(16); // Array element 1.
  HostBuffer Out = createTexelBuffer(16);
  float Value0[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  float Value1[4] = {5.0f, 6.0f, 7.0f, 8.0f};
  std::memcpy(In0.Data, Value0, sizeof(Value0));
  std::memcpy(In1.Data, Value1, sizeof(Value1));

  VkBufferViewCreateInfo View0Info{};
  View0Info.buffer = In0.Buf;
  View0Info.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  View0Info.range = VK_WHOLE_SIZE;
  VkBufferView View0 = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &View0Info, nullptr, &View0),
            VK_SUCCESS);
  VkBufferViewCreateInfo View1Info{};
  View1Info.buffer = In1.Buf;
  View1Info.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  View1Info.range = VK_WHOLE_SIZE;
  VkBufferView View1 = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &View1Info, nullptr, &View1),
            VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  VkWriteDescriptorSet Writes[3]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].dstArrayElement = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &View0;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 0;
  Writes[1].dstArrayElement = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &View1;
  Writes[2].dstSet = Set;
  Writes[2].dstBinding = 1;
  Writes[2].descriptorCount = 1;
  Writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[2].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 3, Writes, 0, nullptr);

  // Dispatch once with a push-constant index of 1: only a genuinely
  // dynamic index (not a compile-time constant baked into the shader)
  // could select element 1's own distinct value here.
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  uint32_t Index = 1;
  vkCmdPushConstants(CmdBuf, Layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4,
                     &Index);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result[0], Value1[0]);
  EXPECT_EQ(Result[1], Value1[1]);
  EXPECT_EQ(Result[2], Value1[2]);
  EXPECT_EQ(Result[3], Value1[3]);

  vkDestroyBufferView(Device, View0, nullptr);
  vkDestroyBufferView(Device, View1, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In0.Buf, nullptr);
  vkDestroyBuffer(Device, In1.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In0.Memory, nullptr);
  vkFreeMemory(Device, In1.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// (Roadmap L12b) A real dispatch confirming `descriptorBindingPartially
/// Bound`: array element 1 of the binding-0 uniform texel buffer array is
/// never written at all (unlike the sibling test above, which writes both
/// elements), yet a dispatch that dynamically indexes it (via the same
/// `PushConstant`-supplied index) still completes and reads back the
/// all-zero descriptor `Descriptor.h`'s own file comment documents for an
/// unwritten array element, rather than crashing on an invalid handle.
TEST_F(TexelBufferArrayDynamicIndexDispatchTest,
       UnwrittenArrayElementReadsAsZeroInsteadOfCrashing) {
  HostBuffer In0 = createTexelBuffer(16); // Array element 0 -- written.
  HostBuffer Out = createTexelBuffer(16);
  float Value0[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  std::memcpy(In0.Data, Value0, sizeof(Value0));

  VkBufferViewCreateInfo View0Info{};
  View0Info.buffer = In0.Buf;
  View0Info.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  View0Info.range = VK_WHOLE_SIZE;
  VkBufferView View0 = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &View0Info, nullptr, &View0),
            VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  // Array element 1 is deliberately left unwritten -- no
  // `VkWriteDescriptorSet` targets `dstArrayElement = 1` at all.
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].dstArrayElement = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &View0;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  uint32_t Index = 1;
  vkCmdPushConstants(CmdBuf, Layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4,
                     &Index);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result[0], 0.0f);
  EXPECT_EQ(Result[1], 0.0f);
  EXPECT_EQ(Result[2], 0.0f);
  EXPECT_EQ(Result[3], 0.0f);

  vkDestroyBufferView(Device, View0, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In0.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In0.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// (Roadmap L12b) A real dispatch confirming `descriptorBindingUniform
/// TexelBufferUpdateAfterBind`/`descriptorBindingStorageTexelBufferUpdate
/// AfterBind` (and, by the same synchronous-`vkQueueSubmit` reasoning,
/// every other implemented descriptor type's own update-after-bind bit --
/// see `EntryPoints.cpp`'s comment on this cluster): `vkUpdateDescriptorSets`
/// is called again *after* `vkCmdBindDescriptorSets` has already been
/// recorded into the command buffer, replacing array element 0's own
/// bound view with a different one, before the command buffer is ever
/// submitted. `runDispatch` only resolves the bound descriptor sets'
/// current contents when `vkQueueSubmit` actually executes the recorded
/// commands (`executeCommandsInto`/`buildBoundResources`, `CommandBuffer.
/// cpp`), so the dispatch must observe the *second* write, not the one
/// live at record time -- exactly what update-after-bind promises.
TEST_F(TexelBufferArrayDynamicIndexDispatchTest,
       DescriptorUpdatedAfterBindingIsVisibleAtSubmission) {
  HostBuffer In0 = createTexelBuffer(16);
  HostBuffer In0Replacement = createTexelBuffer(16);
  HostBuffer Out = createTexelBuffer(16);
  float OriginalValue[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  float ReplacementValue[4] = {9.0f, 10.0f, 11.0f, 12.0f};
  std::memcpy(In0.Data, OriginalValue, sizeof(OriginalValue));
  std::memcpy(In0Replacement.Data, ReplacementValue, sizeof(ReplacementValue));

  VkBufferViewCreateInfo View0Info{};
  View0Info.buffer = In0.Buf;
  View0Info.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  View0Info.range = VK_WHOLE_SIZE;
  VkBufferView View0 = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &View0Info, nullptr, &View0),
            VK_SUCCESS);
  VkBufferViewCreateInfo ReplacementViewInfo{};
  ReplacementViewInfo.buffer = In0Replacement.Buf;
  ReplacementViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  ReplacementViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView ReplacementView = VK_NULL_HANDLE;
  ASSERT_EQ(
      vkCreateBufferView(Device, &ReplacementViewInfo, nullptr,
                         &ReplacementView),
      VK_SUCCESS);
  VkBufferViewCreateInfo OutViewInfo{};
  OutViewInfo.buffer = Out.Buf;
  OutViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
  OutViewInfo.range = VK_WHOLE_SIZE;
  VkBufferView OutView = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBufferView(Device, &OutViewInfo, nullptr, &OutView),
            VK_SUCCESS);

  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].dstArrayElement = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  Writes[0].pTexelBufferView = &View0;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
  Writes[1].pTexelBufferView = &OutView;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  uint32_t Index = 0;
  vkCmdPushConstants(CmdBuf, Layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4,
                     &Index);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  // Replace array element 0's own bound view *after* the bind/dispatch
  // above was already recorded, but before submission.
  VkWriteDescriptorSet ReplacementWrite{};
  ReplacementWrite.dstSet = Set;
  ReplacementWrite.dstBinding = 0;
  ReplacementWrite.dstArrayElement = 0;
  ReplacementWrite.descriptorCount = 1;
  ReplacementWrite.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  ReplacementWrite.pTexelBufferView = &ReplacementView;
  vkUpdateDescriptorSets(Device, 1, &ReplacementWrite, 0, nullptr);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4];
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result[0], ReplacementValue[0]);
  EXPECT_EQ(Result[1], ReplacementValue[1]);
  EXPECT_EQ(Result[2], ReplacementValue[2]);
  EXPECT_EQ(Result[3], ReplacementValue[3]);

  vkDestroyBufferView(Device, View0, nullptr);
  vkDestroyBufferView(Device, ReplacementView, nullptr);
  vkDestroyBufferView(Device, OutView, nullptr);
  vkDestroyBuffer(Device, In0.Buf, nullptr);
  vkDestroyBuffer(Device, In0Replacement.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, In0.Memory, nullptr);
  vkFreeMemory(Device, In0Replacement.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

class UniformBufferDispatchTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkDescriptorSetLayoutBinding Bindings[2]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[1].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 2;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(kUniformBufferReadShader);
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 2;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  HostBuffer createBuffer(VkDeviceSize Size, VkBufferUsageFlags Usage) {
    HostBuffer Result;
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = Usage;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Result.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Result.Memory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, Result.Buf, Result.Memory, 0),
              VK_SUCCESS);
    EXPECT_EQ(
        vkMapMemory(Device, Result.Memory, 0, VK_WHOLE_SIZE, 0, &Result.Data),
        VK_SUCCESS);
    return Result;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(UniformBufferDispatchTest, ReadsSecondFieldThroughBoundDescriptorSet) {
  HostBuffer Cb = createBuffer(8, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  HostBuffer Out = createBuffer(4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  uint32_t CbFields[2] = {10, 20};
  std::memcpy(Cb.Data, CbFields, sizeof(CbFields));

  VkDescriptorBufferInfo CbInfo{Cb.Buf, 0, 8};
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  Writes[0].pBufferInfo = &CbInfo;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, CbFields[1]); // The second field, not the first.

  vkDestroyBuffer(Device, Cb.Buf, nullptr);
  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, Cb.Memory, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

/// Roadmap L180: an inline uniform block is indistinguishable from an
/// ordinary `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER` at the SPIR-V level -- it
/// reuses `kUniformBufferReadShader` unmodified -- so this exercises
/// `CommandBuffer.cpp`'s `buildBoundResources` reading
/// `DescriptorSet::inlineUniformBlockData` (rather than the ordinary
/// `bindingArray`/`Buffer` path `UniformBufferDispatchTest` above covers)
/// end to end through a real dispatch.
class InlineUniformBlockDispatchTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkDescriptorSetLayoutBinding Bindings[2]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
    Bindings[0].descriptorCount = 8; // 8 bytes, matching the shader's cb.
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[1].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 2;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(kUniformBufferReadShader);
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[2] = {
        {VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 8},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 2;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  HostBuffer createBuffer(VkDeviceSize Size, VkBufferUsageFlags Usage) {
    HostBuffer Result;
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = Usage;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Result.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Result.Memory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, Result.Buf, Result.Memory, 0),
              VK_SUCCESS);
    EXPECT_EQ(
        vkMapMemory(Device, Result.Memory, 0, VK_WHOLE_SIZE, 0, &Result.Data),
        VK_SUCCESS);
    return Result;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(InlineUniformBlockDispatchTest, ReadsSecondFieldThroughBoundBlock) {
  HostBuffer Out = createBuffer(4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

  uint32_t CbFields[2] = {10, 20};
  VkWriteDescriptorSetInlineUniformBlock InlineInfo{};
  InlineInfo.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK;
  InlineInfo.dataSize = sizeof(CbFields);
  InlineInfo.pData = CbFields;

  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].pNext = &InlineInfo;
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 0;
  Writes[0].dstArrayElement = 0; // Byte offset, not an array index.
  Writes[0].descriptorCount = sizeof(CbFields);
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 1;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Out.Data, sizeof(Result));
  EXPECT_EQ(Result, CbFields[1]); // The second field, not the first.

  vkDestroyBuffer(Device, Out.Buf, nullptr);
  vkFreeMemory(Device, Out.Memory, nullptr);
}

class PushConstantDispatchTest : public ::testing::Test {
protected:
  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    VkDescriptorSetLayoutBinding Binding{};
    Binding.binding = 0;
    Binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Binding.descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 1;
    SetLayoutInfo.pBindings = &Binding;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPushConstantRange Range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    LayoutInfo.pushConstantRangeCount = 1;
    LayoutInfo.pPushConstantRanges = &Range;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(kPushConstantAddShader);
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    ASSERT_EQ(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                       nullptr, &Pipeline),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 1;
    PoolInfo.pPoolSizes = &PoolSize;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  HostBuffer createStorageBuffer(VkDeviceSize Size) {
    HostBuffer Result;
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = Size;
    BufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    EXPECT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Result.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = Size;
    AllocInfo.memoryTypeIndex = 0;
    EXPECT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Result.Memory),
              VK_SUCCESS);
    EXPECT_EQ(vkBindBufferMemory(Device, Result.Buf, Result.Memory, 0),
              VK_SUCCESS);
    EXPECT_EQ(
        vkMapMemory(Device, Result.Memory, 0, VK_WHOLE_SIZE, 0, &Result.Data),
        VK_SUCCESS);
    return Result;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

TEST_F(PushConstantDispatchTest, PushedBytesReachTheDispatch) {
  HostBuffer Buf = createStorageBuffer(4);
  uint32_t InitialValue = 10;
  std::memcpy(Buf.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo BufInfo{Buf.Buf, 0, 4};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Write.pBufferInfo = &BufInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  uint32_t PushValue = 32;
  vkCmdPushConstants(CmdBuf, Layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                     sizeof(PushValue), &PushValue);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Buf.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + PushValue);

  vkDestroyBuffer(Device, Buf.Buf, nullptr);
  vkFreeMemory(Device, Buf.Memory, nullptr);
}

TEST_F(PushConstantDispatchTest, UnpushedBytesReadAsZero) {
  // No `vkCmdPushConstants` call at all: the command buffer's push-constant
  // state starts zero-initialized (see "Descriptor Model"'s "declared but
  // never written" convention), so the shader observes 0.
  HostBuffer Buf = createStorageBuffer(4);
  uint32_t InitialValue = 10;
  std::memcpy(Buf.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo BufInfo{Buf.Buf, 0, 4};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Write.pBufferInfo = &BufInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Buf.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue);

  vkDestroyBuffer(Device, Buf.Buf, nullptr);
  vkFreeMemory(Device, Buf.Memory, nullptr);
}

// Roadmap E6: `VK_KHR_maintenance6`'s `vkCmdBindDescriptorSets2`/
// `vkCmdPushConstants2` are shape-compatible `pNext`-extensible wrappers
// around `vkCmdBindDescriptorSets`/`vkCmdPushConstants`; this exercises both
// together through the same dispatch the non-`2` equivalents above already
// cover, confirming they reach the identical `CommandBuffer` state.
TEST_F(PushConstantDispatchTest,
       BindDescriptorSets2AndPushConstants2ReachTheDispatch) {
  HostBuffer Buf = createStorageBuffer(4);
  uint32_t InitialValue = 10;
  std::memcpy(Buf.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo BufInfo{Buf.Buf, 0, 4};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Write.pBufferInfo = &BufInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);

  VkBindDescriptorSetsInfo BindInfo{};
  BindInfo.sType = VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO;
  BindInfo.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  BindInfo.layout = Layout;
  BindInfo.firstSet = 0;
  BindInfo.descriptorSetCount = 1;
  BindInfo.pDescriptorSets = &Set;
  BindInfo.dynamicOffsetCount = 0;
  BindInfo.pDynamicOffsets = nullptr;
  vkCmdBindDescriptorSets2(CmdBuf, &BindInfo);

  uint32_t PushValue = 32;
  VkPushConstantsInfo PushInfo{};
  PushInfo.sType = VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO;
  PushInfo.layout = Layout;
  PushInfo.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  PushInfo.offset = 0;
  PushInfo.size = sizeof(PushValue);
  PushInfo.pValues = &PushValue;
  vkCmdPushConstants2(CmdBuf, &PushInfo);

  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Buf.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + PushValue);

  vkDestroyBuffer(Device, Buf.Buf, nullptr);
  vkFreeMemory(Device, Buf.Memory, nullptr);
}

/// (roadmap L412(f)) Regression test for `vkCmdBindDescriptorSets2`'s own
/// state-dropping bug this session found while triaging
/// `dEQP-VK.binding_model.stages.*`: a single call whose `stageFlags`
/// includes both a graphics stage (e.g. `VK_SHADER_STAGE_FRAGMENT_BIT`) and
/// `VK_SHADER_STAGE_COMPUTE_BIT` must bind the same descriptor sets to
/// *both* pipeline bind points (per spec: "If a ... value corresponding to
/// a shader stage used in a graphics pipeline is included in stageFlags,
/// the graphics pipeline bind point is included. If ...
/// VK_SHADER_STAGE_COMPUTE_BIT ... is included ..., the compute pipeline
/// bind point is included."), not just one. A prior version silently
/// dropped the graphics bind.
TEST_F(PushConstantDispatchTest,
       BindDescriptorSets2WithCombinedStageFlagsBindsBothPoints) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);

  VkBindDescriptorSetsInfo BindInfo{};
  BindInfo.sType = VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO;
  BindInfo.stageFlags =
      VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
  BindInfo.layout = Layout;
  BindInfo.firstSet = 0;
  BindInfo.descriptorSetCount = 1;
  BindInfo.pDescriptorSets = &Set;
  BindInfo.dynamicOffsetCount = 0;
  BindInfo.pDynamicOffsets = nullptr;
  vkCmdBindDescriptorSets2(CmdBuf, &BindInfo);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  llvm::ArrayRef<RecordedCommand> Commands = Recorded->commands();
  ASSERT_EQ(Commands.size(), 2u);
  EXPECT_EQ(Commands[0].Op, RecordedCommand::Kind::BindDescriptorSets);
  EXPECT_EQ(Commands[0].BindPoint, VK_PIPELINE_BIND_POINT_GRAPHICS);
  EXPECT_EQ(Commands[1].Op, RecordedCommand::Kind::BindDescriptorSets);
  EXPECT_EQ(Commands[1].BindPoint, VK_PIPELINE_BIND_POINT_COMPUTE);
}

/// (roadmap L129) Regression test for the push-constant state-isolation
/// bug this milestone found while fixing `L125(t)`'s own descriptor-set
/// equivalent: per Vulkan spec ("Descriptor Model"), "Graphics and Compute
/// bind points maintain separate push constant state", so a push recorded
/// with a `stageFlags` mask naming only graphics stages (e.g.
/// `VK_SHADER_STAGE_VERTEX_BIT`) must never be visible to -- or clobber --
/// the compute bind point's own separately-tracked push-constant bytes
/// (and vice versa). No real graphics pipeline or draw is needed to
/// reproduce this: `vkCmdPushConstants` performs no validation against any
/// currently-bound pipeline layout (see its own comment), so a
/// graphics-only-stage push can be recorded and its isolation observed
/// purely through a compute dispatch. This pushes a real value at the
/// compute bind point, then (mirroring `L125(t)`'s own interleaving style)
/// pushes an unrelated sentinel at a graphics-only stage to the *same*
/// byte range, and confirms the dispatch that follows still reads the
/// compute-pushed value rather than the interleaved graphics-only push
/// clobbering it (the bug this session found: both bind points previously
/// shared one `PushConstants` buffer with no `stageFlags`-based routing at
/// all).
TEST_F(PushConstantDispatchTest,
       GraphicsOnlyPushDoesNotClobberComputeBoundPushConstants) {
  HostBuffer Buf = createStorageBuffer(4);
  uint32_t InitialValue = 10;
  std::memcpy(Buf.Data, &InitialValue, sizeof(InitialValue));

  VkDescriptorBufferInfo BufInfo{Buf.Buf, 0, 4};
  VkWriteDescriptorSet Write{};
  Write.dstSet = Set;
  Write.dstBinding = 0;
  Write.descriptorCount = 1;
  Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Write.pBufferInfo = &BufInfo;
  vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);

  uint32_t ComputePushValue = 32;
  vkCmdPushConstants(CmdBuf, Layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                     sizeof(ComputePushValue), &ComputePushValue);

  // A graphics-only push to the same byte range: must land in the
  // graphics bind point's own push-constant state, not overwrite the
  // compute push above.
  uint32_t GraphicsSentinel = 0xCAFEF00D;
  vkCmdPushConstants(CmdBuf, Layout, VK_SHADER_STAGE_VERTEX_BIT, 0,
                     sizeof(GraphicsSentinel), &GraphicsSentinel);

  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint32_t Result = 0;
  std::memcpy(&Result, Buf.Data, sizeof(Result));
  EXPECT_EQ(Result, InitialValue + ComputePushValue);

  vkDestroyBuffer(Device, Buf.Buf, nullptr);
  vkFreeMemory(Device, Buf.Memory, nullptr);
}

TEST_F(CommandBufferTest, QueryPoolWriteTimestampThenGetResults) {
  VkQueryPoolCreateInfo PoolInfo{};
  PoolInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
  PoolInfo.queryCount = 2;
  VkQueryPool QPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateQueryPool(Device, &PoolInfo, nullptr, &QPool), VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdResetQueryPool(CmdBuf, QPool, 0, 2);
  vkCmdWriteTimestamp(CmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, QPool, 0);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // stride must fit one entry: value + availability flag, when
  // VK_QUERY_RESULT_WITH_AVAILABILITY_BIT is set.
  uint64_t Results[4] = {0xDEADBEEFDEADBEEFull, 0xDEADBEEFDEADBEEFull,
                         0xDEADBEEFDEADBEEFull, 0xDEADBEEFDEADBEEFull};
  EXPECT_EQ(vkGetQueryPoolResults(Device, QPool, 0, 2, sizeof(Results), Results,
                                  2 * sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT |
                                      VK_QUERY_RESULT_WITH_AVAILABILITY_BIT),
            VK_NOT_READY); // Query 1 is not yet available.
  // Every timestamp query now samples a real monotonic clock (roadmap
  // L414a; see QueryPool.h's file comment), so query 0's own value is no
  // longer a fixed, predictable constant -- only that it is non-zero (the
  // host clock has been running since well before this process started)
  // and that query 1, which was reset but never written, stays untouched
  // at its sentinel. Per spec, an unavailable query with neither
  // VK_QUERY_RESULT_WAIT_BIT nor VK_QUERY_RESULT_PARTIAL_BIT set has its
  // *value* left untouched (only its availability flag is written).
  EXPECT_NE(Results[0], 0u); // Query 0's value: a real timestamp.
  EXPECT_EQ(Results[1], 1u); // Query 0's availability: available.
  EXPECT_EQ(Results[2], 0xDEADBEEFDEADBEEFull); // Query 1's value: untouched.
  EXPECT_EQ(Results[3], 0u); // Query 1's availability: unavailable.

  uint64_t Availability[2] = {0, 0};
  EXPECT_EQ(vkGetQueryPoolResults(Device, QPool, 0, 2, sizeof(Availability),
                                  Availability, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT),
            VK_NOT_READY); // Query 1 is still unavailable.

  vkDestroyQueryPool(Device, QPool, nullptr);
}

// (Roadmap L414a) Two `vkCmdWriteTimestamp` calls, separated in time by a
// command-buffer re-submission, sample two independent monotonic-clock
// values -- unlike the pre-L414a placeholder (always zero), a real second
// sample is never required to equal the first, and `QueryPool::
// writeTimestamp` samples `std::chrono::steady_clock` (monotonic, so a
// later sample is never earlier than a prior one) rather than any
// wall-clock that could run backwards.
TEST_F(CommandBufferTest, QueryPoolWriteTimestampTwiceIsMonotonic) {
  VkQueryPoolCreateInfo PoolInfo{};
  PoolInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
  PoolInfo.queryCount = 2;
  VkQueryPool QPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateQueryPool(Device, &PoolInfo, nullptr, &QPool), VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdResetQueryPool(CmdBuf, QPool, 0, 2);
  vkCmdWriteTimestamp(CmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, QPool, 0);
  vkCmdWriteTimestamp(CmdBuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, QPool, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint64_t Results[2] = {0, 0};
  EXPECT_EQ(vkGetQueryPoolResults(Device, QPool, 0, 2, sizeof(Results),
                                  Results, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT),
            VK_SUCCESS);
  EXPECT_NE(Results[0], 0u);
  EXPECT_NE(Results[1], 0u);
  EXPECT_LE(Results[0], Results[1]); // Monotonic: query 1 ran after query 0.

  vkDestroyQueryPool(Device, QPool, nullptr);
}

/// (Roadmap H9) A `VK_QUERY_TYPE_PIPELINE_STATISTICS` pool scoped around a
/// dispatch (rather than a draw): `COMPUTE_SHADER_INVOCATIONS_BIT` is the
/// one counter that only makes sense across a dispatch (see `runDispatch`'s
/// own comment on why its accumulation is separate from every draw-path
/// counter). `kEmptyComputeShader`'s `LocalSize 1, 1, 1` means each of the
/// dispatch's `2*3*1 = 6` groups launches exactly one invocation.
TEST_F(CommandBufferTest, PipelineStatisticsQueryCountsComputeInvocations) {
  VkQueryPoolCreateInfo PoolInfo{};
  PoolInfo.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
  PoolInfo.queryCount = 1;
  PoolInfo.pipelineStatistics =
      VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
  VkQueryPool QPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateQueryPool(Device, &PoolInfo, nullptr, &QPool), VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdResetQueryPool(CmdBuf, QPool, 0, 1);
  vkCmdBeginQuery(CmdBuf, QPool, 0, 0);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(CmdBuf, 2, 3, 1);
  vkCmdEndQuery(CmdBuf, QPool, 0);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint64_t Results[2] = {0, 0};
  EXPECT_EQ(vkGetQueryPoolResults(Device, QPool, 0, 1, sizeof(Results),
                                  Results, 2 * sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT |
                                      VK_QUERY_RESULT_WITH_AVAILABILITY_BIT),
            VK_SUCCESS);
  EXPECT_EQ(Results[0], 6u); // ComputeShaderInvocations: 2*3*1 groups * 1.
  EXPECT_EQ(Results[1], 1u); // Availability.

  vkDestroyQueryPool(Device, QPool, nullptr);
}

/// (Roadmap H9) `vkCreateQueryPool` rejects a `pipelineStatistics` mask with
/// any bit set outside the 11 core `VkQueryPipelineStatisticFlagBits` --
/// mirrors the same "trust the loader/validation layer for legality, but
/// still reject a value with no defined meaning" precedent every other
/// flags-mask-accepting entry point in this ICD already follows.
TEST_F(CommandBufferTest, QueryPoolRejectsUnknownPipelineStatisticsBit) {
  VkQueryPoolCreateInfo PoolInfo{};
  PoolInfo.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
  PoolInfo.queryCount = 1;
  PoolInfo.pipelineStatistics = 0x80000000u;
  VkQueryPool QPool = VK_NULL_HANDLE;
  EXPECT_EQ(vkCreateQueryPool(Device, &PoolInfo, nullptr, &QPool),
            VK_ERROR_INITIALIZATION_FAILED);
}

/// (Roadmap H9) `vkGetQueryPoolResults`, without `VK_QUERY_RESULT_WAIT_BIT`
/// or `VK_QUERY_RESULT_PARTIAL_BIT` set, must leave an unavailable query's
/// own value untouched in `pData` -- only its availability flag gets
/// written (spec: "no result values are written to pData for queries that
/// are in the unavailable state ... However, availability state is still
/// written"). Discovered by a real `dEQP-VK.query_pool.statistics_query.
/// host_query_reset.compute_shader_invocations.*` CTS re-run: after a host
/// `vkResetQueryPool` following a successful read, CTS re-reads without
/// `WAIT_BIT` and expects the previously-read value to survive unchanged
/// (only availability flips to 0) -- this ICD previously always
/// overwrote the value with 0 whenever `WAIT_BIT` was unset, regardless of
/// availability.
TEST_F(CommandBufferTest, GetQueryPoolResultsLeavesUnavailableValueUntouched) {
  VkQueryPoolCreateInfo PoolInfo{};
  PoolInfo.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
  PoolInfo.queryCount = 1;
  PoolInfo.pipelineStatistics =
      VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
  VkQueryPool QPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateQueryPool(Device, &PoolInfo, nullptr, &QPool), VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdResetQueryPool(CmdBuf, QPool, 0, 1);
  vkCmdBeginQuery(CmdBuf, QPool, 0, 0);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(CmdBuf, 2, 3, 1);
  vkCmdEndQuery(CmdBuf, QPool, 0);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint64_t Results[2] = {0, 0};
  ASSERT_EQ(vkGetQueryPoolResults(Device, QPool, 0, 1, sizeof(Results),
                                  Results, 2 * sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT |
                                      VK_QUERY_RESULT_WITH_AVAILABILITY_BIT),
            VK_SUCCESS);
  ASSERT_EQ(Results[0], 6u);
  ASSERT_EQ(Results[1], 1u);

  vkResetQueryPool(Device, QPool, 0, 1);
  // No VK_QUERY_RESULT_WAIT_BIT/VK_QUERY_RESULT_PARTIAL_BIT: the value must
  // stay 6 (unwritten), only the availability flag flips to 0.
  EXPECT_EQ(vkGetQueryPoolResults(Device, QPool, 0, 1, sizeof(Results),
                                  Results, 2 * sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT |
                                      VK_QUERY_RESULT_WITH_AVAILABILITY_BIT),
            VK_NOT_READY);
  EXPECT_EQ(Results[0], 6u); // Untouched, per spec.
  EXPECT_EQ(Results[1], 0u); // Availability: unavailable.

  vkDestroyQueryPool(Device, QPool, nullptr);
}

// Roadmap E3: `vkCmdWriteTimestamp2`'s 2-stage-mask `stage` argument
// mirrors `QueryPoolWriteTimestampThenGetResults` above.
TEST_F(CommandBufferTest, QueryPoolWriteTimestamp2ThenGetResults) {
  VkQueryPoolCreateInfo PoolInfo{};
  PoolInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
  PoolInfo.queryCount = 1;
  VkQueryPool QPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateQueryPool(Device, &PoolInfo, nullptr, &QPool), VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdResetQueryPool(CmdBuf, QPool, 0, 1);
  vkCmdWriteTimestamp2(CmdBuf, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, QPool, 0);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint64_t Results[2] = {0xDEADBEEFDEADBEEFull, 0xDEADBEEFDEADBEEFull};
  EXPECT_EQ(vkGetQueryPoolResults(
                Device, QPool, 0, 1, sizeof(Results), Results, sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT),
            VK_SUCCESS);
  EXPECT_NE(Results[0], 0u); // Query 0's value: a real timestamp.
  EXPECT_EQ(Results[1], 1u); // Query 0's availability: available.

  vkDestroyQueryPool(Device, QPool, nullptr);
}

/// (Roadmap H21b) `vkCmdBeginTransformFeedbackEXT`/
/// `vkCmdEndTransformFeedbackEXT` around a `vkCmdBindTransformFeedbackBuffers
/// EXT`-bound counter buffer: since nothing yet captures any transform-
/// feedback bytes (roadmap H21c), the counter buffer must read back exactly
/// 0 after `vkCmdEndTransformFeedbackEXT` -- the truthful "zero bytes were
/// really captured" answer, not a stub.
TEST_F(CommandBufferTest, TransformFeedbackEndWritesZeroToCounterBuffer) {
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 4;
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT;
  VkBuffer CounterBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &CounterBuf),
            VK_SUCCESS);

  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 4;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory), VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, CounterBuf, Memory, 0), VK_SUCCESS);

  void *Data = nullptr;
  ASSERT_EQ(vkMapMemory(Device, Memory, 0, 4, 0, &Data), VK_SUCCESS);
  *static_cast<uint32_t *>(Data) = 0xDEADBEEFu; // A sentinel to overwrite.

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  VkDeviceSize Offset = 0;
  vkCmdBindTransformFeedbackBuffersEXT(CmdBuf, 0, 1, &CounterBuf, &Offset,
                                       nullptr);
  vkCmdBeginTransformFeedbackEXT(CmdBuf, 0, 0, nullptr, nullptr);
  vkCmdEndTransformFeedbackEXT(CmdBuf, 0, 1, &CounterBuf, nullptr);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
  EXPECT_EQ(*static_cast<uint32_t *>(Data), 0u);

  vkUnmapMemory(Device, Memory);
  vkDestroyBuffer(Device, CounterBuf, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// (Roadmap L419(m)) `vkCmdBeginTransformFeedbackEXT` with a non-null
/// `pCounterBuffers[0]` must *resume* from that counter buffer's own
/// stored byte offset instead of unconditionally starting at 0: with no
/// draw in between to add any newly-captured bytes, a matching
/// `vkCmdEndTransformFeedbackEXT` against the same counter buffer must
/// read back exactly the value it started with, proving the begin call
/// loaded it rather than resetting to 0 (which `dEQP-VK.transform_
/// feedback.simple.resume_*`'s own 27 failing cases exposed: every
/// multi-pass resume silently restarted its capture at byte 0, so the
/// first already-captured record was overwritten instead of preserved).
TEST_F(CommandBufferTest, TransformFeedbackBeginResumesFromCounterBuffer) {
  VkBufferCreateInfo BufferInfo{};
  BufferInfo.size = 4;
  BufferInfo.usage = VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT;
  VkBuffer CounterBuf = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &CounterBuf),
            VK_SUCCESS);

  VkMemoryAllocateInfo AllocInfo{};
  AllocInfo.allocationSize = 4;
  AllocInfo.memoryTypeIndex = 0;
  VkDeviceMemory Memory = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Memory), VK_SUCCESS);
  ASSERT_EQ(vkBindBufferMemory(Device, CounterBuf, Memory, 0), VK_SUCCESS);

  void *Data = nullptr;
  ASSERT_EQ(vkMapMemory(Device, Memory, 0, 4, 0, &Data), VK_SUCCESS);
  // A prior (simulated) `vkCmdEndTransformFeedbackEXT` already stored this
  // "128 bytes already captured" count; resuming must preserve it.
  *static_cast<uint32_t *>(Data) = 128u;

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  VkDeviceSize Offset = 0;
  vkCmdBindTransformFeedbackBuffersEXT(CmdBuf, 0, 1, &CounterBuf, &Offset,
                                       nullptr);
  vkCmdBeginTransformFeedbackEXT(CmdBuf, 0, 1, &CounterBuf, &Offset);
  vkCmdEndTransformFeedbackEXT(CmdBuf, 0, 1, &CounterBuf, &Offset);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
  EXPECT_EQ(*static_cast<uint32_t *>(Data), 128u);

  vkUnmapMemory(Device, Memory);
  vkDestroyBuffer(Device, CounterBuf, nullptr);
  vkFreeMemory(Device, Memory, nullptr);
}

/// (Roadmap H21b) A second `vkCmdBeginTransformFeedbackEXT` with no
/// matching `vkCmdEndTransformFeedbackEXT` in between must fail, the same
/// nested-scope rule `vkCmdBeginQuery` already enforces for itself.
TEST_F(CommandBufferTest, TransformFeedbackRejectsNestedBegin) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBeginTransformFeedbackEXT(CmdBuf, 0, 0, nullptr, nullptr);
  vkCmdBeginTransformFeedbackEXT(CmdBuf, 0, 0, nullptr, nullptr);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Failed());
}

/// (Roadmap H21b) `vkCmdEndTransformFeedbackEXT` with no matching begin
/// must fail rather than silently succeed.
TEST_F(CommandBufferTest, TransformFeedbackRejectsEndWithNoBegin) {
  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdEndTransformFeedbackEXT(CmdBuf, 0, 0, nullptr, nullptr);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Failed());
}

/// (Roadmap H21b, updated by L403) `vkCmdBeginQueryIndexedEXT`/
/// `vkCmdEndQueryIndexedEXT` behave exactly like `vkCmdBeginQuery`/
/// `vkCmdEndQuery` for any query type other than
/// `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT` -- `index` only ever
/// selects which geometry-shader output stream a primitives-generated
/// query counts (see `CommandBuffer.cpp`'s own `beginQuery`/
/// `accumulatePipelineStats`), so a plain
/// `VK_QUERY_TYPE_PIPELINE_STATISTICS` pool like this one ignores it
/// precisely as before -- confirmed the same way
/// `QueryPoolWriteTimestampThenGetResults` above confirms its own
/// non-indexed counterpart, by reading back a real query result.
TEST_F(CommandBufferTest, QueryIndexedDelegatesToNonIndexedQuery) {
  VkQueryPoolCreateInfo PoolInfo{};
  PoolInfo.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
  PoolInfo.queryCount = 1;
  PoolInfo.pipelineStatistics =
      VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
  VkQueryPool QPool = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateQueryPool(Device, &PoolInfo, nullptr, &QPool), VK_SUCCESS);

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdResetQueryPool(CmdBuf, QPool, 0, 1);
  vkCmdBeginQueryIndexedEXT(CmdBuf, QPool, 0, 0, /*index=*/3);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(CmdBuf, 2, 3, 1);
  vkCmdEndQueryIndexedEXT(CmdBuf, QPool, 0, /*index=*/3);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  uint64_t Results[2] = {0, 0};
  EXPECT_EQ(vkGetQueryPoolResults(Device, QPool, 0, 1, sizeof(Results), Results,
                                  2 * sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT |
                                      VK_QUERY_RESULT_WITH_AVAILABILITY_BIT),
            VK_SUCCESS);
  EXPECT_EQ(Results[0], 6u); // ComputeShaderInvocations: 2*3*1 groups * 1.
  EXPECT_EQ(Results[1], 1u); // Availability.

  vkDestroyQueryPool(Device, QPool, nullptr);
}

TEST_F(CommandBufferTest, ExecuteCommandsInterpretsSecondaryIntoPrimary) {
  VkCommandBufferAllocateInfo SecondaryAllocInfo{};
  SecondaryAllocInfo.commandPool = Pool;
  SecondaryAllocInfo.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
  SecondaryAllocInfo.commandBufferCount = 1;
  VkCommandBuffer Secondary = VK_NULL_HANDLE;
  ASSERT_EQ(vkAllocateCommandBuffers(Device, &SecondaryAllocInfo, &Secondary),
            VK_SUCCESS);
  EXPECT_EQ(fromHandle<CommandBuffer>(Secondary)->level(),
            VK_COMMAND_BUFFER_LEVEL_SECONDARY);

  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(Secondary, &BeginInfo);
  vkCmdBindPipeline(Secondary, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdDispatch(Secondary, 1, 1, 1);
  vkEndCommandBuffer(Secondary);

  VkCommandBuffer Primary = allocateCommandBuffer();
  vkBeginCommandBuffer(Primary, &BeginInfo);
  vkCmdExecuteCommands(Primary, 1, &Secondary);
  vkEndCommandBuffer(Primary);

  auto *Recorded = fromHandle<CommandBuffer>(Primary);
  ASSERT_EQ(Recorded->commands().size(), 1u);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());
}

} // namespace

namespace {

/// (Roadmap R30 / V5) A dispatch that samples a bound 2x2
/// `R32G32B32A32_SFLOAT` image through a bound sampler and writes the
/// sampled texel to a storage buffer. This is the scenario V5's status note
/// recorded as its one remaining deviation ("a real dispatch still cannot
/// consume an image or sampler").
class SampledImageDispatchTest : public ::testing::Test {
protected:
  static constexpr uint32_t Extent = 2;
  // (Roadmap H7b-a) Overridable so a subclass exercising a
  // Cube/CubeArray-dimensioned handle can swap in its own shader while
  // reusing every other fixture method (mirrors `getShaderSource`'s own
  // precedent elsewhere in this file, e.g. `IntTexelBufferAddShaderTest`).
  virtual const char *getShaderSource() { return kSampledImageShader; }
  static constexpr VkDeviceSize TexelSize = 16; // R32G32B32A32_SFLOAT
  static constexpr VkDeviceSize ImageSize = Extent * Extent * TexelSize;

  void SetUp() override {
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    createImage();
    createSampler();
    createOutputBuffer();

    VkDescriptorSetLayoutBinding Bindings[3]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    Bindings[1].descriptorCount = 1;
    Bindings[2].binding = 2;
    Bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[2].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 3;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(getShaderSource());
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 3;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }

  void TearDown() override {
    vkDestroyCommandPool(Device, Pool, nullptr);
    vkDestroyDescriptorPool(Device, DescPool, nullptr);
    vkDestroyPipeline(Device, Pipeline, nullptr);
    vkDestroyShaderModule(Device, Module, nullptr);
    vkDestroyPipelineLayout(Device, Layout, nullptr);
    vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    vkDestroySampler(Device, Samp, nullptr);
    vkDestroyImageView(Device, View, nullptr);
    vkDestroyImage(Device, Img, nullptr);
    vkFreeMemory(Device, ImageMemory, nullptr);
    vkDestroyBuffer(Device, Out.Buf, nullptr);
    vkFreeMemory(Device, Out.Memory, nullptr);
    vkDestroyDevice(Device, nullptr);
    vkDestroyInstance(Instance, nullptr);
  }

  virtual void createImage() {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ImageInfo.extent = {Extent, Extent, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 1;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = ImageSize;
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);

    // Each texel carries its own linear index in every channel, so a wrong
    // row/column resolves to an obviously wrong value rather than to a
    // plausible neighbor.
    auto *F = static_cast<float *>(Texels);
    for (uint32_t I = 0; I != Extent * Extent; ++I)
      for (uint32_t C = 0; C != 4; ++C)
        F[I * 4 + C] = static_cast<float>(I * 4 + C);

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }

  void createSampler() {
    VkSamplerCreateInfo SamplerInfo{};
    SamplerInfo.magFilter = VK_FILTER_NEAREST;
    SamplerInfo.minFilter = VK_FILTER_NEAREST;
    SamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    SamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp),
              VK_SUCCESS);
  }

  void createOutputBuffer() {
    VkBufferCreateInfo BufferInfo{};
    BufferInfo.size = 4 * sizeof(float);
    BufferInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    ASSERT_EQ(vkCreateBuffer(Device, &BufferInfo, nullptr, &Out.Buf),
              VK_SUCCESS);
    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = BufferInfo.size;
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &Out.Memory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindBufferMemory(Device, Out.Buf, Out.Memory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, Out.Memory, 0, VK_WHOLE_SIZE, 0, &Out.Data),
              VK_SUCCESS);
  }

  VkResult createPipeline() {
    VkComputePipelineCreateInfo PipelineInfo{};
    PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    PipelineInfo.stage.module = Module;
    PipelineInfo.stage.pName = "main";
    PipelineInfo.layout = Layout;
    return vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                    nullptr, &Pipeline);
  }

  void writeDescriptorSet() {
    VkDescriptorImageInfo ImgInfo{};
    ImgInfo.imageView = View;
    ImgInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo SampInfo{};
    SampInfo.sampler = Samp;
    VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4 * sizeof(float)};

    VkWriteDescriptorSet Writes[3]{};
    Writes[0].dstSet = Set;
    Writes[0].dstBinding = 0;
    Writes[0].descriptorCount = 1;
    Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    Writes[0].pImageInfo = &ImgInfo;
    Writes[1].dstSet = Set;
    Writes[1].dstBinding = 1;
    Writes[1].descriptorCount = 1;
    Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    Writes[1].pImageInfo = &SampInfo;
    Writes[2].dstSet = Set;
    Writes[2].dstBinding = 2;
    Writes[2].descriptorCount = 1;
    Writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Writes[2].pBufferInfo = &OutInfo;
    vkUpdateDescriptorSets(Device, 3, Writes, 0, nullptr);
  }

  VkCommandBuffer allocateCommandBuffer() {
    VkCommandBufferAllocateInfo AllocInfo{};
    AllocInfo.commandPool = Pool;
    AllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    AllocInfo.commandBufferCount = 1;
    VkCommandBuffer CmdBuf = VK_NULL_HANDLE;
    EXPECT_EQ(vkAllocateCommandBuffers(Device, &AllocInfo, &CmdBuf),
              VK_SUCCESS);
    return CmdBuf;
  }

  VkInstance Instance = VK_NULL_HANDLE;
  VkPhysicalDevice Physical = VK_NULL_HANDLE;
  VkDevice Device = VK_NULL_HANDLE;
  VkImage Img = VK_NULL_HANDLE;
  VkDeviceMemory ImageMemory = VK_NULL_HANDLE;
  void *Texels = nullptr;
  VkImageView View = VK_NULL_HANDLE;
  VkSampler Samp = VK_NULL_HANDLE;
  HostBuffer Out;
  VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
  VkPipelineLayout Layout = VK_NULL_HANDLE;
  VkShaderModule Module = VK_NULL_HANDLE;
  VkPipeline Pipeline = VK_NULL_HANDLE;
  VkDescriptorPool DescPool = VK_NULL_HANDLE;
  VkDescriptorSet Set = VK_NULL_HANDLE;
  VkCommandPool Pool = VK_NULL_HANDLE;
};

} // namespace

TEST_F(SampledImageDispatchTest, PipelineWithASamplerIsNoLongerRejected) {
  // V5 rejected any shader whose reflection set `UsesSamplerHeap`; there is
  // now a real image/sampler heap for it to bind against.
  EXPECT_EQ(createPipeline(), VK_SUCCESS);
}

TEST_F(SampledImageDispatchTest, SamplesABoundImageThroughABoundSampler) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // Nearest sampling at uv (0.75, 0.75) of a 2x2 image selects texel
  // (1, 1), i.e. linear index 3, whose channels the fixture filled with
  // 12, 13, 14, 15.
  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 12.0f);
  EXPECT_FLOAT_EQ(Result[1], 13.0f);
  EXPECT_FLOAT_EQ(Result[2], 14.0f);
  EXPECT_FLOAT_EQ(Result[3], 15.0f);
}

TEST_F(SampledImageDispatchTest, UnwrittenImageBindingSamplesAsZero) {
  // Only the sampler and the output buffer are written; the image binding
  // is left unwritten, so its heap slot stays the all-zero descriptor and
  // the sample reads the robust zero result rather than a wild pointer.
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  VkDescriptorImageInfo SampInfo{};
  SampInfo.sampler = Samp;
  VkDescriptorBufferInfo OutInfo{Out.Buf, 0, 4 * sizeof(float)};
  VkWriteDescriptorSet Writes[2]{};
  Writes[0].dstSet = Set;
  Writes[0].dstBinding = 1;
  Writes[0].descriptorCount = 1;
  Writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
  Writes[0].pImageInfo = &SampInfo;
  Writes[1].dstSet = Set;
  Writes[1].dstBinding = 2;
  Writes[1].descriptorCount = 1;
  Writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Writes[1].pBufferInfo = &OutInfo;
  vkUpdateDescriptorSets(Device, 2, Writes, 0, nullptr);

  auto *Sentinel = static_cast<float *>(Out.Data);
  for (uint32_t I = 0; I != 4; ++I)
    Sentinel[I] = -1.0f;

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  for (float Component : Result)
    EXPECT_FLOAT_EQ(Component, 0.0f);
}

TEST_F(SampledImageDispatchTest, RejectsAPipelineLayoutOfTheWrongClass) {
  // The shader samples through (set 0, binding 0), so a layout declaring a
  // storage buffer there cannot satisfy it: the compiler assigned that
  // range an *image* heap slot, which no buffer descriptor can fill.
  VkDescriptorSetLayoutBinding Bindings[3]{};
  Bindings[0].binding = 0;
  Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[0].descriptorCount = 1;
  Bindings[1].binding = 1;
  Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
  Bindings[1].descriptorCount = 1;
  Bindings[2].binding = 2;
  Bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  Bindings[2].descriptorCount = 1;
  VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
  SetLayoutInfo.bindingCount = 3;
  SetLayoutInfo.pBindings = Bindings;
  VkDescriptorSetLayout WrongSetLayout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                        &WrongSetLayout),
            VK_SUCCESS);
  VkPipelineLayoutCreateInfo LayoutInfo{};
  LayoutInfo.setLayoutCount = 1;
  LayoutInfo.pSetLayouts = &WrongSetLayout;
  VkPipelineLayout WrongLayout = VK_NULL_HANDLE;
  ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &WrongLayout),
            VK_SUCCESS);

  VkComputePipelineCreateInfo PipelineInfo{};
  PipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  PipelineInfo.stage.module = Module;
  PipelineInfo.stage.pName = "main";
  PipelineInfo.layout = WrongLayout;
  VkPipeline Rejected = VK_NULL_HANDLE;
  EXPECT_NE(vkCreateComputePipelines(Device, VK_NULL_HANDLE, 1, &PipelineInfo,
                                     nullptr, &Rejected),
            VK_SUCCESS);

  vkDestroyPipelineLayout(Device, WrongLayout, nullptr);
  vkDestroyDescriptorSetLayout(Device, WrongSetLayout, nullptr);
}

namespace {

/// (Roadmap L125(w)) Same shape as `kSampledImageShader`, but samples at
/// `uv = (0.5, 0.5)` -- a value only ever meaningful as an already-texel
/// -space coordinate for a `VkSamplerCreateInfo::unnormalizedCoordinates`
/// sampler over `SampledImageDispatchTest`'s 2x2 image. A sampler that
/// forgets to convert this back to the normalized `[0, 1)` convention
/// every downstream addressing computation assumes would instead treat
/// `0.5` as already-normalized and multiply it by the image width again,
/// selecting texel (1, 1) rather than the correct (0, 0).
const char *kUnnormalizedSampledImageShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @img bind(0, 0) : !spirv.ptr<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
  spirv.GlobalVariable @samp bind(0, 1) : !spirv.ptr<!spirv.sampler, UniformConstant>
  spirv.GlobalVariable @out bind(0, 2) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @img : !spirv.ptr<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
    %image = spirv.Load "UniformConstant" %0 : !spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>
    %1 = spirv.mlir.addressof @samp : !spirv.ptr<!spirv.sampler, UniformConstant>
    %sampler = spirv.Load "UniformConstant" %1 : !spirv.sampler
    %si = spirv.SampledImage %image, %sampler : !spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, !spirv.sampler -> !spirv.sampled_image<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>>
    %uv = spirv.Constant dense<[5.000000e-01, 5.000000e-01]> : vector<2xf32>
    %lod = spirv.Constant 0.000000e+00 : f32
    %texel = spirv.ImageSampleExplicitLod %si, %uv ["Lod"], %lod : !spirv.sampled_image<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>>, vector<2xf32>, f32 -> vector<4xf32>
    %2 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %c2 = spirv.Constant 2 : i32
    %c3 = spirv.Constant 3 : i32
    %r = spirv.CompositeExtract %texel[0 : i32] : vector<4xf32>
    %g = spirv.CompositeExtract %texel[1 : i32] : vector<4xf32>
    %b = spirv.CompositeExtract %texel[2 : i32] : vector<4xf32>
    %a = spirv.CompositeExtract %texel[3 : i32] : vector<4xf32>
    %ac0 = spirv.AccessChain %2[%c0, %c0] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac0, %r : f32
    %ac1 = spirv.AccessChain %2[%c0, %c1] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac1, %g : f32
    %ac2 = spirv.AccessChain %2[%c0, %c2] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac2, %b : f32
    %ac3 = spirv.AccessChain %2[%c0, %c3] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac3, %a : f32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @img, @samp, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

} // namespace

/// (Roadmap L125(w)) The same bound-image/bound-sampler dispatch
/// `SampledImageDispatchTest` exercises, but the sampler sets
/// `unnormalizedCoordinates = VK_TRUE` and the shader samples at texel
/// -space `uv = (0.5, 0.5)` (`kUnnormalizedSampledImageShader`) rather
/// than the base fixture's normalized `(0.75, 0.75)`. Per the Vulkan
/// spec, an unnormalized-coordinate sampler forbids mipmapping and
/// anisotropy (already true of the base fixture's `NEAREST`/
/// `mipmapMode = NEAREST` sampler) and only ever permits
/// `CLAMP_TO_EDGE`/`CLAMP_TO_BORDER` addressing (already true of the
/// base fixture's `CLAMP_TO_EDGE`), so only the new flag itself needs
/// setting here.
class UnnormalizedCoordinatesSampledImageDispatchTest
    : public SampledImageDispatchTest {
protected:
  const char *getShaderSource() override {
    return kUnnormalizedSampledImageShader;
  }

  void createSampler() {
    VkSamplerCreateInfo SamplerInfo{};
    SamplerInfo.magFilter = VK_FILTER_NEAREST;
    SamplerInfo.minFilter = VK_FILTER_NEAREST;
    SamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    SamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    SamplerInfo.unnormalizedCoordinates = VK_TRUE;
    ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp),
              VK_SUCCESS);
  }

  void SetUp() override {
    // Reimplemented rather than calling the base class's own `SetUp`:
    // `SampledImageDispatchTest::SetUp` calls `createSampler`
    // non-virtually through its own body (mirrors
    // `BorderSwizzleSampledImageDispatchTest`'s own identical rationale
    // above), so this override would otherwise never run.
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    createImage();
    createSampler();
    createOutputBuffer();

    VkDescriptorSetLayoutBinding Bindings[3]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    Bindings[1].descriptorCount = 1;
    Bindings[2].binding = 2;
    Bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[2].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 3;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(getShaderSource());
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 3;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
};

TEST_F(UnnormalizedCoordinatesSampledImageDispatchTest,
       TexelSpaceCoordinateSelectsTheCorrectTexelWithoutDoubleScaling) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // With `unnormalizedCoordinates`, texel-space `uv = (0.5, 0.5)` selects
  // `floor(0.5) = 0` on both axes, i.e. texel (0, 0) -- linear index 0,
  // whose channels the fixture filled with 0, 1, 2, 3. Without the fix
  // (treating `0.5` as already-normalized and multiplying by the 2-wide
  // image's extent again), the wrongly-doubled address would instead
  // select texel (1, 1) (12, 13, 14, 15).
  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
  EXPECT_FLOAT_EQ(Result[1], 1.0f);
  EXPECT_FLOAT_EQ(Result[2], 2.0f);
  EXPECT_FLOAT_EQ(Result[3], 3.0f);
}

namespace {

/// (Roadmap L125(d)) Same shape as `kSampledImageShader`, but samples at
/// `uv = (2.0, 2.0)` -- well outside `[0, 1)` on both axes -- so a
/// `ClampToBorder`-addressed sampler resolves to the synthesized border
/// color rather than an in-bounds texel.
const char *kBorderSampledImageShader = R"mlir(
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @img bind(0, 0) : !spirv.ptr<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
  spirv.GlobalVariable @samp bind(0, 1) : !spirv.ptr<!spirv.sampler, UniformConstant>
  spirv.GlobalVariable @out bind(0, 2) : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
  spirv.func @main() -> () "None" {
    %0 = spirv.mlir.addressof @img : !spirv.ptr<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, UniformConstant>
    %image = spirv.Load "UniformConstant" %0 : !spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>
    %1 = spirv.mlir.addressof @samp : !spirv.ptr<!spirv.sampler, UniformConstant>
    %sampler = spirv.Load "UniformConstant" %1 : !spirv.sampler
    %si = spirv.SampledImage %image, %sampler : !spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>, !spirv.sampler -> !spirv.sampled_image<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>>
    %uv = spirv.Constant dense<[2.000000e+00, 2.000000e+00]> : vector<2xf32>
    %lod = spirv.Constant 0.000000e+00 : f32
    %texel = spirv.ImageSampleExplicitLod %si, %uv ["Lod"], %lod : !spirv.sampled_image<!spirv.image<f32, Dim2D, NoDepth, NonArrayed, SingleSampled, NeedSampler, Unknown>>, vector<2xf32>, f32 -> vector<4xf32>
    %2 = spirv.mlir.addressof @out : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>
    %c0 = spirv.Constant 0 : i32
    %c1 = spirv.Constant 1 : i32
    %c2 = spirv.Constant 2 : i32
    %c3 = spirv.Constant 3 : i32
    %r = spirv.CompositeExtract %texel[0 : i32] : vector<4xf32>
    %g = spirv.CompositeExtract %texel[1 : i32] : vector<4xf32>
    %b = spirv.CompositeExtract %texel[2 : i32] : vector<4xf32>
    %a = spirv.CompositeExtract %texel[3 : i32] : vector<4xf32>
    %ac0 = spirv.AccessChain %2[%c0, %c0] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac0, %r : f32
    %ac1 = spirv.AccessChain %2[%c0, %c1] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac1, %g : f32
    %ac2 = spirv.AccessChain %2[%c0, %c2] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac2, %b : f32
    %ac3 = spirv.AccessChain %2[%c0, %c3] : !spirv.ptr<!spirv.struct<(!spirv.rtarray<f32, stride=4> [0]), Block>, StorageBuffer>, i32, i32 -> !spirv.ptr<f32, StorageBuffer>
    spirv.Store "StorageBuffer" %ac3, %a : f32
    spirv.Return
  }
  spirv.EntryPoint "GLCompute" @main, @img, @samp, @out
  spirv.ExecutionMode @main "LocalSize", 1, 1, 1
}
)mlir";

} // namespace

/// (Roadmap L125(d)) The same bound-image/bound-sampler dispatch
/// `SampledImageDispatchTest` exercises, but the image view carries a
/// non-identity component mapping (`VK_COMPONENT_SWIZZLE_ONE` on R) and
/// the sampler addresses `ClampToBorder` with the well-known
/// `VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK` (`{0, 0, 0, 0}`) at an
/// out-of-range `uv`. Per core Vulkan (no `VK_EXT_border_color_swizzle`
/// needed for `TRANSPARENT_BLACK`/`OPAQUE_WHITE` -- see
/// `vktPipelineSamplerBorderSwizzleTests.cpp`'s own gating, upstream
/// VK-GL-CTS), the swizzle must still apply to the synthesized border
/// color: R reads the constant `One`, so the result is `{1, 0, 0, 0}`
/// rather than `{0, 0, 0, 0}`.
class BorderSwizzleSampledImageDispatchTest : public SampledImageDispatchTest {
protected:
  const char *getShaderSource() override {
    return kBorderSampledImageShader;
  }

  void createImage() override {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ImageInfo.extent = {Extent, Extent, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 1;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = ImageSize;
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);
    auto *F = static_cast<float *>(Texels);
    for (uint32_t I = 0; I != Extent * Extent; ++I)
      for (uint32_t C = 0; C != 4; ++C)
        F[I * 4 + C] = static_cast<float>(I * 4 + C);

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ViewInfo.components.r = VK_COMPONENT_SWIZZLE_ONE;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }

  void createSampler() {
    VkSamplerCreateInfo SamplerInfo{};
    SamplerInfo.magFilter = VK_FILTER_NEAREST;
    SamplerInfo.minFilter = VK_FILTER_NEAREST;
    SamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    SamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    SamplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp),
              VK_SUCCESS);
  }

  void SetUp() override {
    // Reimplemented rather than calling the base class's own `SetUp`:
    // `SampledImageDispatchTest::SetUp` calls `createImage`/`createSampler`
    // non-virtually through its own body, so a derived override of either
    // (this fixture overrides both) would otherwise never run.
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    createImage();
    createSampler();
    createOutputBuffer();

    VkDescriptorSetLayoutBinding Bindings[3]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    Bindings[1].descriptorCount = 1;
    Bindings[2].binding = 2;
    Bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[2].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 3;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(getShaderSource());
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 3;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
};

TEST_F(BorderSwizzleSampledImageDispatchTest,
      AppliesImageViewSwizzleToSynthesizedBorderColor) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 1.0f); // R <- constant One (the view's swizzle).
  EXPECT_FLOAT_EQ(Result[1], 0.0f);
  EXPECT_FLOAT_EQ(Result[2], 0.0f);
  EXPECT_FLOAT_EQ(Result[3], 0.0f);
}

namespace {

/// Sets bits `[Start, Start + Len)` of \p Block (bit 0 the LSB of byte 0,
/// matching ASTCDecode.cpp's own convention -- see ASTCDecodeTest.cpp's
/// identical helper) to \p Value's low \p Len bits, used here only to
/// hand-construct one void-extent (solid-fill) ASTC block for
/// `ASTCSampledImageDispatchTest`.
void setASTCBits(uint8_t Block[16], unsigned Start, unsigned Len,
                 uint32_t Value) {
  for (unsigned I = 0; I != Len; ++I) {
    unsigned BitIndex = Start + I;
    unsigned Byte = BitIndex / 8, Bit = BitIndex % 8;
    if ((Value >> I) & 1)
      Block[Byte] |= uint8_t(1u << Bit);
    else
      Block[Byte] &= uint8_t(~(1u << Bit));
  }
}

/// (Roadmap E23) The same scenario `SampledImageDispatchTest` exercises --
/// a dispatch sampling a bound image through a bound sampler -- but with a
/// single-block `VK_FORMAT_ASTC_4x4_UNORM_BLOCK` image in place of an
/// uncompressed one, verifying `materializeImageDescriptor`'s new decode
/// path actually reaches a shader rather than the previous all-zero read.
/// Only `createImage` differs, so this reuses every other fixture method
/// (pipeline/descriptor/command-buffer setup, `kSampledImageShader`) as
/// is.
class ASTCSampledImageDispatchTest : public SampledImageDispatchTest {
protected:
  void createImage() override {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    ImageInfo.extent = {4, 4, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 1;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = 16; // One 4x4 ASTC block, 128 bits.
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);

    // A void-extent (solid-fill) block -- the same bit layout
    // ASTCDecodeTest.cpp's `VoidExtentDecodesToSolidColor` test uses --
    // decodes to R=255, G=0, B=127 (32767 -> 255 scale, truncated), A=255
    // at every one of the block's 16 texels, so the exact (u, v) this
    // fixture's shader samples at does not matter.
    auto *Bytes = static_cast<uint8_t *>(Texels);
    std::memset(Bytes, 0, 16);
    setASTCBits(Bytes, 0, 9, 0x1FC);
    setASTCBits(Bytes, 9, 1, 0); // LDR.
    setASTCBits(Bytes, 10, 2, 0x3);
    setASTCBits(Bytes, 64, 16, 65535);
    setASTCBits(Bytes, 80, 16, 0);
    setASTCBits(Bytes, 96, 16, 32767);
    setASTCBits(Bytes, 112, 16, 65535);

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }
};

} // namespace

TEST_F(ASTCSampledImageDispatchTest,
       SamplesARealDecodedTexelRatherThanAllZero) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 1.0f);
  EXPECT_FLOAT_EQ(Result[1], 0.0f);
  EXPECT_FLOAT_EQ(Result[2], 127.0f / 255.0f);
  EXPECT_FLOAT_EQ(Result[3], 1.0f);
}

namespace {

/// (Roadmap L125(p)) The same scenario as `SecondArrayLayerSampledImageDispatchTest`
/// (a `VK_IMAGE_VIEW_TYPE_2D` view with a nonzero `baseArrayLayer` over a
/// multi-layer image, reusing `kSampledImageShader` as-is since
/// `ImageView::dimension()` reports `Texture2D` regardless of the
/// underlying image's own layer count), but over a two-layer
/// `VK_FORMAT_ASTC_4x4_UNORM_BLOCK` image instead of an uncompressed one:
/// `decodeASTCImageForSampling` used to hardcode array layer 0 only (see
/// this file's `ASTCSampledImageDispatchTest` comment on the original,
/// narrower roadmap E23 scope), rejecting any nonzero base layer or
/// multi-layer range outright the same all-zero way an unsupported
/// dimension already did -- this proves the roadmap L125(p) widening
/// actually decodes and addresses layer 1's own distinct block, not
/// layer 0's or an all-zero read.
class ASTCSecondArrayLayerSampledImageDispatchTest
    : public SampledImageDispatchTest {
protected:
  void createImage() override {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    ImageInfo.extent = {4, 4, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 2;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = 32; // Two 4x4 ASTC blocks, 128 bits each.
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);

    // Layer 0 is the same void-extent (solid-fill) block
    // `ASTCSampledImageDispatchTest` uses (decodes to R=255, G=0, B=127,
    // A=255); layer 1 is a second, distinguishable void-extent block
    // (decodes to R=0, G=255, B=63, A=255) -- a materialized descriptor
    // that (wrongly) kept pointing at layer 0, or read all-zero, is
    // caught the same obviously-wrong way
    // `SecondArrayLayerSampledImageDispatchTest`'s own +100-offset values
    // are.
    auto *Bytes = static_cast<uint8_t *>(Texels);
    std::memset(Bytes, 0, 32);
    setASTCBits(Bytes, 0, 9, 0x1FC);
    setASTCBits(Bytes, 9, 1, 0); // LDR.
    setASTCBits(Bytes, 10, 2, 0x3);
    setASTCBits(Bytes, 64, 16, 65535);
    setASTCBits(Bytes, 80, 16, 0);
    setASTCBits(Bytes, 96, 16, 32767);
    setASTCBits(Bytes, 112, 16, 65535);

    setASTCBits(Bytes + 16, 0, 9, 0x1FC);
    setASTCBits(Bytes + 16, 9, 1, 0); // LDR.
    setASTCBits(Bytes + 16, 10, 2, 0x3);
    setASTCBits(Bytes + 16, 64, 16, 0);
    setASTCBits(Bytes + 16, 80, 16, 65535);
    setASTCBits(Bytes + 16, 96, 16, 16383);
    setASTCBits(Bytes + 16, 112, 16, 65535);

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.baseArrayLayer = 1;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }
};

} // namespace

TEST_F(ASTCSecondArrayLayerSampledImageDispatchTest,
       SamplesTheBoundLayerRatherThanLayerZeroOrAllZero) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // Layer 1's own void-extent block: R=0, G=255, B=63 (16383 -> 255 scale,
  // truncated), A=255 -- distinct from layer 0's R=255, G=0, B=127 (and
  // from an all-zero read).
  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
  EXPECT_FLOAT_EQ(Result[1], 1.0f);
  EXPECT_FLOAT_EQ(Result[2], 63.0f / 255.0f);
  EXPECT_FLOAT_EQ(Result[3], 1.0f);
}

namespace {

/// (Roadmap H8n) The same scenario as `ASTCSampledImageDispatchTest`, but
/// for a single-block `VK_FORMAT_BC1_RGBA_UNORM_BLOCK` image, verifying
/// `materializeImageDescriptor`'s new BC decode branch (`BCSamplingBridge.h`)
/// actually reaches a shader.
class BC1SampledImageDispatchTest : public SampledImageDispatchTest {
protected:
  void createImage() override {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    ImageInfo.extent = {4, 4, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 1;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = 8; // One 4x4 BC1 block, 64 bits.
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);

    // `color0 == color1` (both opaque red in RGB565) forces BC1's own
    // four-color (opaque) mode regardless of the index field, so every
    // texel in the block decodes to opaque red (R=255, G=0, B=0, A=255).
    auto *Bytes = static_cast<uint8_t *>(Texels);
    std::memset(Bytes, 0, 8);
    Bytes[0] = 0x00;
    Bytes[1] = 0xF8;
    Bytes[2] = 0x00;
    Bytes[3] = 0xF8;

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }
};

} // namespace

TEST_F(BC1SampledImageDispatchTest,
       SamplesARealDecodedTexelRatherThanAllZero) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 1.0f);
  EXPECT_FLOAT_EQ(Result[1], 0.0f);
  EXPECT_FLOAT_EQ(Result[2], 0.0f);
  EXPECT_FLOAT_EQ(Result[3], 1.0f);
}

namespace {

/// (Roadmap H8j) The same scenario as `BC1SampledImageDispatchTest`
/// above, but for a single-block `VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK`
/// image, verifying `materializeImageDescriptor`'s new ETC2 decode branch
/// (`ETC2SamplingBridge.h`) actually reaches a shader.
class ETC2RGB8SampledImageDispatchTest : public SampledImageDispatchTest {
protected:
  void createImage() override {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
    ImageInfo.extent = {4, 4, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 1;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = 8; // One 4x4 ETC2 block, 64 bits.
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);

    // Differential mode (diff = 1), flip = 0, base (10, 5, 2), delta
    // (0, 0, 0) (so both subblocks share the same base color), table
    // index 0 for both subblocks, every pixel's raw index set to 1
    // (remaps to modifier-table row 3, "+b" = +8 for table 0) --
    // ETC2DecodeTest.cpp's own `DifferentialMode` test verifies this
    // exact bit layout/modifier-table arithmetic; setting delta to 0
    // here (rather than that test's +1) makes every one of the block's
    // 16 texels the same flat color, so the exact (u, v) this fixture's
    // shader samples at does not matter.
    auto *Bytes = static_cast<uint8_t *>(Texels);
    Bytes[0] = 0x50;
    Bytes[1] = 0x28;
    Bytes[2] = 0x10;
    Bytes[3] = 0x02;
    Bytes[4] = 0x00;
    Bytes[5] = 0x00;
    Bytes[6] = 0xFF;
    Bytes[7] = 0xFF;

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }
};

} // namespace

TEST_F(ETC2RGB8SampledImageDispatchTest,
       SamplesARealDecodedTexelRatherThanAllZero) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // extend5to8(10)=82, extend5to8(5)=41, extend5to8(2)=16, each +8 (see
  // ETC2DecodeTest.cpp's own `DifferentialMode` test for the identical
  // arithmetic): R=90, G=49, B=24, A=255 (ETC2_RGB8 has no alpha, always
  // opaque).
  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 90.0f / 255.0f);
  EXPECT_FLOAT_EQ(Result[1], 49.0f / 255.0f);
  EXPECT_FLOAT_EQ(Result[2], 24.0f / 255.0f);
  EXPECT_FLOAT_EQ(Result[3], 1.0f);
}

/// (Roadmap L125(w)) The same `ETC2_RGB8_UNORM` block
/// `ETC2RGB8SampledImageDispatchTest` decodes, but sampled at an
/// out-of-range `uv` (`kBorderSampledImageShader`'s `(2.0, 2.0)`) with a
/// `ClampToBorder`-addressed sampler and
/// `VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK`. `ETC2_RGB8` has no alpha
/// channel, so the synthesized border color's alpha must read back as
/// the forced `1.0`, not the border color's own raw `0.0` -- before this
/// fix, `femeRTImageFormatComponentMask` had no case for any BC/ETC2/EAC
/// format (having always been keyed on the pre-decode-bridge `Format`,
/// which is never reached at border-color-fallback time -- see
/// `FemeImageDescriptor::BorderComponentMask`'s own RuntimeABI.h
/// comment), so it fell through to its `0xf` (`all 4 channels raw`)
/// default and this read back as `0.0`.
class ETC2RGB8BorderColorSampledImageDispatchTest
    : public ETC2RGB8SampledImageDispatchTest {
protected:
  const char *getShaderSource() override {
    return kBorderSampledImageShader;
  }

  void createSampler() {
    VkSamplerCreateInfo SamplerInfo{};
    SamplerInfo.magFilter = VK_FILTER_NEAREST;
    SamplerInfo.minFilter = VK_FILTER_NEAREST;
    SamplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    SamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    SamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    SamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    SamplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    ASSERT_EQ(vkCreateSampler(Device, &SamplerInfo, nullptr, &Samp),
              VK_SUCCESS);
  }

  void SetUp() override {
    // Reimplemented rather than calling the base class's own `SetUp`:
    // `SampledImageDispatchTest::SetUp` calls `createSampler`
    // non-virtually through its own body (mirrors
    // `BorderSwizzleSampledImageDispatchTest`'s own identical rationale
    // above), so this override would otherwise never run.
    VkInstanceCreateInfo InstInfo{};
    ASSERT_EQ(vkCreateInstance(&InstInfo, nullptr, &Instance), VK_SUCCESS);
    uint32_t Count = 1;
    ASSERT_EQ(vkEnumeratePhysicalDevices(Instance, &Count, &Physical),
              VK_SUCCESS);
    VkDeviceCreateInfo DevInfo{};
    ASSERT_EQ(vkCreateDevice(Physical, &DevInfo, nullptr, &Device), VK_SUCCESS);

    createImage();
    createSampler();
    createOutputBuffer();

    VkDescriptorSetLayoutBinding Bindings[3]{};
    Bindings[0].binding = 0;
    Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    Bindings[0].descriptorCount = 1;
    Bindings[1].binding = 1;
    Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    Bindings[1].descriptorCount = 1;
    Bindings[2].binding = 2;
    Bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    Bindings[2].descriptorCount = 1;
    VkDescriptorSetLayoutCreateInfo SetLayoutInfo{};
    SetLayoutInfo.bindingCount = 3;
    SetLayoutInfo.pBindings = Bindings;
    ASSERT_EQ(vkCreateDescriptorSetLayout(Device, &SetLayoutInfo, nullptr,
                                          &SetLayout),
              VK_SUCCESS);

    VkPipelineLayoutCreateInfo LayoutInfo{};
    LayoutInfo.setLayoutCount = 1;
    LayoutInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &Layout),
              VK_SUCCESS);

    std::vector<uint32_t> Words = assembleSPIRV(getShaderSource());
    ASSERT_FALSE(Words.empty());
    VkShaderModuleCreateInfo ShaderInfo{};
    ShaderInfo.codeSize = Words.size() * sizeof(uint32_t);
    ShaderInfo.pCode = Words.data();
    ASSERT_EQ(vkCreateShaderModule(Device, &ShaderInfo, nullptr, &Module),
              VK_SUCCESS);

    VkDescriptorPoolSize PoolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo PoolInfo{};
    PoolInfo.maxSets = 1;
    PoolInfo.poolSizeCount = 3;
    PoolInfo.pPoolSizes = PoolSizes;
    ASSERT_EQ(vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &DescPool),
              VK_SUCCESS);

    VkDescriptorSetAllocateInfo DSAllocInfo{};
    DSAllocInfo.descriptorPool = DescPool;
    DSAllocInfo.descriptorSetCount = 1;
    DSAllocInfo.pSetLayouts = &SetLayout;
    ASSERT_EQ(vkAllocateDescriptorSets(Device, &DSAllocInfo, &Set), VK_SUCCESS);

    VkCommandPoolCreateInfo CmdPoolInfo{};
    CmdPoolInfo.queueFamilyIndex = 0;
    ASSERT_EQ(vkCreateCommandPool(Device, &CmdPoolInfo, nullptr, &Pool),
              VK_SUCCESS);
  }
};

TEST_F(ETC2RGB8BorderColorSampledImageDispatchTest,
       ForcesAlphaToOneRatherThanTheRawTransparentBlackZero) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
  EXPECT_FLOAT_EQ(Result[1], 0.0f);
  EXPECT_FLOAT_EQ(Result[2], 0.0f);
  EXPECT_FLOAT_EQ(Result[3], 1.0f);
}

namespace {

/// (Roadmap H7b) The same scenario `SampledImageDispatchTest` exercises,
/// but over a two-layer image whose bound view selects layer 1 via a
/// nonzero `baseArrayLayer` -- `materializeImageDescriptor` used to
/// reject any such view outright (see this file's header comment on
/// `MaterializedBoundResources::ArrayLayerAdjustedMipLayoutStorage`),
/// reading as all-zero rather than layer 1's own texels. The bound
/// `VkImageView` stays `VK_IMAGE_VIEW_TYPE_2D` -- `ImageView::dimension()`
/// reports `Texture2D` for it regardless of the image's own layer count
/// or the view's base layer -- so this reuses `kSampledImageShader`
/// as-is: a real `Dim2D`, non-arrayed SPIR-V handle is exactly what
/// `SPIRVResourceLowering.cpp`'s handle classification already supports,
/// letting this exercise the widened descriptor addressing end-to-end
/// through a real dispatch (unlike an actual `TextureCubeArray`-typed
/// shader binding, which SPIR-V/DXIL resource lowering does not yet
/// classify -- tracked separately as roadmap H7b-a).
class SecondArrayLayerSampledImageDispatchTest
    : public SampledImageDispatchTest {
protected:
  void createImage() override {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ImageInfo.extent = {Extent, Extent, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = 2;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = ImageSize * 2;
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);

    // Layer 0 carries the same "own linear index" values the base fixture
    // uses; layer 1 carries a distinguishable +100 offset of them, so a
    // materialized descriptor that (wrongly) kept pointing at layer 0, or
    // read all-zero, is caught the same obviously-wrong way the base
    // fixture's own comment describes.
    auto *F = static_cast<float *>(Texels);
    for (uint32_t Layer = 0; Layer != 2; ++Layer)
      for (uint32_t I = 0; I != Extent * Extent; ++I)
        for (uint32_t C = 0; C != 4; ++C)
          F[Layer * Extent * Extent * 4 + I * 4 + C] =
              static_cast<float>(Layer * 100 + I * 4 + C);

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.baseArrayLayer = 1;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = 1;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }
};

} // namespace

TEST_F(SecondArrayLayerSampledImageDispatchTest,
       SamplesTheBoundLayerRatherThanLayerZeroOrAllZero) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // UV (0.75, 0.75) with NEAREST filtering lands on texel (1, 1), i.e.
  // linear index 3, of whichever layer is actually bound.
  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 112.0f);
  EXPECT_FLOAT_EQ(Result[1], 113.0f);
  EXPECT_FLOAT_EQ(Result[2], 114.0f);
  EXPECT_FLOAT_EQ(Result[3], 115.0f);
}

namespace {

/// (Roadmap H7b-a) The scenario H7b-a's own gap description called out by
/// name: a real `TextureCubeArray`-typed shader binding, which
/// `SPIRVResourceLowering.cpp`'s handle classification rejected outright
/// before this roadmap row (unlike `SecondArrayLayerSampledImageDispatchTest`'s
/// `Dim2D`, non-arrayed handle over a multi-layer image, which only needed
/// H7b's descriptor-materialization widening). Two cube elements (12
/// physical array layers) are created; `kCubeArraySampledImageShader`
/// samples along the `+Z` direction (face index 4, per
/// `femeRTSelectCubeFace`'s own face-order comment) at cube-array element
/// 1, landing on physical layer `1 * 6 + 4 == 10`.
class CubeArraySampledImageDispatchTest : public SampledImageDispatchTest {
protected:
  static constexpr uint32_t CubeElements = 2;
  static constexpr uint32_t FacesPerCube = 6;
  static constexpr uint32_t PhysicalLayers = CubeElements * FacesPerCube;

  const char *getShaderSource() override {
    return kCubeArraySampledImageShader;
  }

  void createImage() override {
    VkImageCreateInfo ImageInfo{};
    ImageInfo.imageType = VK_IMAGE_TYPE_2D;
    ImageInfo.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ImageInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ImageInfo.extent = {Extent, Extent, 1};
    ImageInfo.mipLevels = 1;
    ImageInfo.arrayLayers = PhysicalLayers;
    ImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_EQ(vkCreateImage(Device, &ImageInfo, nullptr, &Img), VK_SUCCESS);

    VkMemoryAllocateInfo AllocInfo{};
    AllocInfo.allocationSize = ImageSize * PhysicalLayers;
    AllocInfo.memoryTypeIndex = 0;
    ASSERT_EQ(vkAllocateMemory(Device, &AllocInfo, nullptr, &ImageMemory),
              VK_SUCCESS);
    ASSERT_EQ(vkBindImageMemory(Device, Img, ImageMemory, 0), VK_SUCCESS);
    ASSERT_EQ(vkMapMemory(Device, ImageMemory, 0, VK_WHOLE_SIZE, 0, &Texels),
              VK_SUCCESS);

    // Every physical layer carries a distinguishable `Layer * 100 +
    // own-linear-index` value, exactly like
    // `SecondArrayLayerSampledImageDispatchTest`'s own fixture -- a wrong
    // face/cube-element selection lands on a different, obviously-wrong
    // layer's own values rather than a plausible neighbor.
    auto *F = static_cast<float *>(Texels);
    for (uint32_t Layer = 0; Layer != PhysicalLayers; ++Layer)
      for (uint32_t I = 0; I != Extent * Extent; ++I)
        for (uint32_t C = 0; C != 4; ++C)
          F[Layer * Extent * Extent * 4 + I * 4 + C] =
              static_cast<float>(Layer * 100 + I * 4 + C);

    VkImageViewCreateInfo ViewInfo{};
    ViewInfo.image = Img;
    ViewInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    ViewInfo.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    ViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ViewInfo.subresourceRange.levelCount = 1;
    ViewInfo.subresourceRange.layerCount = PhysicalLayers;
    ASSERT_EQ(vkCreateImageView(Device, &ViewInfo, nullptr, &View), VK_SUCCESS);
  }
};

} // namespace

TEST_F(CubeArraySampledImageDispatchTest,
       SamplesTheSelectedFaceAndCubeArrayElement) {
  ASSERT_EQ(createPipeline(), VK_SUCCESS);
  writeDescriptorSet();

  VkCommandBuffer CmdBuf = allocateCommandBuffer();
  VkCommandBufferBeginInfo BeginInfo{};
  vkBeginCommandBuffer(CmdBuf, &BeginInfo);
  vkCmdBindPipeline(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline);
  vkCmdBindDescriptorSets(CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, Layout, 0, 1,
                          &Set, 0, nullptr);
  vkCmdDispatch(CmdBuf, 1, 1, 1);
  vkEndCommandBuffer(CmdBuf);

  auto *Recorded = fromHandle<CommandBuffer>(CmdBuf);
  ASSERT_THAT_ERROR(executeCommandBuffer(*Recorded), llvm::Succeeded());

  // Direction (0, 0, 1) resolves to face 4 (+Z) at UV (0.5, 0.5), which
  // NEAREST-samples texel (1, 1) (linear index 3) of whichever physical
  // layer the (face, cube-array-element) pair actually selects. Cube
  // element 1's own +Z face is physical layer `1 * 6 + 4 == 10`, so the
  // expected values are `10 * 100 + {12, 13, 14, 15}`.
  float Result[4] = {};
  std::memcpy(Result, Out.Data, sizeof(Result));
  EXPECT_FLOAT_EQ(Result[0], 1012.0f);
  EXPECT_FLOAT_EQ(Result[1], 1013.0f);
  EXPECT_FLOAT_EQ(Result[2], 1014.0f);
  EXPECT_FLOAT_EQ(Result[3], 1015.0f);
}
