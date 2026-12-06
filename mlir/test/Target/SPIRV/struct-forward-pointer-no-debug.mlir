// REQUIRES: spirv-tools
// RUN: split-file %s %t
// RUN: spirv-as --target-env spv1.5 --preserve-numeric-ids %t/input.spvasm -o %t/input.spv
// RUN: spirv-val --target-env vulkan1.2 %t/input.spv
// RUN: mlir-translate --deserialize-spirv %t/input.spv | FileCheck %s
// RUN: mlir-translate --deserialize-spirv %t/input.spv | mlir-translate --no-implicit-module --serialize-spirv -o %t/roundtrip.spv
// RUN: spirv-val --target-env vulkan1.2 %t/roundtrip.spv

// An array and a pointer type reference the forward pointer before its
// definition. Its recursive pointee's synthetic name must not alias OpName.
// CHECK: !spirv.array<2 x !spirv.ptr<!spirv.struct<spirv_struct_6_1, (i32 [0], !spirv.ptr<!spirv.struct<spirv_struct_6_1>, PhysicalStorageBuffer> [8]), Block>, PhysicalStorageBuffer>, stride=8>
// CHECK: !spirv.struct<spirv_struct_6, (i32 [0]), Block>

//--- input.spvasm
OpCapability Shader
OpCapability PhysicalStorageBufferAddresses
OpExtension "SPV_KHR_physical_storage_buffer"
OpMemoryModel PhysicalStorageBuffer64 GLSL450
OpEntryPoint GLCompute %main "main" %global %named
OpExecutionMode %main LocalSize 1 1 1
OpName %7 "spirv_struct_6"
OpDecorate %5 Block
OpMemberDecorate %5 0 Offset 0
OpDecorate %6 Block
OpMemberDecorate %6 0 Offset 0
OpMemberDecorate %6 1 Offset 8
OpDecorate %named DescriptorSet 0
OpDecorate %named Binding 0
OpDecorate %7 Block
OpMemberDecorate %7 0 Offset 0
OpDecorate %8 ArrayStride 8
%void = OpTypeVoid
%uint = OpTypeInt 32 0
%function = OpTypeFunction %void
%two = OpConstant %uint 2
OpTypeForwardPointer %4 PhysicalStorageBuffer
%8 = OpTypeArray %4 %two
%pointer_to_pointer = OpTypePointer PushConstant %4
%5 = OpTypeStruct %8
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
