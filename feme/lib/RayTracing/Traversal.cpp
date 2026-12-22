//===- Traversal.cpp - Ray traversal of acceleration structures ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/Traversal.h"
#include "BlobAccess.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

using namespace llvm;
using namespace feme::raytracing;
using namespace feme::raytracing::blob;
using feme::raytracing::detail::RayShear;

namespace {

constexpr float Inf = std::numeric_limits<float>::infinity();
/// Relative widening of slab intervals: comfortably above the 2*gamma(3)
/// bound of "Robust BVH Ray Traversal" (Ize 2013), so float rounding in the
/// slab test can never cull a box the watertight triangle test would hit.
constexpr float SlabMargin = 4.0e-6f;

/// Slab test of [Lo, Hi] against the ray; on a hit returns the (widened)
/// entry/exit distances.
bool intersectBox(const float *Lo, const float *Hi,
                  const std::array<float, 3> &Origin,
                  const std::array<float, 3> &InvDir,
                  const std::array<float, 3> &Dir, float &Near, float &Far) {
  Near = -Inf;
  Far = Inf;
  for (int A = 0; A < 3; ++A) {
    if (Dir[A] == 0.0f) {
      if (!(Origin[A] >= Lo[A] && Origin[A] <= Hi[A]))
        return false;
      continue;
    }
    float T0 = (Lo[A] - Origin[A]) * InvDir[A];
    float T1 = (Hi[A] - Origin[A]) * InvDir[A];
    if (T0 > T1)
      std::swap(T0, T1);
    // NaN (from an infinite bound at an infinite origin) fails both
    // comparisons and leaves the interval unchanged on that side.
    if (T0 > Near)
      Near = T0;
    if (T1 < Far)
      Far = T1;
  }
  Near -= std::fabs(Near) * SlabMargin;
  Far += std::fabs(Far) * SlabMargin;
  return Near <= Far;
}

std::array<float, 3> inverse(const std::array<float, 3> &D) {
  return {1.0f / D[0], 1.0f / D[1], 1.0f / D[2]};
}

/// The watertight test's shear: Kz is the dominant direction axis (the
/// first on ties), and Kx/Ky are swapped for a negative Kz direction to
/// preserve the winding.
RayShear computeShear(const std::array<float, 3> &Dir) {
  RayShear S;
  S.Kz = 0;
  for (int A = 1; A < 3; ++A)
    if (std::fabs(Dir[A]) > std::fabs(Dir[S.Kz]))
      S.Kz = A;
  S.Kx = (S.Kz + 1) % 3;
  S.Ky = (S.Kx + 1) % 3;
  if (Dir[S.Kz] < 0.0f)
    std::swap(S.Kx, S.Ky);
  S.Sx = Dir[S.Kx] / Dir[S.Kz];
  S.Sy = Dir[S.Ky] / Dir[S.Kz];
  S.Sz = 1.0f / Dir[S.Kz];
  return S;
}

/// Whether a point exactly on the ray-space edge From->To belongs to this
/// triangle. \p Sign is the sign of the determinant, so the same edge
/// shared by a consistently wound neighbour (traversed To->From) gets the
/// opposite answer.
bool ownsEdge(float FromX, float FromY, float ToX, float ToY, double Sign) {
  double Ex = (double(ToX) - double(FromX)) * Sign;
  double Ey = (double(ToY) - double(FromY)) * Sign;
  return Ey > 0.0 || (Ey == 0.0 && Ex > 0.0);
}

struct TriangleHit {
  float T;
  float B1, B2;
  bool PositiveDet;
};

bool intersectTriangle(const float *V, const std::array<float, 3> &Origin,
                       const RayShear &W, float TMin, float TMax,
                       TriangleHit &Hit) {
  float X[3], Y[3], Z[3];
  for (int K = 0; K < 3; ++K) {
    float Rel[3] = {V[K * 3] - Origin[0], V[K * 3 + 1] - Origin[1],
                    V[K * 3 + 2] - Origin[2]};
    X[K] = Rel[W.Kx] - W.Sx * Rel[W.Kz];
    Y[K] = Rel[W.Ky] - W.Sy * Rel[W.Kz];
    Z[K] = W.Sz * Rel[W.Kz];
  }
  // Products of floats are exact in double, so each edge function is a
  // single rounding of an exact difference and a shared edge evaluates to
  // exactly the negated value in the neighbouring triangle.
  double U = double(X[2]) * Y[1] - double(Y[2]) * X[1];
  double Vv = double(X[0]) * Y[2] - double(Y[0]) * X[2];
  double Ww = double(X[1]) * Y[0] - double(Y[1]) * X[0];
  if (!std::isfinite(U) || !std::isfinite(Vv) || !std::isfinite(Ww))
    return false;
  if ((U < 0.0 || Vv < 0.0 || Ww < 0.0) && (U > 0.0 || Vv > 0.0 || Ww > 0.0))
    return false;
  double Det = U + Vv + Ww;
  if (Det == 0.0)
    return false;
  double Sign = Det > 0.0 ? 1.0 : -1.0;
  // U is the edge function of edge 1->2, V of 2->0, W of 0->1.
  if (U == 0.0 && !ownsEdge(X[1], Y[1], X[2], Y[2], Sign))
    return false;
  if (Vv == 0.0 && !ownsEdge(X[2], Y[2], X[0], Y[0], Sign))
    return false;
  if (Ww == 0.0 && !ownsEdge(X[0], Y[0], X[1], Y[1], Sign))
    return false;
  double T = (U * Z[0] + Vv * Z[1] + Ww * Z[2]) / Det;
  float TF = float(T);
  if (!(TF >= TMin && TF <= TMax))
    return false;
  Hit.T = TF;
  Hit.B1 = float(Vv / Det);
  Hit.B2 = float(Ww / Det);
  Hit.PositiveDet = Det > 0.0;
  return true;
}

std::array<float, 3> transformPoint(const float *M,
                                    const std::array<float, 3> &P, double W) {
  std::array<float, 3> Out;
  for (int R = 0; R < 3; ++R)
    Out[R] = float(double(M[R * 4]) * P[0] + double(M[R * 4 + 1]) * P[1] +
                   double(M[R * 4 + 2]) * P[2] + double(M[R * 4 + 3]) * W);
  return Out;
}

bool hasNaN(const std::array<float, 3> &V) {
  return std::isnan(V[0]) || std::isnan(V[1]) || std::isnan(V[2]);
}

} // namespace

std::array<float, 12>
feme::raytracing::transpose3x4(const std::array<float, 12> &M) {
  std::array<float, 12> Out;
  for (int R = 0; R < 3; ++R)
    for (int C = 0; C < 4; ++C)
      Out[C * 3 + R] = M[R * 4 + C];
  return Out;
}

bool RayQuery::enterStructure(Structure &S, ArrayRef<uint8_t> Bytes,
                              StructureKind Kind) {
  S.StackDepth = 0;
  S.LeafCursor = S.LeafEnd = 0;
  // Header validation depends only on the header's bytes and the blob's
  // size. Rays enter the same few structures repeatedly, so each thread
  // remembers recently validated headers and compares their bytes instead
  // of rehashing them.
  struct ValidatedHeader {
    const uint8_t *Data = nullptr;
    size_t Size = 0;
    BlobHeader Header;
  };
  thread_local std::array<ValidatedHeader, 8> Validated;
  thread_local unsigned NextValidated = 0;
  const BlobHeader *Cached = nullptr;
  for (const ValidatedHeader &V : Validated)
    if (V.Data && V.Data == Bytes.data() && V.Size == Bytes.size() &&
        !std::memcmp(Bytes.data(), &V.Header, sizeof(BlobHeader))) {
      Cached = &V.Header;
      break;
    }
  BlobHeader Header;
  if (Cached) {
    Header = *Cached;
  } else {
    Expected<BlobHeader> H = validateBlob(Bytes, ValidationLevel::Header);
    if (!H) {
      consumeError(H.takeError());
      return false;
    }
    Header = *H;
    Validated[NextValidated++ % Validated.size()] = {Bytes.data(), Bytes.size(),
                                                     Header};
  }
  const BlobHeader *H = &Header;
  if (H->Kind != static_cast<uint32_t>(Kind) || H->NodeCount == 0)
    return false;
  S.Bytes = Bytes;
  S.Header = *H;
  S.Budget = H->NodeCount;
  S.Stack[0] = 0;
  S.StackT[0] = -Inf;
  S.StackDepth = 1;
  return true;
}

bool RayQuery::advanceToLeaf(Structure &S, const std::array<float, 3> &Origin,
                             const std::array<float, 3> &InvDir,
                             const std::array<float, 3> &Dir) {
  auto Abandon = [&S] {
    S.StackDepth = 0;
    S.LeafCursor = S.LeafEnd = 0;
    return false;
  };
  const BlobHeader &H = S.Header;
  while (S.StackDepth > 0) {
    --S.StackDepth;
    uint32_t Index = S.Stack[S.StackDepth];
    if (S.StackT[S.StackDepth] > TCurrent)
      continue;
    if (S.Budget == 0)
      return Abandon();
    --S.Budget;
    NodeRecord N;
    if (Index >= H.NodeCount ||
        !readAt(S.Bytes, H.NodesOffset + uint64_t(Index) * NodeRecordSize, N))
      return Abandon();
    if (Index == 0) {
      float Near, Far;
      if (!intersectBox(N.Min, N.Max, Origin, InvDir, Dir, Near, Far) ||
          Near > TCurrent || Far < WorldRay.TMin)
        continue;
    }
    if (N.PrimitiveCount != 0) {
      if (uint64_t(N.ChildOrFirst) + N.PrimitiveCount > H.RecordCount)
        return Abandon();
      S.LeafCursor = N.ChildOrFirst;
      S.LeafEnd = N.ChildOrFirst + N.PrimitiveCount;
      return true;
    }
    uint32_t C = N.ChildOrFirst;
    if (C <= Index || uint64_t(C) + 1 >= H.NodeCount)
      return Abandon();
    bool Hit[2];
    float Near[2];
    for (int K = 0; K < 2; ++K) {
      NodeRecord Child;
      if (!readAt(S.Bytes, H.NodesOffset + uint64_t(C + K) * NodeRecordSize,
                  Child))
        return Abandon();
      float Far;
      Hit[K] = intersectBox(Child.Min, Child.Max, Origin, InvDir, Dir, Near[K],
                            Far) &&
               Near[K] <= TCurrent && Far >= WorldRay.TMin;
    }
    // Push the farther child first so the nearer one (the first on ties)
    // is visited first.
    int First = Hit[1] && (!Hit[0] || Near[1] < Near[0]) ? 1 : 0;
    for (int K : {1 - First, First}) {
      if (!Hit[K])
        continue;
      if (S.StackDepth == StackSize)
        return Abandon();
      S.Stack[S.StackDepth] = C + K;
      S.StackT[S.StackDepth] = Near[K];
      ++S.StackDepth;
    }
  }
  return false;
}

void RayQuery::initialize(ArrayRef<uint8_t> TopLevel, const AddressResolver *R,
                          uint32_t RayFlagsIn, uint32_t CullMask,
                          const Ray &WorldRayIn, bool AllowOpacityMicromaps) {
  Resolver = R;
  AllowOmm = AllowOpacityMicromaps;
  InstanceUsesOmm = OmmTwoState = false;
  OmmCacheValid = false;
  OmmCacheAddress = 0;
  Flags = RayFlagsIn;
  Mask = CullMask & 0xFF;
  WorldRay = WorldRayIn;
  TCurrent = WorldRay.TMax;
  Done = true;
  CandidatePending = false;
  InInstance = false;
  Committed = CommittedStatus::Nothing;
  CandType = CandidateType::NonOpaqueTriangle;
  Candidate = HitState();
  CommittedHit = HitState();
  // With nothing committed, CommittedRayT() is the ray's TMax (DXR and Vulkan
  // agree; Vulkan CTS relies on it for the first procedural hit).
  CommittedHit.T = WorldRay.TMax;
  Top.StackDepth = Bottom.StackDepth = 0;
  Top.LeafCursor = Top.LeafEnd = Bottom.LeafCursor = Bottom.LeafEnd = 0;
  if (hasNaN(WorldRay.Origin) || hasNaN(WorldRay.Direction) ||
      std::isnan(WorldRay.TMin) || std::isnan(WorldRay.TMax) ||
      WorldRay.TMin < 0.0f || WorldRay.TMin > WorldRay.TMax)
    return;
  WorldInvDir = inverse(WorldRay.Direction);
  if (!enterStructure(Top, TopLevel, StructureKind::TopLevel))
    return;
  Done = false;
}

bool RayQuery::enterInstance(uint32_t RecordIndex) {
  const BlobHeader &H = Top.Header;
  InstanceRecord R;
  if (!readAt(Top.Bytes,
              H.RecordsOffset + uint64_t(RecordIndex) * InstanceRecordSize, R))
    return false;
  if (!((R.InstanceIdAndMask >> 24) & Mask) || R.BlasAddress == 0 ||
      (R.Flags & (InstanceSingular | RecordInactive)) || !Resolver)
    return false;
  float Near, Far;
  if (!intersectBox(R.WorldMin, R.WorldMax, WorldRay.Origin, WorldInvDir,
                    WorldRay.Direction, Near, Far) ||
      Near > TCurrent || Far < WorldRay.TMin)
    return false;
  if (!enterStructure(Bottom,
                      Resolver->resolveAccelerationStructure(R.BlasAddress),
                      StructureKind::BottomLevel))
    return false;
  uint32_t PrimType = Bottom.Header.PrimType;
  if ((PrimType == static_cast<uint32_t>(PrimitiveType::Triangles) &&
       (Flags & RayFlagSkipTriangles)) ||
      (PrimType == static_cast<uint32_t>(PrimitiveType::AABBs) &&
       (Flags & RayFlagSkipProceduralPrimitives))) {
    Bottom.StackDepth = 0;
    return false;
  }
  ObjOrigin = transformPoint(R.WorldToObject, WorldRay.Origin, 1.0);
  ObjDir = transformPoint(R.WorldToObject, WorldRay.Direction, 0.0);
  ObjInvDir = inverse(ObjDir);
  ObjShear = computeShear(ObjDir);
  InstanceState = HitState();
  InstanceState.InstanceIndex = R.InstanceIndex;
  InstanceState.InstanceId = R.InstanceIdAndMask & 0xFFFFFF;
  InstanceState.SbtRecordOffset = R.SbtOffsetAndFlags & 0xFFFFFF;
  InstanceState.InstanceFlags = R.SbtOffsetAndFlags >> 24;
  InstanceUsesOmm = AllowOmm && Bottom.Header.OmmOffset != 0 &&
                    !(InstanceState.InstanceFlags & InstanceDisableOmms);
  OmmTwoState = (Flags & RayFlagForceOpacityMicromap2State) ||
                (InstanceState.InstanceFlags & InstanceForceOmm2State);
  InstanceState.ObjectRayOrigin = ObjOrigin;
  InstanceState.ObjectRayDirection = ObjDir;
  std::copy(std::begin(R.ObjectToWorld), std::end(R.ObjectToWorld),
            InstanceState.ObjectToWorld.begin());
  std::copy(std::begin(R.WorldToObject), std::end(R.WorldToObject),
            InstanceState.WorldToObject.begin());
  InInstance = true;
  return true;
}

void RayQuery::commitCandidate() {
  CommittedHit = Candidate;
  TCurrent = Candidate.T;
  if (Flags & RayFlagAcceptFirstHitAndEndSearch) {
    Done = true;
    CandidatePending = false;
  }
}

std::optional<uint32_t> RayQuery::getOmmState(uint32_t RecordIndex,
                                              const PrimitiveRecord &R,
                                              const std::array<float, 2> &B) {
  const BlobHeader &H = Bottom.Header;
  uint32_t Index;
  if (!readAt(Bottom.Bytes,
              getOmmIndicesOffset(H) + uint64_t(RecordIndex) * sizeof(uint32_t),
              Index))
    return std::nullopt;
  int32_t Special = int32_t(Index);
  if (Special < 0 && Special >= OmmSpecialFullyUnknownOpaque)
    return ~Index;
  uint64_t Address;
  if (!readAt(Bottom.Bytes, H.OmmOffset + uint64_t(R.GeometryIndex) * 8,
              Address) ||
      Address == 0 || !Resolver)
    return std::nullopt;
  if (!OmmCacheValid || OmmCacheAddress != Address) {
    OmmCacheAddress = Address;
    OmmCacheBytes = Resolver->resolveAccelerationStructure(Address);
    Expected<OmmArrayHeader> Header =
        validateOmmArray(OmmCacheBytes, /*Full=*/false);
    OmmCacheValid = bool(Header);
    if (Header)
      OmmCacheHeader = *Header;
    else
      consumeError(Header.takeError());
  }
  // An invalid array is cached too, as invalid, until the address changes.
  if (!OmmCacheValid)
    return std::nullopt;
  return lookupOmmState(OmmCacheBytes, OmmCacheHeader, Index, B[0], B[1]);
}

bool RayQuery::testPrimitive(uint32_t RecordIndex) {
  const BlobHeader &H = Bottom.Header;
  PrimitiveRecord R;
  if (!readAt(Bottom.Bytes,
              H.RecordsOffset + uint64_t(RecordIndex) * PrimitiveRecordSize,
              R)) {
    Bottom.StackDepth = 0;
    Bottom.LeafCursor = Bottom.LeafEnd = 0;
    return false;
  }
  if (R.Flags & RecordInactive)
    return false;
  uint32_t InstFlags = InstanceState.InstanceFlags;
  // Applies the instance and ray overrides to a base opacity.
  auto Override = [&](bool Opaque) {
    if (InstFlags & InstanceForceOpaque)
      Opaque = true;
    else if (InstFlags & InstanceForceNonOpaque)
      Opaque = false;
    if (Flags & RayFlagForceOpaque)
      Opaque = true;
    else if (Flags & RayFlagForceNonOpaque)
      Opaque = false;
    return Opaque;
  };
  auto Culled = [&](bool Opaque) {
    return (Opaque && (Flags & RayFlagCullOpaque)) ||
           (!Opaque && (Flags & RayFlagCullNonOpaque));
  };

  bool IsTriangle =
      H.PrimType == static_cast<uint32_t>(PrimitiveType::Triangles);
  GeometryRecord G;
  // An OMM triangle is classified only after the intersection.
  bool OmmTriangle = IsTriangle && InstanceUsesOmm &&
                     R.GeometryIndex < H.GeometryCount &&
                     readAt(Bottom.Bytes,
                            H.GeometriesOffset +
                                uint64_t(R.GeometryIndex) * GeometryRecordSize,
                            G) &&
                     (G.OmmFlags & GeometryHasOmm);
  bool Opaque = Override(R.Flags & GeometryOpaque);
  if (!OmmTriangle && Culled(Opaque))
    return false;
  if (IsTriangle) {
    TriangleHit Hit;
    if (!intersectTriangle(R.Data, ObjOrigin, ObjShear, WorldRay.TMin, TCurrent,
                           Hit))
      return false;
    // With the default winding a triangle is front facing when its vertices
    // appear clockwise from the ray origin, so its geometric normal
    // cross(v1 - v0, v2 - v0) points against the ray (positive determinant
    // here). Stock WARP agrees (W5 row F3).
    bool Front = Hit.PositiveDet;
    if (InstFlags & InstanceTriangleFrontCounterClockwise)
      Front = !Front;
    if (!(InstFlags & InstanceTriangleCullDisable) &&
        (((Flags & RayFlagCullBackFacingTriangles) && !Front) ||
         ((Flags & RayFlagCullFrontFacingTriangles) && Front)))
      return false;
    if (OmmTriangle) {
      std::optional<uint32_t> State =
          getOmmState(RecordIndex, R, {Hit.B1, Hit.B2});
      if (State) {
        uint32_t Reduced = OmmTwoState ? *State & 1 : *State;
        if (Reduced == OmmTransparent)
          return false;
        Opaque = Override(Reduced == OmmOpaque);
      }
      if (Culled(Opaque))
        return false;
    }
    Candidate = InstanceState;
    Candidate.T = Hit.T;
    Candidate.Barycentrics = {Hit.B1, Hit.B2};
    Candidate.FrontFace = Front;
    Candidate.HitKind =
        Front ? HitKindTriangleFrontFace : HitKindTriangleBackFace;
    for (int K = 0; K < 3; ++K)
      Candidate.Positions[K] = {R.Data[K * 3], R.Data[K * 3 + 1],
                                R.Data[K * 3 + 2]};
  } else {
    float Near, Far;
    if (!intersectBox(R.Data, R.Data + 3, ObjOrigin, ObjInvDir, ObjDir, Near,
                      Far) ||
        Near > TCurrent || Far < WorldRay.TMin)
      return false;
    Candidate = InstanceState;
    Candidate.T = TCurrent;
  }
  Candidate.Opaque = Opaque;
  Candidate.GeometryIndex = R.GeometryIndex;
  Candidate.PrimitiveIndex = R.PrimitiveIndex;
  Candidate.GeometryFlags = R.Flags & GeometryKnownFlags;

  if (!IsTriangle) {
    CandType = CandidateType::ProceduralPrimitive;
    return true;
  }
  if (!Opaque) {
    CandType = CandidateType::NonOpaqueTriangle;
    return true;
  }
  Committed = CommittedStatus::TriangleHit;
  commitCandidate();
  return false;
}

bool RayQuery::proceed() {
  CandidatePending = false;
  while (!Done) {
    if (InInstance) {
      if (Bottom.LeafCursor < Bottom.LeafEnd) {
        if (testPrimitive(Bottom.LeafCursor++)) {
          CandidatePending = true;
          return true;
        }
        continue;
      }
      if (!advanceToLeaf(Bottom, ObjOrigin, ObjInvDir, ObjDir))
        InInstance = false;
      continue;
    }
    if (Top.LeafCursor < Top.LeafEnd) {
      enterInstance(Top.LeafCursor++);
      continue;
    }
    if (!advanceToLeaf(Top, WorldRay.Origin, WorldInvDir, WorldRay.Direction))
      Done = true;
  }
  return false;
}

void RayQuery::commitNonOpaqueTriangleHit() {
  if (!CandidatePending || Done || CandType != CandidateType::NonOpaqueTriangle)
    return;
  Committed = CommittedStatus::TriangleHit;
  commitCandidate();
}

void RayQuery::commitProceduralPrimitiveHit(float T) {
  if (!CandidatePending || Done ||
      CandType != CandidateType::ProceduralPrimitive ||
      !(T >= WorldRay.TMin && T <= TCurrent))
    return;
  Candidate.T = T;
  Committed = CommittedStatus::ProceduralPrimitiveHit;
  commitCandidate();
}

void RayQuery::abort() {
  Done = true;
  CandidatePending = false;
}

TraceCallbacks::~TraceCallbacks() = default;

bool HitReporter::reportHit(float T, uint32_t HitKind) {
  if (Query.isFinished() ||
      Query.getCandidateType() != CandidateType::ProceduralPrimitive ||
      !(T >= Query.getWorldRay().TMin && T <= Query.getCurrentT()))
    return false;
  HitState &Candidate = Query.getCandidate();
  Candidate.T = T;
  Candidate.HitKind = HitKind;
  AnyHitResult Result = AnyHitResult::Accept;
  if (!Candidate.Opaque)
    Result = Callbacks.anyHit(Query, Candidate);
  if (Result == AnyHitResult::Ignore)
    return false;
  Query.commitProceduralPrimitiveHit(T);
  if (Result == AnyHitResult::AcceptAndEndSearch)
    Query.abort();
  return true;
}

void feme::raytracing::traceRay(RayQuery &Query, TraceCallbacks &Callbacks) {
  while (Query.proceed()) {
    if (Query.getCandidateType() == CandidateType::NonOpaqueTriangle) {
      AnyHitResult Result = Callbacks.anyHit(Query, Query.getCandidate());
      if (Result == AnyHitResult::Ignore)
        continue;
      Query.commitNonOpaqueTriangleHit();
      if (Result == AnyHitResult::AcceptAndEndSearch)
        Query.abort();
      continue;
    }
    HitReporter Reporter(Query, Callbacks);
    Callbacks.intersection(Query, Reporter);
  }
}
