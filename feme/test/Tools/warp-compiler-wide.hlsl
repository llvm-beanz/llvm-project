// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// clang-format off
// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T cs_6_0 -E main -Fo %t.dxil %s
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --dxil --wide | FileCheck %s
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --dxil --wide --owned | FileCheck %S/warp-compiler-isolation.dxasm --check-prefixes=OWNED,OWNED-WIDE

#define EACH(M) \
  M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) \
  M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15) \
  M(16) M(17) M(18) M(19) M(20) M(21) M(22) M(23) \
  M(24) M(25) M(26) M(27) M(28) M(29) M(30) M(31) \
  M(32) M(33) M(34) M(35) M(36) M(37) M(38) M(39) \
  M(40) M(41) M(42) M(43) M(44) M(45) M(46) M(47) \
  M(48) M(49) M(50) M(51) M(52) M(53) M(54) M(55) \
  M(56) M(57) M(58) M(59) M(60) M(61) M(62) M(63) M(64)

#define DECLARE(N) ByteAddressBuffer input##N : register(t0, space##N);
EACH(DECLARE)
RWByteAddressBuffer output : register(u0, space0);

[numthreads(1, 1, 1)]
void main() {
  uint sum = 0;
#define READ(N) sum += input##N.Load(0) * (N + 1u);
  EACH(READ)
  output.Store(0, sum);
}

// CHECK: Transported metadata flags=16 signature=8 indices=66 bytes=276 retained-after-overwrite=1: PASS
// CHECK: Transported root validation requirements=66 match=1 mismatch=1 reader-error=1 recovery=1: PASS
// CHECK: Transported binding queries requirements=66 fields=1 root-addresses=1 end-unchanged=1: PASS
// CHECK: Transported wide execution ranges=66 requirements=66 heap=66 inputs=65 rebinding=1 denied=1 cancelled=1 unwind=1 recovery=1: PASS
// CHECK: Transported wide storage rows=66 bytes={{[0-9]+}} restored=1: PASS
// CHECK: Runtime stage retirement code=0 imports=0 unwind=0: PASS
// CHECK: Transport rejection mode=11 native=0x00000000 op=0 calls=0 guards=1: PASS
// CHECK: Transport rejection mode=14 native=0x00000000 op=0 calls=0 guards=1: PASS
// CHECK: Transport rejection mode=15 native=0x00000000 op=0 calls=0 guards=1: PASS
// CHECK: Transport rejection mode=16 native=0x00000000 op=0 calls=0 guards=1: PASS
// CHECK: Transport rejection mode=17 native=0x00000000 op=0 calls=0 guards=1: PASS
// CHECK: Transported metadata flags=16 signature=8 indices=66 bytes=276 retained-after-overwrite=1: PASS
// CHECK: Transported root validation requirements=66 match=1 mismatch=1 reader-error=1 recovery=1: PASS
// CHECK: Transported binding queries requirements=66 fields=1 root-addresses=1 end-unchanged=1: PASS
// CHECK: Transported wide execution ranges=66 requirements=66 heap=66 inputs=65 rebinding=1 denied=1 cancelled=1 unwind=1 recovery=1: PASS
// CHECK: Transported wide storage rows=66 bytes={{[0-9]+}} restored=1: PASS
// CHECK: Runtime stage retirement code=0 imports=0 unwind=0: PASS
// CHECK: Bounded compiler process experiment PASS
