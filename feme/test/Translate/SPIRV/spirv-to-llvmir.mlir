// RUN: feme-translate --no-implicit-module --spirv-to-llvmir %s | FileCheck %s

// Runs feme::SPIRVToLLVMTranslator (via feme-translate's `--spirv-to-llvmir`,
// see feme/docs/Design.md's "Testing Tools" section) on a minimal hand-written
// `spirv` dialect module, and checks that the resulting LLVM IR is targeted at
// the SPIR-V environment the module was compiled for, and defines the original
// entry point as a real (non-declaration) function.

spirv.module Logical GLSL450 requires #spirv.vce<v1.0, [Shader], []> {
  spirv.func @foo() -> () "Inline" {
    spirv.Return
  }
  spirv.EntryPoint "Vertex" @foo
}

// CHECK: target datalayout = "e-p:32:32-ve-i64:64-n8:16:32:64-G10"
// CHECK: target triple = "spirv-unknown-vulkan-vertex"
// CHECK: define void @foo()
// CHECK-NEXT: ret void
// CHECK-NEXT: }
