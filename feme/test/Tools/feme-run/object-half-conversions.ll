; RUN: split-file %s %t
; RUN: llvm-as %t/shader.ll -o %t/shader.bc
; RUN: feme --target=%feme_host_triple --wave-size=4 %t/shader.bc -o %t/shader.o
; RUN: feme-run --object --repeat=2 --heap=%t/heap.yaml %t/shader.o | FileCheck %s
;
; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
;
; Generic x64 objects require compiler runtime helpers for half conversions.
; Check their ABI, signed zeros, subnormals, ties, infinities, NaN and overflow,
; including a partial wave and untouched output guards.
; CHECK-COUNT-2: heap[1]: 0 2147483648 864026624 0 1065353216 1065369600 2139095040 4286578688 2143289344 1199562752 2139095040 123456789 987654321{{$}}
; CHECK-NOT: heap[1]:

;--- shader.ll
define void @main() #0 {
  %input = call target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32 0)
  %output = call target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32 1)
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %offset = mul i32 %tid, 4
  %loaded = call {i32, i1} @llvm.dx.resource.load.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0) %input, i32 %offset, i32 poison)
  %bits = extractvalue {i32, i1} %loaded, 0
  %value = bitcast i32 %bits to float
  %narrow = fptrunc float %value to half
  %wide = fpext half %narrow to float
  %result = bitcast float %wide to i32
  call void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0) %output, i32 %offset, i32 poison,
      i32 %result)
  ret void
}
declare target("dx.RawBuffer", i8, 1, 0)
    @llvm.dx.resource.handlefromheap(i32)
declare i32 @llvm.dx.thread.id(i32)
declare {i32, i1} @llvm.dx.resource.load.rawbuffer.i32(
    target("dx.RawBuffer", i8, 1, 0), i32, i32)
declare void @llvm.dx.resource.store.rawbuffer.i32(
    target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="11,1,1" }

;--- heap.yaml
resource-heap:
  - index: 0
    size: 44
    data: [0, 2147483648, 864026624, 855638016, 1065357312, 1065365504, 2139095040, 4286578688, 2143289344, 1199562752, 1199566848]
  - index: 1
    size: 52
    data: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 123456789, 987654321]
