; RUN: feme-opt --llvm -passes=feme-cpu-lower-resources -S %s | FileCheck %s

; Covers feme::cpu::ResourceLoweringPass's stripping of
; `llvm.dx.resource.nonuniformindex`, the marker upstream uses to spell a
; non-uniform descriptor-heap index (see "Lowering" in
; feme/docs/FeMeCPUDesign.md). It is a GPU codegen hint only: the CPU target
; evaluates every lane's index independently regardless, so the marker is
; replaced by its own operand and the wrapped index is lowered exactly as an
; unwrapped one is.

target datalayout = "e-m:e-p:32:32-i1:32-i8:8-i16:16-i32:32-i64:64-f16:16-f32:32-f64:64-n8:16:32:64"
target triple = "dxil-pc-shadermodel6.6-compute"

; CHECK-NOT: llvm.dx.resource.nonuniformindex

; CHECK-LABEL: define void @nonuniform_heap_index(
; CHECK-SAME: i32 %idx,
; CHECK: call i32 @feme.cpu.resource.load.raw.i32(
; CHECK-SAME: ptr %resource_heap, i32 %resource_heap_count, i32 %idx,
define void @nonuniform_heap_index(i32 %idx, i32 %byte_offset) {
  %nu = call i32 @llvm.dx.resource.nonuniformindex(i32 %idx)
  %h = call target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 %nu)
  %loaded = call {i32, i1}
      @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %byte_offset, i32 poison)
  %val = extractvalue {i32, i1} %loaded, 0
  ret void
}

; An implicit-derivative `Sample` leaves no dead handle behind: one with a
; non-uniform index would reach `feme-cpu-simdize` as a divergent call.
; CHECK-LABEL: define <4 x float> @nonuniform_implicit_sample(
; CHECK-NOT: handlefromheap
; CHECK: call <4 x float> @feme.cpu.image.sample.2d.v4f32(
; CHECK-SAME: i32 %idx, i32 %idx,
; CHECK-NOT: handlefromheap
; CHECK: ret <4 x float>
define <4 x float> @nonuniform_implicit_sample(<2 x float> %uv, i32 %idx) #0 {
  %nu = call i32 @llvm.dx.resource.nonuniformindex(i32 %idx)
  %t = call target("dx.Texture", <4 x float>, 0, 0, 1, 2)
      @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_2t(i32 %nu)
  %s = call target("dx.Sampler", 0)
      @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 %nu)
  %r = call <4 x float>
      @llvm.dx.resource.sample.v4f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_0t.v2f32.v2i32(
          target("dx.Texture", <4 x float>, 0, 0, 1, 2) %t,
          target("dx.Sampler", 0) %s, <2 x float> %uv,
          <2 x i32> zeroinitializer)
  ret <4 x float> %r
}

declare i32 @llvm.dx.resource.nonuniformindex(i32)
declare target("dx.Texture", <4 x float>, 0, 0, 1, 2)
    @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_2t(i32)
declare target("dx.Sampler", 0)
    @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
declare <4 x float>
    @llvm.dx.resource.sample.v4f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_0t.v2f32.v2i32(
        target("dx.Texture", <4 x float>, 0, 0, 1, 2), target("dx.Sampler", 0),
        <2 x float>, <2 x i32>)
declare target("dx.RawBuffer", i8, 1, 0)
    @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
declare {i32, i1}
    @llvm.dx.resource.load.rawbuffer.i32.tdx.RawBuffer_i8_1_0t(
        target("dx.RawBuffer", i8, 1, 0), i32, i32)

attributes #0 = { "feme.shader.stage"="fragment" }
