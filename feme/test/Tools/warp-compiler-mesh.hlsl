// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// REQUIRES: feme-warp-compiler, system-dxc-dxil
// RUN: %dxil_dxc -T ms_6_5 -E MSMain -Fo %t.ms.dxil %s
// RUN: %dxil_dxc -T as_6_5 -E ASMain -Fo %t.as.dxil %s
// RUN: %dxil_dxc -T ps_6_5 -E PSMain -Fo %t.ps.dxil %s
// RUN: feme-warp-compiler-test %t.ms.dxil --dxil-mesh %t.ps.dxil %t.as.dxil | FileCheck %s
// RUN: feme-warp-compiler-test %t.ms.dxil --dxil | FileCheck %s --check-prefix=MESH
// RUN: feme-warp-compiler-test %t.as.dxil --dxil | FileCheck %s --check-prefix=AMP

// CHECK: statistics as=1 ms=6 prims=2
// CHECK: mesh draw passed
// MESH: native stage=7
// MESH: compiled and released twice
// AMP: native stage=6
// AMP: compiled and released twice

struct Payload {
  uint Color[2];
};

groupshared Payload Shared;

// One amplification group sends both colors to two mesh groups.
[numthreads(1, 1, 1)]
void ASMain() {
  Shared.Color[0] = 0xff0000ffu;
  Shared.Color[1] = 0xff00ff00u;
  DispatchMesh(2, 1, 1, Shared);
}

struct Vertex {
  float4 Position : SV_Position;
};

struct Primitive {
  nointerpolation uint Color : COLOR;
  bool Cull : SV_CullPrimitive;
};

// Mesh group 0 draws the triangle above the target's diagonal and group 1
// the one below it, each with its payload color; each group's second,
// full-target primitive is culled.
[outputtopology("triangle")]
[numthreads(3, 1, 1)]
void MSMain(uint Thread : SV_GroupThreadID, uint Group : SV_GroupID,
            in payload Payload Input, out vertices Vertex Vertices[3],
            out indices uint3 Triangles[2], out primitives Primitive Prims[2]) {
  SetMeshOutputCounts(3, 2);
  float2 Above[3] = {float2(-1, 1), float2(1, 1), float2(-1, -1)};
  float2 Below[3] = {float2(1, 1), float2(1, -1), float2(-1, -1)};
  Vertices[Thread].Position =
      float4(Group == 0 ? Above[Thread] : Below[Thread], 0, 1);
  if (Thread < 2) {
    Triangles[Thread] = uint3(0, 1, 2);
    Prims[Thread].Color = Thread == 0 ? Input.Color[Group] : 0xffffffffu;
    Prims[Thread].Cull = Thread == 1;
  }
}

float4 PSMain(float4 Position : SV_Position,
              nointerpolation uint Color : COLOR) : SV_Target {
  return float4(Color & 0xff, (Color >> 8) & 0xff, (Color >> 16) & 0xff,
                Color >> 24) / 255.0;
}
