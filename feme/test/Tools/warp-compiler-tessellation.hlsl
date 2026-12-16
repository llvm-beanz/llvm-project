// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T hs_6_0 -E HSMain -Fo %t.hs.dxil %s
// RUN: %dxil_dxc -T ds_6_0 -E DSMain -Fo %t.ds.dxil %s
// RUN: feme-warp-compiler-test %t.hs.dxil --dxil | FileCheck %s --check-prefix=HULL
// RUN: feme-warp-compiler-test %t.hs.dxil --dxil-patch-constant | FileCheck %s --check-prefix=HULL
// RUN: feme-warp-compiler-test %t.ds.dxil --dxil | FileCheck %s --check-prefix=DOMAIN
// RUN: feme-warp-compiler-test %t.ds.dxil --dxil-bad-phase | FileCheck %s --check-prefix=REJECT

// The compiler accepts both phases of a DXIL hull shader (the control-point
// phase and the patch-constant function) and a DXIL domain shader; only a
// hull shader has a patch-constant phase.
// HULL: native stage=1
// HULL: compiled and released twice
// DOMAIN: native stage=2
// DOMAIN: compiled and released twice
// REJECT: rejected without object

struct ControlPoint {
  float4 Position : POSITION;
  float4 Color : COLOR;
};

struct PatchConstants {
  float Edges[4] : SV_TessFactor;
  float Inside[2] : SV_InsideTessFactor;
  float4 Tint : TINT;
};

cbuffer Factors : register(b0) {
  float4 EdgeFactors;
  float2 InsideFactors;
};

PatchConstants PatchMain(InputPatch<ControlPoint, 4> In,
                         OutputPatch<ControlPoint, 4> Out,
                         uint Primitive : SV_PrimitiveID) {
  PatchConstants P;
  for (uint I = 0; I != 4; ++I)
    P.Edges[I] = EdgeFactors[I];
  P.Inside[0] = InsideFactors.x;
  P.Inside[1] = InsideFactors.y;
  P.Tint = In[0].Color + Out[3].Color + float(Primitive);
  return P;
}

[domain("quad")]
[partitioning("fractional_odd")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(4)]
[patchconstantfunc("PatchMain")]
ControlPoint HSMain(InputPatch<ControlPoint, 4> In,
                    uint Id : SV_OutputControlPointID,
                    uint Primitive : SV_PrimitiveID) {
  ControlPoint Out = In[Id];
  Out.Color.w += float(Primitive);
  return Out;
}

struct DSOut {
  float4 Position : SV_Position;
  float4 Color : COLOR;
};

[domain("quad")]
DSOut DSMain(PatchConstants P, float2 UV : SV_DomainLocation,
             const OutputPatch<ControlPoint, 4> In,
             uint Primitive : SV_PrimitiveID) {
  DSOut Out;
  float4 Top = lerp(In[0].Position, In[1].Position, UV.x);
  float4 Bottom = lerp(In[3].Position, In[2].Position, UV.x);
  Out.Position = lerp(Top, Bottom, UV.y);
  Out.Color = P.Tint + float(Primitive);
  return Out;
}
