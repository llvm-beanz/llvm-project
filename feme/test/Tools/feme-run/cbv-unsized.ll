; RUN: split-file %s %t
; RUN: feme-run --wave-size=4 --heap=%t/heap.yaml %t/shader.ll | FileCheck %s
; RUN: feme-run --reference --heap=%t/heap.yaml %t/shader.ll | FileCheck %s
;
; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
;
; An unsized (`[0 x i8]`) CBV, as DXBC-converted shaders declare dynamically
; indexed constant buffers, reads rows up to the bound view's extent; rows
; past the 32-byte view read zero.
; CHECK: heap[0]: 1 5 0{{$}}
; CHECK-NOT: heap[

;--- shader.ll
define void @main() #0 {
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %cb = call target("dx.CBuffer", [0 x i8]) @llvm.dx.resource.handlefrombinding.cb(i32 0, i32 0, i32 1, i32 0, ptr null)
  %row = call {i32,i32,i32,i32} @llvm.dx.resource.load.cbufferrow.4.i32(target("dx.CBuffer", [0 x i8]) %cb, i32 %tid)
  %x = extractvalue {i32,i32,i32,i32} %row, 0
  %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap(i32 0)
  %off = mul i32 %tid, 4
  call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %off, i32 poison, i32 %x)
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare target("dx.CBuffer", [0 x i8]) @llvm.dx.resource.handlefrombinding.cb(i32,i32,i32,i32,ptr)
declare {i32,i32,i32,i32} @llvm.dx.resource.load.cbufferrow.4.i32(target("dx.CBuffer", [0 x i8]),i32)
declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap(i32)
declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0),i32,i32,i32)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="3,1,1" }

;--- heap.yaml
bindings:
  - space: 0
    register: 0
    register-class: cbv
    entries:
      - index: 0
        size: 32
        data: [1, 2, 3, 4, 5, 6, 7, 8]
resource-heap:
  - index: 0
    size: 12
    data: [0, 0, 0]
