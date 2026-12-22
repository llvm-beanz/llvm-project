; RUN: feme-opt --llvm -passes=feme-cpu-linearize -feme-cpu-wave-size=4 -S %s | FileCheck %s

; Linearize guards a divide that may run on inactive lanes by selecting a
; divisor of 1 for them: `select(live, d, 1)`. That makes the divisor depend
; on the (divergent) live mask. A cooperative matrix (a >16-element vector;
; SPIR-V vectors stop at 16) must stay wave-uniform, so its divisor is instead
; made safe element-wise and independently of the mask: 1 wherever the divide
; would trap (d == 0, or INT_MIN / -1 for signed divides).

; CHECK-LABEL: define void @main(
; CHECK: %[[Z:.*]] = icmp eq <256 x i32> %d, zeroinitializer
; CHECK-NEXT: %[[MIN:.*]] = icmp eq <256 x i32> %n, splat (i32 -2147483648)
; CHECK-NEXT: %[[M1:.*]] = icmp eq <256 x i32> %d, splat (i32 -1)
; CHECK-NEXT: %[[OVF:.*]] = and <256 x i1> %[[M1]], %[[MIN]]
; CHECK-NEXT: %[[BAD:.*]] = or <256 x i1> %[[Z]], %[[OVF]]
; CHECK-NEXT: %divisor.safe = select <256 x i1> %[[BAD]], <256 x i32> splat (i32 1), <256 x i32> %d
; CHECK-NEXT: %q = sdiv <256 x i32> %n, %divisor.safe
; CHECK: %[[UZ:.*]] = icmp eq <256 x i32> %d, zeroinitializer
; CHECK-NEXT: %divisor.safe{{[0-9]*}} = select <256 x i1> %[[UZ]], <256 x i32> splat (i32 1), <256 x i32> %d
; CHECK-NEXT: %r = urem <256 x i32> %n, %divisor.safe
; CHECK: %divisor.active = select i1 %live.t, <4 x i32> %d4, <4 x i32> splat (i32 1)
; CHECK-NEXT: %q4 = sdiv <4 x i32> %n4, %divisor.active

; A divisor that can never trap needs no guard, which keeps a uniform
; quotient (a cooperative matrix's per-invocation length N / SubgroupSize, or
; a row index) uniform. A signed -1 divisor can still overflow.
; CHECK: %w = call i32 @llvm.spv.subgroup.size()
; CHECK-NEXT: %len = udiv i32 256, %w
; CHECK-NEXT: %row = udiv i32 %tid, 16
; CHECK-NEXT: %neg = sdiv <4 x i32> %n4, splat (i32 2)
; CHECK-NEXT: %[[DA:.*]] = select i1 %live.t, i32 -1, i32 1
; CHECK-NEXT: %ovf = sdiv i32 %tid, %[[DA]]
define void @main(<256 x i32> %n, <256 x i32> %d, <4 x i32> %n4, <4 x i32> %d4) #0 {
entry:
  %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
  %c = icmp ult i32 %tid, 2
  br i1 %c, label %t, label %end
t:
  %q = sdiv <256 x i32> %n, %d
  %r = urem <256 x i32> %n, %d
  %q4 = sdiv <4 x i32> %n4, %d4
  %w = call i32 @llvm.spv.subgroup.size()
  %len = udiv i32 256, %w
  %row = udiv i32 %tid, 16
  %neg = sdiv <4 x i32> %n4, splat (i32 2)
  %ovf = sdiv i32 %tid, -1
  store volatile i32 %len, ptr addrspace(3) @out1
  store volatile i32 %row, ptr addrspace(3) @out1
  store volatile <4 x i32> %neg, ptr addrspace(3) @out4
  store volatile i32 %ovf, ptr addrspace(3) @out1
  store volatile <256 x i32> %q, ptr addrspace(3) @out
  store volatile <256 x i32> %r, ptr addrspace(3) @out
  store volatile <4 x i32> %q4, ptr addrspace(3) @out4
  br label %end
end:
  ret void
}
@out = internal addrspace(3) global <256 x i32> undef
@out4 = internal addrspace(3) global <4 x i32> undef
@out1 = internal addrspace(3) global i32 undef
declare i32 @llvm.dx.thread.id.in.group(i32)
declare i32 @llvm.spv.subgroup.size()
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }