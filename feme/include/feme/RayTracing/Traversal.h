//===- Traversal.h - Ray traversal of acceleration structures ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The traversal kernel: a re-entrant ray-query state machine (D3D12
// RayQuery, SPV_KHR_ray_query) plus a callback-driven traversal for ray
// tracing pipelines (TraceRay / OpTraceRayKHR) built on it.
//
// Semantics shared by both APIs:
//  - Triangles use a watertight test (Woop, Benthin and Wald 2013): the
//    vertices are sheared into a ray space where the ray is +Z, and edge
//    functions are evaluated in double precision from float inputs (exact
//    products), so the shared edge of two triangles yields exactly negated
//    edge values. Edges and vertices on which the ray lands exactly are
//    owned by one triangle using a top-left style rule, so rays through
//    shared edges and closed-fan vertices are neither missed nor
//    double-hit. A zero determinant (degenerate or edge-on) never hits.
//  - Facing is determined in object space: with the default winding, a
//    triangle is front-facing when dot(cross(v1 - v0, v2 - v0), dir) < 0,
//    i.e. its right-handed geometric normal points back toward the ray
//    origin (clockwise as seen from the origin in a left-handed system, as
//    in DXR and Vulkan). InstanceTriangleFrontCounterClockwise flips it.
//  - Opacity: the geometry OPAQUE flag, overridden by the instance
//    FORCE_OPAQUE / FORCE_NON_OPAQUE flags, overridden by the ray
//    OPAQUE / NO_OPAQUE flags; CULL_OPAQUE / CULL_NON_OPAQUE then cull by
//    the result (triangles and AABBs). CULL_BACK / CULL_FRONT apply to
//    triangles unless the instance has TRIANGLE_CULL_DISABLE.
//  - Opacity micromaps (when allowed): for a triangle of an OMM geometry
//    in an instance without DISABLE_OMMS the geometry OPAQUE flag is
//    ignored; after the intersection the OMM state at the hit's
//    barycentrics (reduced to its low bit in 2-state mode: ray or instance
//    FORCE_OMM_2_STATE) classifies it: transparent is no candidate, opaque
//    is opaque, unknown is non-opaque. The instance and ray FORCE_OPAQUE /
//    FORCE_NON_OPAQUE flags and the CULL_OPAQUE / CULL_NON_OPAQUE culls
//    then apply as above, so a transparent micro-triangle can never hit.
//    A triangle whose OMM entry is missing or invalid (unresolvable array,
//    index out of range, invalid entry) keeps its geometry opacity.
//  - An instance is visited only if (InstanceMask & CullMask) != 0, its
//    BLAS address is non-zero, its transform is invertible and its BLAS
//    resolves to a valid bottom-level blob; otherwise it is skipped.
//  - A candidate is generated only if Tmin <= t <= Tcurrent, where
//    Tcurrent is Tmax until a hit is committed and then the committed t.
//    AABB candidates are generated when the ray's slab interval overlaps
//    [Tmin, Tcurrent].
//
// Deterministic order and tie-breaking: TLAS then BLAS nodes are visited
// depth first, nearer child first (by slab entry distance; the first child
// wins ties), leaf records in stored order. Because the range check is
// inclusive, a later candidate at exactly the committed t may still be
// generated and, if committed, replaces the earlier hit. No primitive is
// ever split or duplicated, so any-hit runs at most once per primitive and
// ray (NO_DUPLICATE_ANYHIT is satisfied for every geometry).
//
// Corruption safety: the TLAS and every resolved BLAS are header-validated
// on entry, every node/record access is bounds checked, children must have
// larger indices than their parent, and each structure's traversal visits
// at most NodeCount nodes; violating structures are abandoned.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_RAYTRACING_TRAVERSAL_H
#define FEME_RAYTRACING_TRAVERSAL_H

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/OpacityMicromap.h"

#include "llvm/ADT/ArrayRef.h"

#include <array>
#include <cstdint>
#include <optional>

namespace feme::raytracing {

/// Ray flags; identical values in D3D12 RAY_FLAG and SPIR-V RayFlags.
enum RayFlags : uint32_t {
  RayFlagNone = 0,
  RayFlagForceOpaque = 0x1,
  RayFlagForceNonOpaque = 0x2,
  RayFlagAcceptFirstHitAndEndSearch = 0x4,
  RayFlagSkipClosestHitShader = 0x8,
  RayFlagCullBackFacingTriangles = 0x10,
  RayFlagCullFrontFacingTriangles = 0x20,
  RayFlagCullOpaque = 0x40,
  RayFlagCullNonOpaque = 0x80,
  RayFlagSkipTriangles = 0x100,
  RayFlagSkipProceduralPrimitives = 0x200,
  /// D3D12 RAY_FLAG_FORCE_OMM_2_STATE / SPIR-V
  /// ForceOpacityMicromap2StateEXT.
  RayFlagForceOpacityMicromap2State = 0x400,
};

/// HitKind values for triangle hits (D3D HIT_KIND_TRIANGLE_*_FACE,
/// SPIR-V HitKind{Front,Back}FacingTriangleKHR).
constexpr uint32_t HitKindTriangleFrontFace = 0xFE;
constexpr uint32_t HitKindTriangleBackFace = 0xFF;

/// Values match D3D COMMITTED_STATUS and SPIR-V
/// RayQueryCommittedIntersectionType.
enum class CommittedStatus : uint32_t {
  Nothing = 0,
  TriangleHit = 1,
  ProceduralPrimitiveHit = 2,
};

/// Values match D3D CANDIDATE_TYPE and SPIR-V
/// RayQueryCandidateIntersectionType.
enum class CandidateType : uint32_t {
  NonOpaqueTriangle = 0,
  ProceduralPrimitive = 1,
};

struct Ray {
  std::array<float, 3> Origin = {};
  float TMin = 0.0f;
  std::array<float, 3> Direction = {};
  float TMax = 0.0f;
};

/// Everything a shader can query about a candidate or committed hit.
struct HitState {
  float T = 0.0f;
  /// Barycentrics: weights of vertex 1 and vertex 2 (triangles).
  std::array<float, 2> Barycentrics = {};
  bool FrontFace = false;
  bool Opaque = false;
  uint32_t HitKind = 0;
  uint32_t InstanceIndex = 0;
  /// The 24-bit InstanceID / instanceCustomIndex.
  uint32_t InstanceId = 0;
  /// The 24-bit InstanceContributionToHitGroupIndex /
  /// instanceShaderBindingTableRecordOffset.
  uint32_t SbtRecordOffset = 0;
  uint32_t InstanceFlags = 0;
  uint32_t GeometryIndex = 0;
  uint32_t PrimitiveIndex = 0;
  uint32_t GeometryFlags = 0;
  std::array<float, 3> ObjectRayOrigin = {};
  std::array<float, 3> ObjectRayDirection = {};
  /// 3x4 row-major; use transpose3x4 for the 4x3 forms.
  std::array<float, 12> ObjectToWorld = {};
  std::array<float, 12> WorldToObject = {};
  /// Triangle vertices in object space (after the geometry transform), in
  /// application order: the position-fetch values.
  std::array<std::array<float, 3>, 3> Positions = {};
};

namespace detail {
/// The per-ray shear of the watertight triangle test.
struct RayShear {
  int Kx = 0, Ky = 1, Kz = 2;
  float Sx = 0.0f, Sy = 0.0f, Sz = 0.0f;
};
} // namespace detail

/// Returns the 4x3 (column-major 3x4) form of a 3x4 row-major matrix.
std::array<float, 12> transpose3x4(const std::array<float, 12> &M);

/// A re-entrant ray query. The TLAS bytes and the resolver must outlive
/// the query; the object itself holds the entire traversal state, so it
/// can be suspended at any candidate and resumed with proceed().
class RayQuery {
public:
  static constexpr unsigned StackSize = 2 * MaxTreeDepth + 2;

  /// TraceRayInline / OpRayQueryInitializeKHR. A TLAS that fails header
  /// validation, a ray with NaN components, or TMin > TMax (or TMin < 0)
  /// gives a query with no candidates and no committed hit.
  /// \p AllowOpacityMicromaps is the D3D12 pipeline / ray-query
  /// ALLOW_OPACITY_MICROMAPS opt-in; without it OMMs are ignored (the APIs
  /// leave meeting one undefined).
  void initialize(llvm::ArrayRef<uint8_t> TopLevel,
                  const AddressResolver *Resolver, uint32_t RayFlags,
                  uint32_t CullMask, const Ray &WorldRay,
                  bool AllowOpacityMicromaps = false);

  /// Advances to the next candidate that needs a decision (a non-opaque
  /// triangle or a procedural primitive). Opaque triangles are committed
  /// internally. Returns false when traversal has finished.
  bool proceed();
  /// Commits the current non-opaque triangle candidate.
  void commitNonOpaqueTriangleHit();
  /// Commits the current procedural candidate at \p T; ignored unless
  /// TMin <= T <= the current T.
  void commitProceduralPrimitiveHit(float T);
  /// Ends traversal; the committed hit is kept.
  void abort();

  CommittedStatus getCommittedStatus() const { return Committed; }
  CandidateType getCandidateType() const { return CandType; }
  const HitState &getCommitted() const { return CommittedHit; }
  const HitState &getCandidate() const { return Candidate; }
  HitState &getCandidate() { return Candidate; }
  uint32_t getRayFlags() const { return Flags; }
  uint32_t getCullMask() const { return Mask; }
  const Ray &getWorldRay() const { return WorldRay; }
  /// RayTCurrent: the committed t, or TMax when nothing is committed.
  float getCurrentT() const { return TCurrent; }
  bool isFinished() const { return Done; }

private:
  struct Structure {
    llvm::ArrayRef<uint8_t> Bytes;
    BlobHeader Header;
    uint32_t Stack[StackSize];
    float StackT[StackSize];
    unsigned StackDepth;
    uint64_t Budget;
    uint32_t LeafCursor;
    uint32_t LeafEnd;
  };

  bool enterStructure(Structure &S, llvm::ArrayRef<uint8_t> Bytes,
                      StructureKind Kind);
  /// Pops nodes until a leaf with records is reached; returns false when
  /// the structure is exhausted (or abandoned as corrupt).
  bool advanceToLeaf(Structure &S, const std::array<float, 3> &Origin,
                     const std::array<float, 3> &InvDir,
                     const std::array<float, 3> &Dir);
  bool enterInstance(uint32_t RecordIndex);
  /// The OMM state of BLAS record \p RecordIndex at barycentrics \p B, or
  /// std::nullopt when the triangle has no usable OMM.
  std::optional<uint32_t> getOmmState(uint32_t RecordIndex,
                                      const PrimitiveRecord &R,
                                      const std::array<float, 2> &B);
  /// Tests one BLAS record; returns true if it produced a candidate.
  bool testPrimitive(uint32_t RecordIndex);
  void commitCandidate();

  const AddressResolver *Resolver = nullptr;
  uint32_t Flags = 0;
  uint32_t Mask = 0;
  Ray WorldRay;
  float TCurrent = 0.0f;
  bool Done = true;
  bool CandidatePending = false;
  bool InInstance = false;
  bool AllowOmm = false;
  /// Whether the current instance evaluates OMMs, and in 2-state mode.
  bool InstanceUsesOmm = false;
  bool OmmTwoState = false;
  /// The last resolved OMM array.
  uint64_t OmmCacheAddress = 0;
  llvm::ArrayRef<uint8_t> OmmCacheBytes;
  OmmArrayHeader OmmCacheHeader = {};
  bool OmmCacheValid = false;
  CommittedStatus Committed = CommittedStatus::Nothing;
  CandidateType CandType = CandidateType::NonOpaqueTriangle;
  HitState Candidate;
  HitState CommittedHit;
  Structure Top;
  Structure Bottom;
  std::array<float, 3> WorldInvDir = {};
  std::array<float, 3> ObjOrigin = {};
  std::array<float, 3> ObjDir = {};
  std::array<float, 3> ObjInvDir = {};
  detail::RayShear ObjShear;
  /// The fields of the current instance copied into each candidate.
  HitState InstanceState;
};

enum class AnyHitResult { Ignore, Accept, AcceptAndEndSearch };

class TraceCallbacks;

/// Handed to the intersection callback; ReportHit / OpReportIntersectionKHR.
class HitReporter {
public:
  HitReporter(RayQuery &Query, TraceCallbacks &Callbacks)
      : Query(Query), Callbacks(Callbacks) {}
  /// Reports a procedural hit at \p T with \p HitKind. Out-of-range hits
  /// are ignored; non-opaque hits run any-hit. Returns true if the hit was
  /// committed.
  bool reportHit(float T, uint32_t HitKind);
  /// True once a committed hit ended the search (any-hit accepted and
  /// ended, or ACCEPT_FIRST_HIT_AND_END_SEARCH): the intersection shader
  /// must return.
  bool shouldTerminate() const { return Query.isFinished(); }

private:
  RayQuery &Query;
  TraceCallbacks &Callbacks;
};

class TraceCallbacks {
public:
  virtual ~TraceCallbacks();
  /// Any-hit for a non-opaque triangle candidate or a non-opaque
  /// procedural hit being reported (Candidate.T / HitKind are the
  /// reported values).
  virtual AnyHitResult anyHit(const RayQuery &Query,
                              const HitState &Candidate) = 0;
  /// Intersection shader for a procedural candidate; report hits through
  /// \p Reporter.
  virtual void intersection(const RayQuery &Query, HitReporter &Reporter) = 0;
};

/// Pipeline traversal (TraceRay): drives \p Query to completion invoking
/// \p Callbacks. Afterwards the query's committed state selects the
/// closest-hit or miss shader.
void traceRay(RayQuery &Query, TraceCallbacks &Callbacks);

} // namespace feme::raytracing

#endif // FEME_RAYTRACING_TRAVERSAL_H
