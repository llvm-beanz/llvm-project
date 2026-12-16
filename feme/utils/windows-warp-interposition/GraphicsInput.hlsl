// Input-assembly fixtures for --graphics-pipeline vertex-formats, instancing
// and unbounded-tables. The vertex shaders stream their inputs out unchanged
// so the probe reads back exactly what input assembly fetched.

float4 FloatVS(float4 A : ATTR) : VALUE { return A; }

uint4 UintVS(uint4 A : ATTR) : VALUE { return A; }

int4 IntVS(int4 A : ATTR) : VALUE { return A; }

struct InstanceOut {
  uint4 Ids : IDS;
  uint4 More : MORE;
};

// A is per-vertex in slot 0, B to D are per-instance in slots 1 to 3 with
// step rates 1, 3 and 0, and slot 4 holds per-vertex E beside per-instance
// F with step rate 2.
InstanceOut InstanceVS(uint V : SV_VertexID, uint I : SV_InstanceID,
                       uint A : A, uint B : B, uint C : C, uint D : D,
                       uint E : E, uint F : F) {
  InstanceOut Out;
  Out.Ids = uint4(V, I, A, B);
  Out.More = uint4(C, D, E, F);
  return Out;
}

Buffer<uint> Tables[] : register(t0, space1);

uint4 TableVS(uint V : SV_VertexID) : VALUE {
  return uint4(Tables[NonUniformResourceIndex(V)][0],
               Tables[NonUniformResourceIndex(V)][1], V, 0);
}

float4 FullVS(uint V : SV_VertexID) : SV_Position {
  return float4(V == 1 ? 3.0 : -1.0, V == 2 ? -3.0 : 1.0, 0.5, 1.0);
}

uint4 TablePS(float4 P : SV_Position) : SV_Target {
  uint I = uint(P.x);
  return uint4(Tables[NonUniformResourceIndex(I)][0],
               Tables[NonUniformResourceIndex(I)][1], I, 7);
}
