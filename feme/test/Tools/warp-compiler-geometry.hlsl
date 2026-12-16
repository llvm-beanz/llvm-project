// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T gs_6_0 -E GSMain -Fo %t.gs.dxil %s
// RUN: feme-warp-compiler-test %t.gs.dxil --dxil | FileCheck %s

// The worker accepts a DXIL geometry shader as a non-vertex graphics stage.
// CHECK: native stage=3
// CHECK: compiled and released twice

struct GSIn {
  float4 Position : SV_Position;
  float4 Color : COLOR;
};

struct GSOut {
  float4 Position : SV_Position;
  float4 Color : COLOR;
  uint Layer : SV_RenderTargetArrayIndex;
};

[maxvertexcount(6)]
[instance(2)]
void GSMain(triangle GSIn In[3], uint Instance : SV_GSInstanceID,
            uint Primitive : SV_PrimitiveID,
            inout TriangleStream<GSOut> Stream) {
  for (uint I = 0; I != 3; ++I) {
    GSOut Out;
    Out.Position = In[I].Position + float4(Instance, 0, 0, 0);
    Out.Color = In[I].Color;
    Out.Layer = Primitive;
    Stream.Append(Out);
  }
  Stream.RestartStrip();
}
