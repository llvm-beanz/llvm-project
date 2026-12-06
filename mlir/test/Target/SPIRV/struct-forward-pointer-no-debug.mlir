// REQUIRES: spirv-tools
// RUN: split-file %s %t
// RUN: spirv-as --target-env spv1.5 --preserve-numeric-ids %t/input.spvasm -o %t/input.spv
// RUN: spirv-val --target-env vulkan1.2 %t/input.spv
// RUN: mlir-translate --deserialize-spirv %t/input.spv | FileCheck %s
// RUN: mlir-translate --deserialize-spirv %t/input.spv | mlir-translate --no-implicit-module --serialize-spirv -o %t/roundtrip.spv
// RUN: spirv-val --target-env vulkan1.2 %t/roundtrip.spv

// The unnamed recursive struct and its unnamed containing block both
// reference a forward pointer. The synthetic name must not alias OpName.
// CHECK: !spirv.struct<spirv_struct_5_1, (!spirv.ptr<!spirv.struct<spirv_struct_6, (i32 [0], !spirv.ptr<!spirv.struct<spirv_struct_6>, PhysicalStorageBuffer> [8]), Block>, PhysicalStorageBuffer> [0]), Block>
// CHECK: !spirv.struct<spirv_struct_5, (i32 [0]), Block>

//--- input.spvasm
OpCapability Shader
OpCapability PhysicalStorageBufferAddresses
OpExtension "SPV_KHR_physical_storage_buffer"
OpMemoryModel PhysicalStorageBuffer64 GLSL450
OpEntryPoint GLCompute %main "main" %global %named
OpExecutionMode %main LocalSize 1 1 1
OpName %7 "spirv_struct_5"
OpDecorate %5 Block
OpMemberDecorate %5 0 Offset 0
OpDecorate %6 Block
OpMemberDecorate %6 0 Offset 0
OpMemberDecorate %6 1 Offset 8
OpDecorate %named DescriptorSet 0
OpDecorate %named Binding 0
OpDecorate %7 Block
OpMemberDecorate %7 0 Offset 0
%void = OpTypeVoid
%uint = OpTypeInt 32 0
%function = OpTypeFunction %void
OpTypeForwardPointer %4 PhysicalStorageBuffer
%5 = OpTypeStruct %4
%6 = OpTypeStruct %uint %4
%4 = OpTypePointer PhysicalStorageBuffer %6
%7 = OpTypeStruct %uint
%push = OpTypePointer PushConstant %5
%uniform = OpTypePointer Uniform %7
%global = OpVariable %push PushConstant
%named = OpVariable %uniform Uniform
%main = OpFunction %void None %function
%entry = OpLabel
OpReturn
OpFunctionEnd
