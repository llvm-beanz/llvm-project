// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T vs_6_0 -E VSMain -Fo %t.vs.dxil %s
// RUN: %dxil_dxc -T ps_6_0 -E PSMain -Fo %t.ps.dxil %s
// RUN: feme-warp-compiler-test %t.vs.dxil --dxil-graphics %t.ps.dxil | FileCheck %s
// RUN: feme-warp-compiler-test %t.ps.dxil --dxil | FileCheck %s --check-prefix=PIXEL
// RUN: %dxil_dxc -T vs_6_5 -E VSMain -Fo %t.vs65.dxil %s
// RUN: %dxil_dxc -T ps_6_5 -E PSMain -Fo %t.ps65.dxil %s
// RUN: feme-warp-compiler-test %t.vs65.dxil --dxil-graphics %t.ps65.dxil | FileCheck %s

// CHECK: pixel stage=4
// CHECK: graphics draw passed
// PIXEL: native stage=4
// PIXEL: compiled and released twice

struct VSOut {
  float4 Position : SV_Position;
  float4 Color : COLOR;
};

VSOut VSMain(float2 Position : POSITION, float4 Color : COLOR) {
  VSOut Out;
  Out.Position = float4(Position, 0, 1);
  Out.Color = Color;
  return Out;
}

float4 PSMain(VSOut In) : SV_Target {
  return In.Color;
}
