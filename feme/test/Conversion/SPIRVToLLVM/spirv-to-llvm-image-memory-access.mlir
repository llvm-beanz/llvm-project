// RUN: feme-opt --mlir-very-unsafe-disable-verifier-on-parsing --feme-convert-spirv-to-llvm --split-input-file %s | FileCheck %s

// Upstream image-operand verification does not support the memory-model bits.
// The conversion must preserve visibility/availability fences and must not
// mistake the scope operand for a multisample index.

// CHECK-LABEL: llvm.func @image_availability
// CHECK: llvm.fence seq_cst
// CHECK: llvm.load
// CHECK: llvm.store
// CHECK-NEXT: llvm.fence seq_cst
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @image bind(0, 1) : !spirv.ptr<!spirv.image<i32, Dim2D, NoDepth, NonArrayed, SingleSampled, NoSampler, R32ui>, UniformConstant>
  spirv.func @image_availability(%coord : vector<2xi32>, %scope : i32) -> () "None" {
    %ptr = spirv.mlir.addressof @image : !spirv.ptr<!spirv.image<i32, Dim2D, NoDepth, NonArrayed, SingleSampled, NoSampler, R32ui>, UniformConstant>
    %image = spirv.Load "UniformConstant" %ptr : !spirv.image<i32, Dim2D, NoDepth, NonArrayed, SingleSampled, NoSampler, R32ui>
    %texel = "spirv.ImageRead"(%image, %coord, %scope) <{image_operands = #spirv.image_operands<MakeTexelVisible|NonPrivateTexel>}> : (!spirv.image<i32, Dim2D, NoDepth, NonArrayed, SingleSampled, NoSampler, R32ui>, vector<2xi32>, i32) -> vector<4xi32>
    "spirv.ImageWrite"(%image, %coord, %texel, %scope) <{image_operands = #spirv.image_operands<MakeTexelAvailable|NonPrivateTexel>}> : (!spirv.image<i32, Dim2D, NoDepth, NonArrayed, SingleSampled, NoSampler, R32ui>, vector<2xi32>, vector<4xi32>, i32) -> ()
    spirv.Return
  }
}

// -----

// CHECK-LABEL: llvm.func @image_multisample_visibility
// CHECK: llvm.fence seq_cst
// CHECK: %[[COORD:.*]] = llvm.insertelement %arg1, %{{.*}}[%{{.*}} : i64] : vector<3xi32>
// CHECK: llvm.call_intrinsic "llvm.spv.resource.getpointer"(%{{.*}}, %[[COORD]])
// CHECK: llvm.load
spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.GlobalVariable @image bind(0, 1) : !spirv.ptr<!spirv.image<i32, Dim2D, NoDepth, NonArrayed, MultiSampled, NoSampler, R32ui>, UniformConstant>
  spirv.func @image_multisample_visibility(%coord : vector<2xi32>, %sample : i32, %scope : i32) -> vector<4xi32> "None" {
    %ptr = spirv.mlir.addressof @image : !spirv.ptr<!spirv.image<i32, Dim2D, NoDepth, NonArrayed, MultiSampled, NoSampler, R32ui>, UniformConstant>
    %image = spirv.Load "UniformConstant" %ptr : !spirv.image<i32, Dim2D, NoDepth, NonArrayed, MultiSampled, NoSampler, R32ui>
    %texel = "spirv.ImageRead"(%image, %coord, %sample, %scope) <{image_operands = #spirv.image_operands<Sample|MakeTexelVisible|NonPrivateTexel>}> : (!spirv.image<i32, Dim2D, NoDepth, NonArrayed, MultiSampled, NoSampler, R32ui>, vector<2xi32>, i32, i32) -> vector<4xi32>
    spirv.ReturnValue %texel : vector<4xi32>
  }
}
