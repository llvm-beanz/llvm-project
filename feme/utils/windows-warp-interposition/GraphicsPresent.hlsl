// Presentation fixtures for the --graphics-pipeline present-* modes (W6 rows
// A1 to A6). TriVS covers the top-left half of the target, the triangle with
// pixel corners (0, 0), (Width, 0) and (0, Height), and TriPS fills it with
// the root-constant colour.

cbuffer Params : register(b0) {
  float4 Color;
};

float4 TriVS(uint Id : SV_VertexID) : SV_Position {
  return float4(Id == 1 ? 1.0 : -1.0, Id == 2 ? -1.0 : 1.0, 0.0, 1.0);
}

float4 TriPS() : SV_Target { return Color; }
