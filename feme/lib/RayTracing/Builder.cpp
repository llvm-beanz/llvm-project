//===- Builder.cpp - Acceleration structure builds and updates -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/Builder.h"
#include "BlobAccess.h"
#include "feme/RayTracing/OpacityMicromap.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/MathExtras.h"

#include "llvm/Support/CheckedArithmetic.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

using namespace llvm;
using namespace feme::raytracing;
using namespace feme::raytracing::blob;

namespace {

constexpr float Inf = std::numeric_limits<float>::infinity();

struct Box {
  float Lo[3] = {Inf, Inf, Inf};
  float Hi[3] = {-Inf, -Inf, -Inf};

  void grow(const float *P) {
    for (int A = 0; A < 3; ++A) {
      Lo[A] = std::min(Lo[A], P[A]);
      Hi[A] = std::max(Hi[A], P[A]);
    }
  }
  void grow(const Box &B) {
    for (int A = 0; A < 3; ++A) {
      Lo[A] = std::min(Lo[A], B.Lo[A]);
      Hi[A] = std::max(Hi[A], B.Hi[A]);
    }
  }
  bool empty() const { return !(Lo[0] <= Hi[0]); }
  double area() const {
    if (empty())
      return 0.0;
    double D[3];
    for (int A = 0; A < 3; ++A)
      D[A] = std::max(0.0, double(Hi[A]) - double(Lo[A]));
    return 2.0 * (D[0] * D[1] + D[1] * D[2] + D[2] * D[0]);
  }
};

bool readSpanBytes(ArrayRef<uint8_t> Span, uint64_t Index, uint64_t Stride,
                   uint64_t Size, const uint8_t *&Out) {
  std::optional<uint64_t> Offset = checkedMulUnsigned(Index, Stride);
  if (!Offset || !inRange(Span.size(), *Offset, Size))
    return false;
  Out = Span.data() + *Offset;
  return true;
}

/// Reads triangle \p Prim of \p G after the geometry transform. Returns
/// false for an inactive (or unreadable) triangle.
bool readTriangle(const TriangleGeometryDesc &G, uint32_t Prim, float Out[9]) {
  unsigned VertexSize = getVertexPositionSize(G.Format);
  for (unsigned K = 0; K < 3; ++K) {
    uint64_t Index = uint64_t(Prim) * 3 + K;
    const uint8_t *Bytes;
    if (G.Indices == IndexFormat::UInt16) {
      if (!readSpanBytes(G.IndexData, Index, 2, 2, Bytes))
        return false;
      uint16_t V;
      std::memcpy(&V, Bytes, 2);
      Index = V;
    } else if (G.Indices == IndexFormat::UInt32) {
      if (!readSpanBytes(G.IndexData, Index, 4, 4, Bytes))
        return false;
      uint32_t V;
      std::memcpy(&V, Bytes, 4);
      Index = V;
    }
    if (Index >= G.VertexCount ||
        !readSpanBytes(G.VertexData, Index, G.VertexStride, VertexSize, Bytes))
      return false;
    std::array<float, 3> P = decodeVertex(G.Format, Bytes);
    // NaN X marks an inactive triangle; NaN Y/Z is undefined by both APIs
    // and also treated as inactive.
    if (std::isnan(P[0]) || std::isnan(P[1]) || std::isnan(P[2]))
      return false;
    if (G.HasTransform) {
      const std::array<float, 12> &M = G.Transform;
      for (int R = 0; R < 3; ++R)
        Out[K * 3 + R] =
            float(double(M[R * 4]) * P[0] + double(M[R * 4 + 1]) * P[1] +
                  double(M[R * 4 + 2]) * P[2] + double(M[R * 4 + 3]));
    } else {
      std::copy(P.begin(), P.end(), Out + K * 3);
    }
  }
  for (int I = 0; I < 9; ++I)
    if (std::isnan(Out[I]))
      return false;
  return true;
}

bool readAABB(const AABBGeometryDesc &G, uint32_t Prim, float Out[6]) {
  const uint8_t *Bytes;
  if (!readSpanBytes(G.Data, Prim, G.Stride, 24, Bytes))
    return false;
  std::memcpy(Out, Bytes, 24);
  for (int I = 0; I < 6; ++I)
    if (std::isnan(Out[I]))
      return false;
  return true;
}

/// Reads the OMM index of triangle \p Prim of \p G (see OmmLinkageDesc).
bool readOmmIndex(const OmmLinkageDesc &L, uint32_t Prim, uint32_t &Out) {
  unsigned Size;
  switch (L.IndexFormat) {
  case OmmIndexFormat::None:
    Out = Prim + L.BaseLocation;
    return true;
  case OmmIndexFormat::UInt8:
    Size = 1;
    break;
  case OmmIndexFormat::UInt16:
    Size = 2;
    break;
  default:
    Size = 4;
    break;
  }
  const uint8_t *Bytes;
  if (!readSpanBytes(L.IndexData, Prim, std::max<uint64_t>(L.IndexStride, Size),
                     Size, Bytes))
    return false;
  uint32_t Raw = 0;
  std::memcpy(&Raw, Bytes, Size);
  int32_t Signed = int32_t(Raw << (32 - 8 * Size)) >> (32 - 8 * Size);
  if (Signed < 0 && Signed >= OmmSpecialFullyUnknownOpaque)
    Out = uint32_t(Signed);
  else
    Out = Raw + L.BaseLocation;
  return true;
}

bool usesOmm(const BuildInputs &Inputs) {
  return Inputs.Kind == StructureKind::BottomLevel &&
         any_of(Inputs.Geometries,
                [](const GeometryDesc &G) { return G.Omm.Enabled; });
}

/// The size of the OMM section for \p Geometries and \p Records.
uint64_t ommSectionSize(uint64_t Geometries, uint64_t Records) {
  return alignTo(Geometries * sizeof(uint64_t), 16) +
         Records * sizeof(uint32_t);
}

bool readPrimitive(const GeometryDesc &G, uint32_t Prim, float Out[9]) {
  std::fill(Out, Out + 9, 0.0f);
  return G.Type == GeometryType::Triangles
             ? readTriangle(G.Triangles, Prim, Out)
             : readAABB(G.AABBs, Prim, Out);
}

Box primitiveBox(const PrimitiveRecord &R, uint32_t PrimType) {
  Box B;
  if (R.Flags & RecordInactive)
    return B;
  if (PrimType == static_cast<uint32_t>(PrimitiveType::Triangles)) {
    for (int K = 0; K < 3; ++K)
      B.grow(R.Data + K * 3);
  } else {
    B.grow(R.Data);
    B.grow(R.Data + 3);
  }
  return B;
}

InstanceDesc readInstance(const InstancesDesc &D, uint32_t Index,
                          const AddressResolver *Resolver) {
  InstanceDesc Desc = {};
  if (D.Layout == InstanceLayout::Array) {
    readAt(D.Data, uint64_t(Index) * InstanceDescSize, Desc);
    return Desc;
  }
  uint64_t Address;
  uint8_t Bytes[InstanceDescSize];
  if (Resolver && readAt(D.Data, uint64_t(Index) * 8, Address) &&
      Resolver->readMemory(Address, Bytes))
    std::memcpy(&Desc, Bytes, sizeof(Desc));
  return Desc;
}

float roundDown(double X) {
  float F = float(X);
  return double(F) > X ? std::nextafter(F, -Inf) : F;
}

float roundUp(double X) {
  float F = float(X);
  return double(F) < X ? std::nextafter(F, Inf) : F;
}

/// Inverts the 3x4 affine \p M; returns false if it is singular or the
/// inverse is not finite.
bool invert3x4(const float *M, float *Out) {
  double A[3][4];
  for (int R = 0; R < 3; ++R)
    for (int C = 0; C < 4; ++C)
      A[R][C] = M[R * 4 + C];
  double Cof[3][3];
  for (int R = 0; R < 3; ++R)
    for (int C = 0; C < 3; ++C) {
      int R1 = (R + 1) % 3, R2 = (R + 2) % 3, C1 = (C + 1) % 3,
          C2 = (C + 2) % 3;
      Cof[R][C] = A[R1][C1] * A[R2][C2] - A[R1][C2] * A[R2][C1];
    }
  double Det = A[0][0] * Cof[0][0] + A[0][1] * Cof[0][1] + A[0][2] * Cof[0][2];
  if (!std::isfinite(Det) || Det == 0.0)
    return false;
  double Inv[3][3];
  for (int R = 0; R < 3; ++R)
    for (int C = 0; C < 3; ++C)
      Inv[R][C] = Cof[C][R] / Det;
  for (int R = 0; R < 3; ++R) {
    double T = 0.0;
    for (int C = 0; C < 3; ++C) {
      T -= Inv[R][C] * A[C][3];
      Out[R * 4 + C] = float(Inv[R][C]);
    }
    Out[R * 4 + 3] = float(T);
  }
  for (int I = 0; I < 12; ++I)
    if (!std::isfinite(Out[I]))
      return false;
  return true;
}

/// Conservative world bounds of \p Object under the 3x4 transform \p M.
Box transformBox(const float *M, const Box &Object) {
  Box Out;
  if (Object.empty())
    return Out;
  double Lo[3] = {INFINITY, INFINITY, INFINITY};
  double Hi[3] = {-INFINITY, -INFINITY, -INFINITY};
  for (int Corner = 0; Corner < 8; ++Corner) {
    double P[3];
    for (int A = 0; A < 3; ++A)
      P[A] = (Corner >> A) & 1 ? Object.Hi[A] : Object.Lo[A];
    for (int R = 0; R < 3; ++R) {
      double V = double(M[R * 4]) * P[0] + double(M[R * 4 + 1]) * P[1] +
                 double(M[R * 4 + 2]) * P[2] + double(M[R * 4 + 3]);
      if (std::isnan(V)) {
        Lo[R] = -INFINITY;
        Hi[R] = INFINITY;
        continue;
      }
      Lo[R] = std::min(Lo[R], V);
      Hi[R] = std::max(Hi[R], V);
    }
  }
  // Pad by a small scale-relative margin so that rays transformed into
  // object space with float rounding cannot hit geometry outside the
  // world-space box.
  double Scale = 0.0;
  for (int A = 0; A < 3; ++A)
    if (std::isfinite(Lo[A]) && std::isfinite(Hi[A]))
      Scale = std::max({Scale, std::fabs(Lo[A]), std::fabs(Hi[A])});
  double Pad = Scale * 0x1p-18 + 0x1p-100;
  for (int A = 0; A < 3; ++A) {
    Out.Lo[A] = roundDown(Lo[A] - Pad);
    Out.Hi[A] = roundUp(Hi[A] + Pad);
  }
  return Out;
}

InstanceRecord makeInstanceRecord(const InstanceDesc &D, uint32_t Index,
                                  const AddressResolver *Resolver, Box &World) {
  InstanceRecord R = {};
  std::memcpy(R.ObjectToWorld, D.Transform, sizeof(R.ObjectToWorld));
  R.InstanceIdAndMask = D.InstanceIdAndMask;
  R.SbtOffsetAndFlags = D.SbtOffsetAndFlags;
  R.BlasAddress = D.AccelerationStructure;
  R.InstanceIndex = Index;
  if (!invert3x4(D.Transform, R.WorldToObject)) {
    std::fill(std::begin(R.WorldToObject), std::end(R.WorldToObject), 0.0f);
    R.Flags |= InstanceSingular;
  }
  World = Box();
  if (R.BlasAddress != 0 && !(R.Flags & InstanceSingular) && Resolver) {
    ArrayRef<uint8_t> Bytes =
        Resolver->resolveAccelerationStructure(R.BlasAddress);
    Expected<BlobHeader> H = validateBlob(Bytes, ValidationLevel::Header);
    if (!H) {
      consumeError(H.takeError());
    } else if (H->Kind == static_cast<uint32_t>(StructureKind::BottomLevel) &&
               H->NodeCount != 0) {
      Box Object;
      Object.grow(H->RootMin);
      Object.grow(H->RootMax);
      World = transformBox(D.Transform, Object);
    }
  }
  for (int A = 0; A < 3; ++A) {
    R.WorldMin[A] = World.Lo[A];
    R.WorldMax[A] = World.Hi[A];
  }
  return R;
}

/// Deterministic binned-SAH BVH over primitive boxes.
class BVHBuilder {
public:
  explicit BVHBuilder(const std::vector<Box> &Boxes) : Boxes(Boxes) {
    Order.resize(Boxes.size());
    Centroids.resize(Boxes.size());
    for (uint32_t I = 0; I < Boxes.size(); ++I) {
      Order[I] = I;
      for (int A = 0; A < 3; ++A)
        Centroids[I][A] = 0.5f * Boxes[I].Lo[A] + 0.5f * Boxes[I].Hi[A];
    }
    Scratch.resize(Boxes.size());
  }

  void build() {
    if (Boxes.empty())
      return;
    Nodes.reserve(2 * Boxes.size() - 1);
    Nodes.emplace_back();
    buildNode(0, 0, Boxes.size(), 0);
  }

  std::vector<NodeRecord> Nodes;
  std::vector<uint32_t> Order;
  uint32_t MaxDepth = 0;

private:
  static constexpr unsigned BinCount = 16;
  static constexpr unsigned MaxLeafSize = 4;
  static constexpr uint32_t MedianDepth = MaxTreeDepth - 32;

  void setNode(uint32_t Index, const Box &B, uint32_t ChildOrFirst,
               uint32_t Count) {
    NodeRecord &N = Nodes[Index];
    for (int A = 0; A < 3; ++A) {
      N.Min[A] = B.Lo[A];
      N.Max[A] = B.Hi[A];
    }
    N.ChildOrFirst = ChildOrFirst;
    N.PrimitiveCount = Count;
  }

  static unsigned binOf(float C, float Lo, float Scale) {
    if (!(C >= Lo))
      return 0;
    float V = (C - Lo) * Scale;
    if (!(V >= 0.0f))
      return 0;
    if (V >= float(BinCount - 1))
      return BinCount - 1;
    return unsigned(V);
  }

  /// Returns the SAH split position, or End when no split was chosen.
  uint32_t findSahSplit(const Box &NodeBox, uint32_t Begin, uint32_t End,
                        bool &PreferLeaf) {
    PreferLeaf = false;
    float CLo[3] = {Inf, Inf, Inf}, CHi[3] = {-Inf, -Inf, -Inf};
    for (uint32_t I = Begin; I < End; ++I)
      for (int A = 0; A < 3; ++A) {
        float C = Centroids[Order[I]][A];
        if (std::isfinite(C)) {
          CLo[A] = std::min(CLo[A], C);
          CHi[A] = std::max(CHi[A], C);
        }
      }
    int Axis = -1;
    float Extent = 0.0f;
    for (int A = 0; A < 3; ++A) {
      float E = CHi[A] - CLo[A];
      if (std::isfinite(E) && E > Extent) {
        Extent = E;
        Axis = A;
      }
    }
    if (Axis < 0)
      return End;
    float Lo = CLo[Axis];
    float Scale = float(BinCount) / Extent;
    if (!std::isfinite(Scale))
      return End;

    Box BinBox[BinCount];
    uint32_t BinCountOf[BinCount] = {};
    for (uint32_t I = Begin; I < End; ++I) {
      uint32_t P = Order[I];
      unsigned Bin = binOf(Centroids[P][Axis], Lo, Scale);
      ++BinCountOf[Bin];
      BinBox[Bin].grow(Boxes[P]);
    }
    double RightCost[BinCount];
    Box Acc;
    uint32_t Count = 0;
    for (unsigned B = BinCount - 1; B > 0; --B) {
      Acc.grow(BinBox[B]);
      Count += BinCountOf[B];
      RightCost[B] = Count ? Count * Acc.area() : -1.0;
    }
    double Best = std::numeric_limits<double>::infinity();
    unsigned BestBin = BinCount;
    Acc = Box();
    Count = 0;
    for (unsigned B = 0; B + 1 < BinCount; ++B) {
      Acc.grow(BinBox[B]);
      Count += BinCountOf[B];
      if (Count == 0 || RightCost[B + 1] < 0.0)
        continue;
      double Cost = Count * Acc.area() + RightCost[B + 1];
      if (Cost < Best) {
        Best = Cost;
        BestBin = B;
      }
    }
    if (BestBin == BinCount)
      return End;
    double NodeArea = NodeBox.area();
    double LeafCost = double(End - Begin) * NodeArea;
    if (!(NodeArea + Best < LeafCost))
      PreferLeaf = true;

    // Stable partition through the scratch buffer.
    uint32_t Left = Begin, Right = 0;
    for (uint32_t I = Begin; I < End; ++I) {
      uint32_t P = Order[I];
      if (binOf(Centroids[P][Axis], Lo, Scale) <= BestBin)
        Order[Left++] = P;
      else
        Scratch[Right++] = P;
    }
    std::copy(Scratch.begin(), Scratch.begin() + Right, Order.begin() + Left);
    return Left;
  }

  void buildNode(uint32_t Index, uint32_t Begin, uint32_t End, uint32_t Depth) {
    Box NodeBox;
    for (uint32_t I = Begin; I < End; ++I)
      NodeBox.grow(Boxes[Order[I]]);
    uint32_t Count = End - Begin;
    auto MakeLeaf = [&] {
      setNode(Index, NodeBox, Begin, Count);
      MaxDepth = std::max(MaxDepth, Depth);
    };
    if (Count == 1)
      return MakeLeaf();
    uint32_t Split = End;
    if (Depth < MedianDepth) {
      bool PreferLeaf;
      // Only commit the partition when a split will actually be made.
      std::vector<uint32_t> Saved;
      if (Count <= MaxLeafSize)
        Saved.assign(Order.begin() + Begin, Order.begin() + End);
      Split = findSahSplit(NodeBox, Begin, End, PreferLeaf);
      if (Split != End && PreferLeaf && Count <= MaxLeafSize) {
        std::copy(Saved.begin(), Saved.end(), Order.begin() + Begin);
        return MakeLeaf();
      }
    }
    if (Split == End) {
      if (Count <= MaxLeafSize)
        return MakeLeaf();
      Split = Begin + Count / 2;
    }
    uint32_t Child = Nodes.size();
    Nodes.emplace_back();
    Nodes.emplace_back();
    setNode(Index, NodeBox, Child, 0);
    buildNode(Child, Begin, Split, Depth + 1);
    buildNode(Child + 1, Split, End, Depth + 1);
  }

  const std::vector<Box> &Boxes;
  std::vector<std::array<float, 3>> Centroids;
  std::vector<uint32_t> Scratch;
};

Error buildError(const Twine &Message) {
  return createStringError(inconvertibleErrorCode(),
                           "acceleration structure build: " + Message);
}

uint64_t totalPrimitives(const BuildInputs &Inputs) {
  if (Inputs.Kind == StructureKind::TopLevel)
    return Inputs.Instances.Count;
  uint64_t Total = 0;
  for (const GeometryDesc &G : Inputs.Geometries)
    Total += G.getPrimitiveCount();
  return Total;
}

uint32_t primitiveTypeOf(const BuildInputs &Inputs) {
  if (Inputs.Kind == StructureKind::TopLevel)
    return static_cast<uint32_t>(PrimitiveType::Instances);
  if (!Inputs.Geometries.empty() &&
      Inputs.Geometries.front().Type == GeometryType::AABBs)
    return static_cast<uint32_t>(PrimitiveType::AABBs);
  return static_cast<uint32_t>(PrimitiveType::Triangles);
}

void finishHeader(BlobHeader &H, const Box &Root) {
  for (int A = 0; A < 3; ++A) {
    H.RootMin[A] = Root.Lo[A];
    H.RootMax[A] = Root.Hi[A];
  }
  H.HeaderCheck = computeHeaderCheck(H);
}

} // namespace

Expected<PrebuildInfo>
feme::raytracing::getPrebuildInfo(const BuildInputs &Inputs) {
  if (Error E = validateBuildInputs(Inputs))
    return std::move(E);
  uint64_t Primitives = totalPrimitives(Inputs);
  uint64_t RecordSize = Inputs.Kind == StructureKind::TopLevel
                            ? InstanceRecordSize
                            : PrimitiveRecordSize;
  uint64_t Nodes = Primitives ? 2 * Primitives - 1 : 0;
  // Counts are bounded by validateBuildInputs, so none of these overflow.
  PrebuildInfo Info;
  Info.ResultDataMaxSize = BlobHeaderSize +
                           Inputs.Geometries.size() * GeometryRecordSize +
                           Nodes * NodeRecordSize + Primitives * RecordSize;
  if (usesOmm(Inputs))
    Info.ResultDataMaxSize +=
        ommSectionSize(Inputs.Geometries.size(), Primitives);
  Info.ScratchDataSize = BuildScratchSize;
  Info.UpdateScratchDataSize = BuildScratchSize;
  return Info;
}

Expected<uint64_t>
feme::raytracing::buildAccelerationStructure(const BuildInputs &Inputs,
                                             MutableArrayRef<uint8_t> Dest,
                                             const AddressResolver *Resolver) {
  if (Error E = validateBuildInputs(Inputs))
    return std::move(E);
  bool IsTop = Inputs.Kind == StructureKind::TopLevel;
  std::vector<Box> Boxes;
  std::vector<PrimitiveRecord> Prims;
  std::vector<uint32_t> OmmIndices;
  std::vector<InstanceRecord> Instances;
  if (IsTop) {
    Instances.resize(Inputs.Instances.Count);
    Boxes.resize(Inputs.Instances.Count);
    for (uint32_t I = 0; I < Inputs.Instances.Count; ++I)
      Instances[I] = makeInstanceRecord(
          readInstance(Inputs.Instances, I, Resolver), I, Resolver, Boxes[I]);
  } else {
    uint32_t PrimType = primitiveTypeOf(Inputs);
    for (uint32_t G = 0; G < Inputs.Geometries.size(); ++G) {
      const GeometryDesc &Geometry = Inputs.Geometries[G];
      for (uint32_t P = 0, E = Geometry.getPrimitiveCount(); P < E; ++P) {
        PrimitiveRecord R = {};
        uint32_t OmmIndex = 0;
        if (!readPrimitive(Geometry, P, R.Data) ||
            (Geometry.Omm.Enabled && !readOmmIndex(Geometry.Omm, P, OmmIndex)))
          continue;
        OmmIndices.push_back(OmmIndex);
        R.GeometryIndex = G;
        R.PrimitiveIndex = P;
        R.Flags = Geometry.Flags;
        Prims.push_back(R);
        Boxes.push_back(primitiveBox(R, PrimType));
      }
    }
  }

  BVHBuilder BVH(Boxes);
  BVH.build();

  BlobHeader H = {};
  H.Magic = BlobMagic;
  H.Version = BlobVersion;
  H.Kind = static_cast<uint32_t>(Inputs.Kind);
  H.PrimType = primitiveTypeOf(Inputs);
  H.Flags = Inputs.Flags;
  H.MaxDepth = BVH.MaxDepth;
  H.GeometryCount = Inputs.Geometries.size();
  H.NodeCount = BVH.Nodes.size();
  H.RecordCount = Boxes.size();
  H.PrimitiveCount = totalPrimitives(Inputs);
  H.GeometriesOffset = BlobHeaderSize;
  H.NodesOffset = H.GeometriesOffset + H.GeometryCount * GeometryRecordSize;
  H.RecordsOffset = H.NodesOffset + uint64_t(H.NodeCount) * NodeRecordSize;
  H.UsedSize = H.RecordsOffset + uint64_t(H.RecordCount) * getRecordSize(H);
  if (usesOmm(Inputs)) {
    H.OmmOffset = H.UsedSize;
    H.UsedSize += ommSectionSize(H.GeometryCount, H.RecordCount);
  }
  if (Dest.size() < H.UsedSize)
    return buildError("destination holds " + Twine(Dest.size()) +
                      " bytes, the structure needs " + Twine(H.UsedSize));
  Box Root;
  if (!BVH.Nodes.empty()) {
    Root.grow(BVH.Nodes[0].Min);
    Root.grow(BVH.Nodes[0].Max);
  }
  finishHeader(H, Root);

  MutableArrayRef<uint8_t> Out = Dest.take_front(H.UsedSize);
  writeAt(Out, 0, H);
  for (uint32_t G = 0; G < H.GeometryCount; ++G) {
    const GeometryDesc &Geometry = Inputs.Geometries[G];
    GeometryRecord R = {Geometry.Flags, Geometry.getPrimitiveCount(),
                        H.PrimType, Geometry.Omm.Enabled ? GeometryHasOmm : 0};
    writeAt(Out, H.GeometriesOffset + G * GeometryRecordSize, R);
    if (H.OmmOffset)
      writeAt(Out, H.OmmOffset + G * sizeof(uint64_t),
              Geometry.Omm.Enabled ? Geometry.Omm.ArrayAddress : uint64_t(0));
  }
  for (uint32_t N = 0; N < H.NodeCount; ++N)
    writeAt(Out, H.NodesOffset + uint64_t(N) * NodeRecordSize, BVH.Nodes[N]);
  for (uint32_t I = 0; I < H.RecordCount; ++I) {
    uint64_t Offset = H.RecordsOffset + uint64_t(I) * getRecordSize(H);
    if (IsTop)
      writeAt(Out, Offset, Instances[BVH.Order[I]]);
    else
      writeAt(Out, Offset, Prims[BVH.Order[I]]);
    if (H.OmmOffset)
      writeAt(Out, getOmmIndicesOffset(H) + uint64_t(I) * sizeof(uint32_t),
              OmmIndices[BVH.Order[I]]);
  }
  return H.UsedSize;
}

Expected<uint64_t> feme::raytracing::updateAccelerationStructure(
    const BuildInputs &Inputs, ArrayRef<uint8_t> Src,
    MutableArrayRef<uint8_t> Dest, const AddressResolver *Resolver) {
  if (Error E = validateBuildInputs(Inputs))
    return std::move(E);
  Expected<BlobHeader> SrcHeader = validateBlob(Src, ValidationLevel::Full);
  if (!SrcHeader)
    return SrcHeader.takeError();
  BlobHeader H = *SrcHeader;
  if (!(H.Flags & BuildAllowUpdate))
    return buildError("update source was not built with ALLOW_UPDATE");
  bool IsTop = Inputs.Kind == StructureKind::TopLevel;
  if (H.Kind != static_cast<uint32_t>(Inputs.Kind) ||
      H.PrimType != primitiveTypeOf(Inputs) ||
      H.PrimitiveCount != totalPrimitives(Inputs) ||
      H.GeometryCount != Inputs.Geometries.size())
    return buildError("update inputs do not match the source structure");
  for (uint32_t G = 0; G < H.GeometryCount; ++G) {
    GeometryRecord R;
    readAt(Src, H.GeometriesOffset + G * GeometryRecordSize, R);
    if (R.Flags != Inputs.Geometries[G].Flags ||
        R.PrimitiveCount != Inputs.Geometries[G].getPrimitiveCount() ||
        bool(R.OmmFlags & GeometryHasOmm) != Inputs.Geometries[G].Omm.Enabled)
      return buildError("update geometry " + Twine(G) +
                        " does not match the source structure");
  }
  if (Dest.size() < H.UsedSize)
    return buildError("update destination too small");
  if (Dest.data() != Src.data())
    std::memmove(Dest.data(), Src.data(), H.UsedSize);
  MutableArrayRef<uint8_t> Out = Dest.take_front(H.UsedSize);
  if (H.OmmOffset)
    for (uint32_t G = 0; G < H.GeometryCount; ++G) {
      const OmmLinkageDesc &L = Inputs.Geometries[G].Omm;
      writeAt(Out, H.OmmOffset + G * sizeof(uint64_t),
              L.Enabled ? L.ArrayAddress : uint64_t(0));
    }

  // Every access below is bounds checked against Out, so concurrent
  // (API-invalid) modification of the destination cannot cause unsafe
  // accesses.
  uint64_t RecordSize = getRecordSize(H);
  std::vector<Box> RecordBoxes(H.RecordCount);
  for (uint32_t I = 0; I < H.RecordCount; ++I) {
    uint64_t Offset = H.RecordsOffset + uint64_t(I) * RecordSize;
    if (IsTop) {
      InstanceRecord R;
      if (!readAt(ArrayRef<uint8_t>(Out), Offset, R) ||
          R.InstanceIndex >= Inputs.Instances.Count)
        return buildError("update destination modified during the update");
      R = makeInstanceRecord(
          readInstance(Inputs.Instances, R.InstanceIndex, Resolver),
          R.InstanceIndex, Resolver, RecordBoxes[I]);
      writeAt(Out, Offset, R);
      continue;
    }
    PrimitiveRecord R;
    if (!readAt(ArrayRef<uint8_t>(Out), Offset, R) ||
        R.GeometryIndex >= Inputs.Geometries.size())
      return buildError("update destination modified during the update");
    float Data[9];
    const GeometryDesc &Geometry = Inputs.Geometries[R.GeometryIndex];
    uint32_t OmmIndex = 0;
    bool OmmReadable = !Geometry.Omm.Enabled ||
                       readOmmIndex(Geometry.Omm, R.PrimitiveIndex, OmmIndex);
    if (H.OmmOffset)
      writeAt(Out, getOmmIndicesOffset(H) + uint64_t(I) * sizeof(uint32_t),
              OmmIndex);
    // Primitives may not change between active and inactive in an update;
    // one that becomes inactive anyway is kept but never hit.
    if (OmmReadable && readPrimitive(Geometry, R.PrimitiveIndex, Data)) {
      std::memcpy(R.Data, Data, sizeof(Data));
      R.Flags &= ~uint32_t(RecordInactive);
    } else {
      R.Flags |= RecordInactive;
    }
    RecordBoxes[I] = primitiveBox(R, H.PrimType);
    writeAt(Out, Offset, R);
  }

  // Children have larger indices than parents: refit in reverse order.
  std::vector<Box> NodeBoxes(H.NodeCount);
  for (uint32_t I = H.NodeCount; I-- > 0;) {
    uint64_t Offset = H.NodesOffset + uint64_t(I) * NodeRecordSize;
    NodeRecord N;
    if (!readAt(ArrayRef<uint8_t>(Out), Offset, N))
      return buildError("update destination modified during the update");
    Box B;
    if (N.PrimitiveCount == 0) {
      if (N.ChildOrFirst <= I || uint64_t(N.ChildOrFirst) + 1 >= H.NodeCount)
        return buildError("update destination modified during the update");
      B.grow(NodeBoxes[N.ChildOrFirst]);
      B.grow(NodeBoxes[N.ChildOrFirst + 1]);
    } else {
      if (uint64_t(N.ChildOrFirst) + N.PrimitiveCount > H.RecordCount)
        return buildError("update destination modified during the update");
      for (uint32_t R = 0; R < N.PrimitiveCount; ++R)
        B.grow(RecordBoxes[N.ChildOrFirst + R]);
    }
    NodeBoxes[I] = B;
    for (int A = 0; A < 3; ++A) {
      N.Min[A] = B.Lo[A];
      N.Max[A] = B.Hi[A];
    }
    writeAt(Out, Offset, N);
  }
  finishHeader(H, H.NodeCount ? NodeBoxes[0] : Box());
  writeAt(Out, 0, H);
  return H.UsedSize;
}
