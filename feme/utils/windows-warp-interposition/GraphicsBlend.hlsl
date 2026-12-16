// Output-merger fixtures for --graphics-pipeline blend, logic-op, mrt and
// rt-formats. A full-viewport triangle runs the pixel shader everywhere the
// scissor allows; every target value comes bit-exact from root constants.

cbuffer Values : register(b0) { uint4 V[8]; };

float4 FullVS(uint Id : SV_VertexID) : SV_Position {
  float2 UV = float2((Id << 1) & 2, Id & 2);
  return float4(UV * float2(2, -2) + float2(-1, 1), 0.5, 1);
}

float4 FloatPS() : SV_Target { return asfloat(V[0]); }

uint4 UintPS() : SV_Target { return V[0]; }

int4 IntPS() : SV_Target { return asint(V[0]); }

// SV_Target1 is the second source of dual-source blending, or a second target.
struct Dual {
  float4 C0 : SV_Target0;
  float4 C1 : SV_Target1;
};

Dual DualPS() {
  Dual Out;
  Out.C0 = asfloat(V[0]);
  Out.C1 = asfloat(V[1]);
  return Out;
}

struct FloatTargets {
  float4 C0 : SV_Target0;
  float4 C1 : SV_Target1;
  float4 C2 : SV_Target2;
  float4 C3 : SV_Target3;
  float4 C4 : SV_Target4;
  float4 C5 : SV_Target5;
  float4 C6 : SV_Target6;
  float4 C7 : SV_Target7;
};

FloatTargets FloatMRTPS() {
  FloatTargets Out;
  Out.C0 = asfloat(V[0]);
  Out.C1 = asfloat(V[1]);
  Out.C2 = asfloat(V[2]);
  Out.C3 = asfloat(V[3]);
  Out.C4 = asfloat(V[4]);
  Out.C5 = asfloat(V[5]);
  Out.C6 = asfloat(V[6]);
  Out.C7 = asfloat(V[7]);
  return Out;
}

struct UintTargets {
  uint4 C0 : SV_Target0;
  uint4 C1 : SV_Target1;
  uint4 C2 : SV_Target2;
  uint4 C3 : SV_Target3;
  uint4 C4 : SV_Target4;
  uint4 C5 : SV_Target5;
  uint4 C6 : SV_Target6;
  uint4 C7 : SV_Target7;
};

UintTargets UintMRTPS() {
  UintTargets Out;
  Out.C0 = V[0];
  Out.C1 = V[1];
  Out.C2 = V[2];
  Out.C3 = V[3];
  Out.C4 = V[4];
  Out.C5 = V[5];
  Out.C6 = V[6];
  Out.C7 = V[7];
  return Out;
}

// Six float targets, then an unsigned and a signed integer target.
struct MixedTargets {
  float4 C0 : SV_Target0;
  float4 C1 : SV_Target1;
  float4 C2 : SV_Target2;
  float4 C3 : SV_Target3;
  float4 C4 : SV_Target4;
  float4 C5 : SV_Target5;
  uint4 C6 : SV_Target6;
  int4 C7 : SV_Target7;
};

MixedTargets MixedPS() {
  MixedTargets Out;
  Out.C0 = asfloat(V[0]);
  Out.C1 = asfloat(V[1]);
  Out.C2 = asfloat(V[2]);
  Out.C3 = asfloat(V[3]);
  Out.C4 = asfloat(V[4]);
  Out.C5 = asfloat(V[5]);
  Out.C6 = V[6];
  Out.C7 = asint(V[7]);
  return Out;
}
