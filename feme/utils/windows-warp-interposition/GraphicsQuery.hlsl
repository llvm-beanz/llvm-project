// Query and predication fixtures for --graphics-pipeline occlusion-queries,
// pipeline-statistics and predicated-draws. Positions are target pixel
// coordinates of a 32x32 viewport plus a clip-space z.

struct VSOut {
  float4 Pos : SV_Position;
};

VSOut QuadVS(float3 Pos : POSITION) {
  VSOut Out;
  Out.Pos = float4(Pos.x / 16.0 - 1.0, 1.0 - Pos.y / 16.0, Pos.z, 1.0);
  return Out;
}

float4 ColorPS(VSOut In) : SV_Target { return float4(1, 0, 0, 1); }

float4 GreenPS(VSOut In) : SV_Target { return float4(0, 1, 0, 1); }

// Every odd column is discarded.
float4 DiscardPS(VSOut In) : SV_Target {
  if (uint(In.Pos.x) & 1)
    discard;
  return float4(1, 0, 0, 1);
}

// Only the first sample survives.
struct CoverageOut {
  float4 C : SV_Target;
  uint Mask : SV_Coverage;
};

CoverageOut CoveragePS(VSOut In) {
  CoverageOut Out;
  Out.C = float4(1, 0, 0, 1);
  Out.Mask = 1;
  return Out;
}

// Reading the sample index shades every sample.
float4 SamplePS(VSOut In, uint S : SV_SampleIndex) : SV_Target {
  return float4(S / 4.0, 0, 0, 1);
}

[earlydepthstencil] float4 EarlyPS(VSOut In) : SV_Target {
  return float4(1, 0, 0, 1);
}

struct DepthOut {
  float4 C : SV_Target;
  float D : SV_Depth;
};

DepthOut DepthPS(VSOut In) {
  DepthOut Out;
  Out.C = float4(1, 0, 0, 1);
  Out.D = 0.75;
  return Out;
}

[maxvertexcount(3)] void PassGS(triangle VSOut In[3],
                                inout TriangleStream<VSOut> S) {
  for (uint I = 0; I < 3; ++I)
    S.Append(In[I]);
}

// Two strips of one triangle each.
[maxvertexcount(6)] void TwiceGS(triangle VSOut In[3],
                                 inout TriangleStream<VSOut> S) {
  for (uint I = 0; I < 3; ++I)
    S.Append(In[I]);
  S.RestartStrip();
  for (uint J = 0; J < 3; ++J)
    S.Append(In[J]);
}

// One four-vertex strip: two triangles, the second degenerate.
[maxvertexcount(4)] void StripGS(triangle VSOut In[3],
                                 inout TriangleStream<VSOut> S) {
  S.Append(In[0]);
  S.Append(In[1]);
  S.Append(In[2]);
  S.Append(In[2]);
}

// Three instances; instance 1 emits nothing.
[instance(3)] [maxvertexcount(3)] void InstGS(triangle VSOut In[3],
                                              uint Id : SV_GSInstanceID,
                                              inout TriangleStream<VSOut> S) {
  if (Id == 1)
    return;
  for (uint I = 0; I < 3; ++I)
    S.Append(In[I]);
}

[maxvertexcount(3)] void AdjGS(triangleadj VSOut In[6],
                               inout TriangleStream<VSOut> S) {
  S.Append(In[0]);
  S.Append(In[2]);
  S.Append(In[4]);
}

// Emits nothing: clip-space w is always 1.
[maxvertexcount(3)] void NoneGS(triangle VSOut In[3],
                                inout TriangleStream<VSOut> S) {
  if (In[0].Pos.w < 0)
    S.Append(In[0]);
}

struct TriConstants {
  float Edges[3] : SV_TessFactor;
  float Inside : SV_InsideTessFactor;
};

// Integer factor 2 everywhere: 7 domain points and 6 triangles.
TriConstants TriConstant(InputPatch<VSOut, 3> Patch) {
  TriConstants Out;
  Out.Edges[0] = 2;
  Out.Edges[1] = 2;
  Out.Edges[2] = 2;
  Out.Inside = 2;
  return Out;
}

[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")]
[outputcontrolpoints(3)] [patchconstantfunc("TriConstant")]
VSOut TriHS(InputPatch<VSOut, 3> Patch, uint I : SV_OutputControlPointID) {
  return Patch[I];
}

[domain("tri")] VSOut TriDS(TriConstants Constants,
                            float3 L : SV_DomainLocation,
                            const OutputPatch<VSOut, 3> Patch) {
  VSOut Out;
  Out.Pos = Patch[0].Pos * L.x + Patch[1].Pos * L.y + Patch[2].Pos * L.z;
  return Out;
}
