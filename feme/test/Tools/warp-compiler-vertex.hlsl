// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T vs_6_0 -E main -Fo %t.dxil %s
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-native-service-test %t.dxil --dxil | FileCheck %S/warp-compiler-isolation.dxasm --check-prefix=NATIVE
// RUN: env FEME_WARP_MEMORY_BUDGET_BYTES=1073741824 feme-warp-compiler-isolation-test %t.dxil --compile-stage --dxil | FileCheck %S/warp-compiler-vertex.dxasm --check-prefix=SERVICE

float4 main(float4 Position : TEXCOORD0) : SV_Position {
  return Position;
}
