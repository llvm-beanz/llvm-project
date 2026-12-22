//===- Executor.cpp - Host side of compiled ray tracing -------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/RayTracing/Executor.h"

#include "llvm/ADT/bit.h"
#include "llvm/Support/ThreadPool.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>

using namespace llvm;
using namespace feme::raytracing;
using namespace feme::cpu;

namespace {

// Every FemeRayContext::Host points at the RayQueryHost the query thunks
// read.
using HostBase = RayQueryHost;

// The layout of one lane's opaque query state. The magic distinguishes an
// initialized query from fresh stack memory for getters called before
// TraceRayInline.
struct QueryState {
  static constexpr uint64_t Magic = 0x5952455551594152ull; // "RAYQUERY"
  uint64_t Tag;
  RayQuery Query;
};

static_assert(sizeof(QueryState) <= FemeRayQueryStateSize,
              "RayQuery outgrew FemeRayQueryStateSize");
static_assert(alignof(QueryState) <= FemeRayQueryStateAlign,
              "RayQuery needs more than FemeRayQueryStateAlign");
static_assert(std::is_trivially_destructible_v<RayQuery>,
              "query state is reinitialized without destruction");

RayQuery *getQuery(void *State) {
  auto *S = static_cast<QueryState *>(State);
  return S->Tag == QueryState::Magic ? &S->Query : nullptr;
}

uint32_t floatBits(float F) { return bit_cast<uint32_t>(F); }

template <size_t N>
uint32_t element(const std::array<float, N> &A, uint32_t Index) {
  return Index < N ? floatBits(A[Index]) : 0;
}

// The raw 32 bits of \p Field / \p Index (floats as their bit pattern).
uint32_t getQueryField(const RayQuery &Q, uint32_t Field, uint32_t Index) {
  switch (static_cast<RayQueryField>(Field)) {
  case RayQueryField::CommittedStatus:
    return static_cast<uint32_t>(Q.getCommittedStatus());
  case RayQueryField::CandidateType:
    return static_cast<uint32_t>(Q.getCandidateType());
  case RayQueryField::RayFlags:
    return Q.getRayFlags();
  case RayQueryField::CullMask:
    return Q.getCullMask();
  case RayQueryField::WorldRayOrigin:
    return element(Q.getWorldRay().Origin, Index);
  case RayQueryField::WorldRayDirection:
    return element(Q.getWorldRay().Direction, Index);
  case RayQueryField::RayTMin:
    return floatBits(Q.getWorldRay().TMin);
  default:
    break;
  }
  uint32_t Candidate = static_cast<uint32_t>(RayQueryField::Candidate);
  const HitState &H = (Field & Candidate) ? Q.getCandidate() : Q.getCommitted();
  switch (static_cast<RayQueryField>(Field & ~Candidate)) {
  case RayQueryField::T:
    return floatBits(H.T);
  case RayQueryField::Barycentrics:
    return element(H.Barycentrics, Index);
  case RayQueryField::FrontFace:
    return H.FrontFace;
  case RayQueryField::InstanceIndex:
    return H.InstanceIndex;
  case RayQueryField::InstanceId:
    return H.InstanceId;
  case RayQueryField::SbtRecordOffset:
    return H.SbtRecordOffset;
  case RayQueryField::GeometryIndex:
    return H.GeometryIndex;
  case RayQueryField::PrimitiveIndex:
    return H.PrimitiveIndex;
  case RayQueryField::ObjectRayOrigin:
    return element(H.ObjectRayOrigin, Index);
  case RayQueryField::ObjectRayDirection:
    return element(H.ObjectRayDirection, Index);
  case RayQueryField::ObjectToWorld:
    return element(H.ObjectToWorld, Index);
  case RayQueryField::WorldToObject:
    return element(H.WorldToObject, Index);
  case RayQueryField::TrianglePositions:
    return Index < 9 ? floatBits(H.Positions[Index / 3][Index % 3]) : 0;
  case RayQueryField::NonOpaque:
    return !H.Opaque;
  case RayQueryField::HitKind:
    return H.HitKind;
  default:
    return 0;
  }
}

const RayQueryHost &getHost(const FemeRayContext *Ctx) {
  return *static_cast<const RayQueryHost *>(Ctx->Host);
}

ArrayRef<uint8_t> resolveAS(const AddressResolver *Resolver, uint64_t AS) {
  if (!Resolver || !AS)
    return {};
  return Resolver->resolveAccelerationStructure(AS);
}

void queryInitialize(const FemeRayContext *Ctx, void *State, uint32_t Active,
                     uint64_t AS, uint32_t RayFlags, uint32_t CullMask,
                     float OriginX, float OriginY, float OriginZ, float TMin,
                     float DirectionX, float DirectionY, float DirectionZ,
                     float TMax) {
  if (!Active)
    return;
  auto *S = new (State) QueryState{QueryState::Magic, RayQuery()};
  const RayQueryHost &Host = getHost(Ctx);
  Ray R;
  R.Origin = {OriginX, OriginY, OriginZ};
  R.TMin = TMin;
  R.Direction = {DirectionX, DirectionY, DirectionZ};
  R.TMax = TMax;
  bool AllowOmm = (RayFlags & FemeRayQueryFlagAllowOpacityMicromaps) ||
                  ((RayFlags & FemeRayQueryFlagPreSM69) &&
                   Host.AllowPreSM69OpacityMicromaps);
  S->Query.initialize(resolveAS(Host.Resolver, AS), Host.Resolver,
                      RayFlags & ~(FemeRayQueryFlagAllowOpacityMicromaps |
                                   FemeRayQueryFlagPreSM69),
                      CullMask & 0xFF, R, AllowOmm);
}

uint32_t queryProceed(const FemeRayContext *, void *State, uint32_t Active) {
  if (!Active)
    return 0;
  RayQuery *Q = getQuery(State);
  return Q && Q->proceed();
}

void queryAbort(const FemeRayContext *, void *State, uint32_t Active) {
  if (!Active)
    return;
  if (RayQuery *Q = getQuery(State))
    Q->abort();
}

void queryCommitTriangle(const FemeRayContext *, void *State, uint32_t Active) {
  if (!Active)
    return;
  if (RayQuery *Q = getQuery(State))
    Q->commitNonOpaqueTriangleHit();
}

void queryCommitProcedural(const FemeRayContext *, void *State, uint32_t Active,
                           float T) {
  if (!Active)
    return;
  if (RayQuery *Q = getQuery(State))
    Q->commitProceduralPrimitiveHit(T);
}

uint32_t queryGetU32(const FemeRayContext *, void *State, uint32_t Active,
                     uint32_t Field, uint32_t Index) {
  if (!Active)
    return 0;
  RayQuery *Q = getQuery(State);
  return Q ? getQueryField(*Q, Field, Index) : 0;
}

float queryGetF32(const FemeRayContext *Ctx, void *State, uint32_t Active,
                  uint32_t Field, uint32_t Index) {
  return bit_cast<float>(queryGetU32(Ctx, State, Active, Field, Index));
}

template <size_t N> void copyFloats(float *Dst, const std::array<float, N> &A) {
  std::copy(A.begin(), A.end(), Dst);
}

// The ray half of a hit object: everything a miss also defines.
void fillHitObjectRay(FemeHitObject &H, HitObjectKind Kind, uint32_t RayFlags,
                      uint32_t CullMask, const Ray &R, float TCurrent) {
  std::memset(&H, 0, sizeof(H));
  H.Kind = static_cast<uint32_t>(Kind);
  H.RayFlags = RayFlags;
  H.CullMask = CullMask;
  H.RayTMin = R.TMin;
  H.RayTCurrent = TCurrent;
  copyFloats(H.WorldRayOrigin, R.Origin);
  copyFloats(H.WorldRayDirection, R.Direction);
  // A miss has no instance, so its object-space ray is the world ray.
  copyFloats(H.ObjectRayOrigin, R.Origin);
  copyFloats(H.ObjectRayDirection, R.Direction);
}

// The hit half: \p Attributes (\p AttributeSize bytes, at most the hit
// object's 32) for a procedural hit, the barycentrics for a triangle.
void fillHitObjectHit(FemeHitObject &H, const HitState &Hit, bool Triangle,
                      const void *Attributes, uint32_t AttributeSize) {
  H.RayTCurrent = Hit.T;
  copyFloats(H.ObjectRayOrigin, Hit.ObjectRayOrigin);
  copyFloats(H.ObjectRayDirection, Hit.ObjectRayDirection);
  copyFloats(H.ObjectToWorld, Hit.ObjectToWorld);
  copyFloats(H.WorldToObject, Hit.WorldToObject);
  H.GeometryIndex = Hit.GeometryIndex;
  H.InstanceIndex = Hit.InstanceIndex;
  H.PrimitiveIndex = Hit.PrimitiveIndex;
  H.InstanceId = Hit.InstanceId;
  H.HitKind = Hit.HitKind;
  for (unsigned V = 0; V != 3; ++V)
    std::copy(Hit.Positions[V].begin(), Hit.Positions[V].end(),
              H.TrianglePositions + V * 3);
  if (Triangle) {
    std::memcpy(H.Attributes, Hit.Barycentrics.data(),
                sizeof(Hit.Barycentrics));
  } else if (Attributes) {
    std::memcpy(H.Attributes, Attributes,
                std::min<uint32_t>(AttributeSize, sizeof(H.Attributes)));
  }
}

// `HitObject::FromRayQuery[WithAttrs]`: nothing committed gives a NOP; a
// hit gets shader table index 0 until `SetShaderTableIndex`.
void hitObjectFromQuery(const FemeRayContext *, void *State, FemeHitObject *Out,
                        uint32_t HitKind, const void *Attributes,
                        uint32_t AttributeSize) {
  std::memset(Out, 0, sizeof(*Out));
  RayQuery *Q = getQuery(State);
  if (!Q || Q->getCommittedStatus() == CommittedStatus::Nothing)
    return;
  bool Triangle = Q->getCommittedStatus() == CommittedStatus::TriangleHit;
  fillHitObjectRay(*Out, HitObjectKind::Hit, Q->getRayFlags(), Q->getCullMask(),
                   Q->getWorldRay(), Q->getCurrentT());
  Out->Kind |= FEME_HIT_OBJECT_NO_SHADER_TABLE_INDEX;
  fillHitObjectHit(*Out, Q->getCommitted(), Triangle, Attributes,
                   AttributeSize);
  if (!Triangle)
    Out->HitKind = HitKind;
}

void initQueryTable(FemeRayContext &Ctx, const RayQueryHost *Host) {
  std::memset(&Ctx, 0, sizeof(Ctx));
  Ctx.AbiVersion = RayAbiVersion;
  Ctx.Size = sizeof(FemeRayContext);
  Ctx.Host = const_cast<RayQueryHost *>(Host);
  Ctx.QueryInitialize = queryInitialize;
  Ctx.QueryProceed = queryProceed;
  Ctx.QueryAbort = queryAbort;
  Ctx.QueryCommitTriangle = queryCommitTriangle;
  Ctx.QueryCommitProcedural = queryCommitProcedural;
  Ctx.QueryGetU32 = queryGetU32;
  Ctx.QueryGetF32 = queryGetF32;
  Ctx.HitObjectFromQuery = hitObjectFromQuery;
}

//===----------------------------------------------------------------------===//
// Pipeline execution
//===----------------------------------------------------------------------===//

constexpr uint32_t MaxAttributeBytes = 64;

struct TraceState;

// One invocation's host frame (`FemeRayStageArgs::HostFrame`).
struct Frame {
  TraceState *State;
  // TraceRay nesting: 0 for ray generation and its callables.
  uint32_t Depth;
  uint32_t CallDepth;
  uintptr_t StackBase;
  // Set for intersection stages: where ReportHit goes.
  class Callbacks *Reporting = nullptr;
  HitReporter *Reporter = nullptr;
};

struct TraceState : HostBase {
  const RayPipeline &Pipeline;
  const PreparedTrace &Trace;
  FemeRayContext Ctx;
  std::mutex ErrorMutex;
  bool HadError = false;
  std::string FirstError;

  TraceState(const RayPipeline &Pipeline, const PreparedTrace &Trace)
      : Pipeline(Pipeline), Trace(Trace) {
    Resolver = Trace.Resolver;
    AllowPreSM69OpacityMicromaps = Pipeline.AllowPreSM69OpacityMicromaps;
  }

  void fail(const Twine &Message) {
    std::lock_guard<std::mutex> Lock(ErrorMutex);
    if (HadError)
      return;
    HadError = true;
    FirstError = Message.str();
  }

  // The group and local data of record \p Index in \p Region, or nullptr
  // (and an error unless the record names no shader). A general group must
  // be of kind \p Expected unless either is `Any`.
  const RayShaderGroup *lookup(const ShaderTableRegion &Region, uint64_t Index,
                               const char *Kind, const void *&Data,
                               RayGeneralKind Expected = RayGeneralKind::Any) {
    uint64_t Offset = Index * Region.Stride;
    if (!Region.Base || (Region.Stride && Offset / Region.Stride != Index) ||
        Offset > Region.Size || Region.Size - Offset < Trace.RecordDataOffset) {
      fail(Twine(Kind) + " shader record " + Twine(Index) +
           " is outside the shader table");
      return nullptr;
    }
    const uint8_t *Record = Region.Base + Offset;
    std::optional<uint32_t> Group = Trace.Records->resolveShaderGroup(Record);
    if (!Group)
      return nullptr;
    if (*Group >= Pipeline.Groups.size()) {
      fail(Twine(Kind) + " shader record " + Twine(Index) +
           " names unknown shader group " + Twine(*Group));
      return nullptr;
    }
    const RayShaderGroup &G = Pipeline.Groups[*Group];
    if (Expected != RayGeneralKind::Any &&
        G.GeneralKind != RayGeneralKind::Any && G.GeneralKind != Expected) {
      fail(Twine(Kind) + " shader record " + Twine(Index) +
           " names a shader group of another kind");
      return nullptr;
    }
    Data = Record + Trace.RecordDataOffset;
    return &G;
  }

  bool checkStack(const Frame &F) {
    char Here;
    uintptr_t Addr = reinterpret_cast<uintptr_t>(&Here);
    uintptr_t Used =
        Addr > F.StackBase ? Addr - F.StackBase : F.StackBase - Addr;
    if (Used <= Pipeline.Limits.StackBudget)
      return true;
    fail("ray tracing exceeded the native stack budget of " +
         Twine(Pipeline.Limits.StackBudget) + " bytes");
    return false;
  }

  void initArgs(FemeRayStageArgs &Args, Frame &F, const void *Record,
                void *Payload, const void *Attributes,
                const FemeShaderResources *Resources) {
    std::memset(&Args, 0, sizeof(Args));
    Args.AbiVersion = RayAbiVersion;
    Args.Status = static_cast<uint32_t>(RayHitStatus::Accept);
    Args.Resources = Resources ? *Resources : Trace.Resources;
    Args.RayContext = &Ctx;
    Args.HostFrame = &F;
    Args.Payload = Payload;
    Args.Attributes = Attributes;
    Args.ShaderRecord = Record;
  }
};

void setRay(FemeRaySystemValues &SV, const RayQuery &Q) {
  const Ray &R = Q.getWorldRay();
  std::copy(R.Origin.begin(), R.Origin.end(), SV.WorldRayOrigin);
  std::copy(R.Direction.begin(), R.Direction.end(), SV.WorldRayDirection);
  SV.RayTMin = R.TMin;
  SV.RayTCurrent = Q.getCurrentT();
  SV.CullMask = Q.getCullMask();
}

void setHit(FemeRaySystemValues &SV, const HitState &H) {
  std::copy(H.ObjectRayOrigin.begin(), H.ObjectRayOrigin.end(),
            SV.ObjectRayOrigin);
  std::copy(H.ObjectRayDirection.begin(), H.ObjectRayDirection.end(),
            SV.ObjectRayDirection);
  SV.InstanceIndex = H.InstanceIndex;
  SV.InstanceId = H.InstanceId;
  SV.GeometryIndex = H.GeometryIndex;
  SV.PrimitiveIndex = H.PrimitiveIndex;
  SV.HitKind = H.HitKind;
  std::copy(H.ObjectToWorld.begin(), H.ObjectToWorld.end(), SV.ObjectToWorld);
  std::copy(H.WorldToObject.begin(), H.WorldToObject.end(), SV.WorldToObject);
  for (unsigned V = 0; V != 3; ++V)
    std::copy(H.Positions[V].begin(), H.Positions[V].end(),
              SV.TrianglePositions + V * 3);
}

// Any-hit and intersection dispatch for one TraceRay.
class Callbacks final : public TraceCallbacks {
public:
  Callbacks(Frame &Caller, const FemeRaySystemValues &Launch, void *Payload,
            uint32_t SbtOffset, uint32_t SbtStride)
      : Caller(Caller), Launch(Launch), Payload(Payload),
        SbtOffset(SbtOffset & 0xF), SbtStride(SbtStride & 0xF) {}

  const RayShaderGroup *hitGroup(const HitState &H, const void *&Data) {
    uint64_t Index = uint64_t(SbtOffset) +
                     uint64_t(H.GeometryIndex) * SbtStride +
                     (H.SbtRecordOffset & 0xFFFFFF);
    TraceState &S = *Caller.State;
    return S.lookup(S.Trace.HitGroup, Index, "hit group", Data);
  }

  AnyHitResult anyHit(const RayQuery &Query,
                      const HitState &Candidate) override {
    const void *Data = nullptr;
    const RayShaderGroup *G = hitGroup(Candidate, Data);
    if (!G || !G->AnyHit)
      return AnyHitResult::Accept;
    bool Triangle =
        Query.getCandidateType() == CandidateType::NonOpaqueTriangle;
    const void *Attributes =
        Triangle ? static_cast<const void *>(Candidate.Barycentrics.data())
                 : PendingAttributes;
    Frame F = Caller;
    F.Reporting = nullptr;
    F.Reporter = nullptr;
    FemeRayStageArgs Args;
    Caller.State->initArgs(Args, F, Data, Payload, Attributes,
                           G->AnyHitResources);
    Args.SystemValues = Launch;
    setRay(Args.SystemValues, Query);
    setHit(Args.SystemValues, Candidate);
    Args.SystemValues.RayTCurrent = Candidate.T;
    G->AnyHit(&Args);
    switch (static_cast<RayHitStatus>(Args.Status)) {
    case RayHitStatus::Ignore:
      return AnyHitResult::Ignore;
    case RayHitStatus::AcceptAndEndSearch:
      return AnyHitResult::AcceptAndEndSearch;
    default:
      return AnyHitResult::Accept;
    }
  }

  void intersection(const RayQuery &Query, HitReporter &Reporter) override {
    const void *Data = nullptr;
    const RayShaderGroup *G = hitGroup(Query.getCandidate(), Data);
    if (!G || !G->Intersection)
      return;
    Frame F = Caller;
    F.Reporting = this;
    F.Reporter = &Reporter;
    FemeRayStageArgs Args;
    Caller.State->initArgs(Args, F, Data, nullptr, nullptr,
                           G->IntersectionResources);
    Args.SystemValues = Launch;
    setRay(Args.SystemValues, Query);
    setHit(Args.SystemValues, Query.getCandidate());
    ActiveQuery = &Query;
    G->Intersection(&Args);
    ActiveQuery = nullptr;
  }

  uint32_t reportHit(FemeRayStageArgs &Args, HitReporter &Reporter, float T,
                     uint32_t HitKind, const void *Attributes,
                     uint32_t AttributeSize) {
    TraceState &S = *this->Caller.State;
    if (AttributeSize > S.Pipeline.Limits.MaxAttributeSize ||
        AttributeSize > MaxAttributeBytes) {
      S.fail("ReportHit attributes of " + Twine(AttributeSize) +
             " bytes exceed the pipeline's maximum");
      return 0;
    }
    std::memset(PendingAttributes, 0, sizeof(PendingAttributes));
    if (AttributeSize)
      std::memcpy(PendingAttributes, Attributes, AttributeSize);
    bool Accepted = Reporter.reportHit(T, HitKind);
    if (Accepted)
      std::memcpy(CommittedAttributes, PendingAttributes,
                  sizeof(CommittedAttributes));
    if (ActiveQuery)
      Args.SystemValues.RayTCurrent = ActiveQuery->getCurrentT();
    return (Accepted ? FEME_RAY_REPORT_HIT_ACCEPTED : 0) |
           (Reporter.shouldTerminate() ? FEME_RAY_REPORT_HIT_TERMINATE : 0);
  }

  Frame &Caller;
  const FemeRaySystemValues &Launch;
  void *Payload;
  uint32_t SbtOffset;
  uint32_t SbtStride;
  const RayQuery *ActiveQuery = nullptr;
  alignas(16) uint8_t PendingAttributes[MaxAttributeBytes] = {};
  alignas(16) uint8_t CommittedAttributes[MaxAttributeBytes] = {};
};

Frame &getFrame(FemeRayStageArgs *Caller) {
  return *static_cast<Frame *>(Caller->HostFrame);
}

// The checks every call that may run another closest-hit or miss stage
// makes first.
bool canRecurse(Frame &F, const char *What) {
  TraceState &S = *F.State;
  if (F.Depth >= S.Pipeline.Limits.MaxRecursionDepth) {
    S.fail(Twine(What) + " exceeds the pipeline's maximum recursion depth of " +
           Twine(S.Pipeline.Limits.MaxRecursionDepth));
    return false;
  }
  return S.checkStack(F);
}

// The system values every stage a ray reaches shares: the caller's launch
// index and size, and the incoming ray flags.
FemeRaySystemValues makeLaunch(const TraceState &S,
                               const FemeRayStageArgs &Caller,
                               uint32_t RayFlags) {
  FemeRaySystemValues Launch = {};
  Launch.IncomingRayFlags = RayFlags;
  if (S.Pipeline.IncomingRayFlagsIncludePipelineFlags)
    Launch.IncomingRayFlags |= S.Pipeline.RayFlags;
  std::copy(std::begin(Caller.SystemValues.LaunchIndex),
            std::end(Caller.SystemValues.LaunchIndex), Launch.LaunchIndex);
  std::copy(std::begin(Caller.SystemValues.LaunchSize),
            std::end(Caller.SystemValues.LaunchSize), Launch.LaunchSize);
  return Launch;
}

// Traverses one `TraceRay`/`HitObject::TraceRay`, running any-hit and
// intersection stages, and records the committed hit or miss in \p Out.
// Returns false (leaving a NOP) when the call is refused.
bool traceToHitObject(FemeRayStageArgs *Caller, FemeHitObject &Out, uint64_t AS,
                      uint32_t RayFlags, uint32_t CullMask, uint32_t SbtOffset,
                      uint32_t SbtStride, uint32_t MissIndex, const Ray &R,
                      void *Payload, const char *What) {
  std::memset(&Out, 0, sizeof(Out));
  Frame &F = getFrame(Caller);
  TraceState &S = *F.State;
  if (!canRecurse(F, What))
    return false;

  FemeRaySystemValues Launch = makeLaunch(S, *Caller, RayFlags);
  RayQuery Query;
  Query.initialize(resolveAS(S.Resolver, AS), S.Resolver,
                   RayFlags | S.Pipeline.RayFlags, CullMask & 0xFF, R,
                   S.Pipeline.AllowOpacityMicromaps);
  Callbacks CB(F, Launch, Payload, SbtOffset, SbtStride);
  traceRay(Query, CB);

  CommittedStatus Status = Query.getCommittedStatus();
  if (Status == CommittedStatus::Nothing) {
    fillHitObjectRay(Out, HitObjectKind::Miss, Launch.IncomingRayFlags,
                     Query.getCullMask(), R, R.TMax);
    Out.ShaderTableIndex = MissIndex;
    return true;
  }
  const HitState &H = Query.getCommitted();
  fillHitObjectRay(Out, HitObjectKind::Hit, Launch.IncomingRayFlags,
                   Query.getCullMask(), R, H.T);
  fillHitObjectHit(Out, H, Status == CommittedStatus::TriangleHit,
                   CB.CommittedAttributes, sizeof(CB.CommittedAttributes));
  // The hit group index TraceRay's closest-hit lookup uses (the D3D
  // shader table indexing formula; see `Callbacks::hitGroup`).
  Out.ShaderTableIndex =
      static_cast<uint32_t>(uint64_t(SbtOffset & 0xF) +
                            uint64_t(H.GeometryIndex) * (SbtStride & 0xF) +
                            (H.SbtRecordOffset & 0xFFFFFF));
  return true;
}

// Runs \p H's closest-hit or miss stage (nothing for a NOP), as `TraceRay`
// does after traversal and `HitObject::Invoke` does on its own.
void invokeHitObject(FemeRayStageArgs *Caller, const FemeHitObject &H,
                     void *Payload) {
  Frame &F = getFrame(Caller);
  TraceState &S = *F.State;
  auto Kind = static_cast<HitObjectKind>(H.Kind & FEME_HIT_OBJECT_KIND_MASK);
  if (Kind != HitObjectKind::Hit && Kind != HitObjectKind::Miss)
    return;
  if (Kind == HitObjectKind::Hit &&
      ((H.RayFlags | S.Pipeline.RayFlags) & RayFlagSkipClosestHitShader))
    return;

  const void *Data = nullptr;
  const RayShaderGroup *G =
      Kind == HitObjectKind::Hit
          ? S.lookup(S.Trace.HitGroup, H.ShaderTableIndex, "hit group", Data)
          : S.lookup(S.Trace.Miss, H.ShaderTableIndex & 0xFFFF, "miss", Data,
                     RayGeneralKind::Miss);
  RayStageEntryFn Entry = !G                           ? nullptr
                          : Kind == HitObjectKind::Hit ? G->ClosestHit
                                                       : G->General;
  if (!Entry)
    return;

  Frame Next = F;
  Next.Depth = F.Depth + 1;
  Next.Reporting = nullptr;
  Next.Reporter = nullptr;
  FemeRayStageArgs Args;
  S.initArgs(Args, Next, Data, Payload,
             Kind == HitObjectKind::Hit ? H.Attributes : nullptr,
             Kind == HitObjectKind::Hit ? G->ClosestHitResources
                                        : G->GeneralResources);
  FemeRaySystemValues &SV = Args.SystemValues;
  std::copy(std::begin(Caller->SystemValues.LaunchIndex),
            std::end(Caller->SystemValues.LaunchIndex), SV.LaunchIndex);
  std::copy(std::begin(Caller->SystemValues.LaunchSize),
            std::end(Caller->SystemValues.LaunchSize), SV.LaunchSize);
  SV.IncomingRayFlags = H.RayFlags;
  SV.CullMask = H.CullMask;
  SV.RayTMin = H.RayTMin;
  SV.RayTCurrent = H.RayTCurrent;
  std::copy(std::begin(H.WorldRayOrigin), std::end(H.WorldRayOrigin),
            SV.WorldRayOrigin);
  std::copy(std::begin(H.WorldRayDirection), std::end(H.WorldRayDirection),
            SV.WorldRayDirection);
  if (Kind == HitObjectKind::Hit) {
    std::copy(std::begin(H.ObjectRayOrigin), std::end(H.ObjectRayOrigin),
              SV.ObjectRayOrigin);
    std::copy(std::begin(H.ObjectRayDirection), std::end(H.ObjectRayDirection),
              SV.ObjectRayDirection);
    SV.InstanceIndex = H.InstanceIndex;
    SV.InstanceId = H.InstanceId;
    SV.GeometryIndex = H.GeometryIndex;
    SV.PrimitiveIndex = H.PrimitiveIndex;
    SV.HitKind = H.HitKind;
    std::copy(std::begin(H.ObjectToWorld), std::end(H.ObjectToWorld),
              SV.ObjectToWorld);
    std::copy(std::begin(H.WorldToObject), std::end(H.WorldToObject),
              SV.WorldToObject);
    std::copy(std::begin(H.TrianglePositions), std::end(H.TrianglePositions),
              SV.TrianglePositions);
  }
  Entry(&Args);
}

Ray makeRay(float OriginX, float OriginY, float OriginZ, float TMin,
            float DirectionX, float DirectionY, float DirectionZ, float TMax) {
  Ray R;
  R.Origin = {OriginX, OriginY, OriginZ};
  R.TMin = TMin;
  R.Direction = {DirectionX, DirectionY, DirectionZ};
  R.TMax = TMax;
  return R;
}

void traceRayThunk(const FemeRayContext *, FemeRayStageArgs *Caller,
                   uint64_t AS, uint32_t RayFlags, uint32_t CullMask,
                   uint32_t SbtOffset, uint32_t SbtStride, uint32_t MissIndex,
                   float OriginX, float OriginY, float OriginZ, float TMin,
                   float DirectionX, float DirectionY, float DirectionZ,
                   float TMax, void *Payload, uint32_t) {
  FemeHitObject H;
  if (traceToHitObject(Caller, H, AS, RayFlags, CullMask, SbtOffset, SbtStride,
                       MissIndex,
                       makeRay(OriginX, OriginY, OriginZ, TMin, DirectionX,
                               DirectionY, DirectionZ, TMax),
                       Payload, "TraceRay"))
    invokeHitObject(Caller, H, Payload);
}

void hitObjectTraceRayThunk(const FemeRayContext *, FemeRayStageArgs *Caller,
                            FemeHitObject *Out, uint64_t AS, uint32_t RayFlags,
                            uint32_t CullMask, uint32_t SbtOffset,
                            uint32_t SbtStride, uint32_t MissIndex,
                            float OriginX, float OriginY, float OriginZ,
                            float TMin, float DirectionX, float DirectionY,
                            float DirectionZ, float TMax, void *Payload,
                            uint32_t) {
  traceToHitObject(Caller, *Out, AS, RayFlags, CullMask, SbtOffset, SbtStride,
                   MissIndex,
                   makeRay(OriginX, OriginY, OriginZ, TMin, DirectionX,
                           DirectionY, DirectionZ, TMax),
                   Payload, "HitObject::TraceRay");
}

void hitObjectInvokeThunk(const FemeRayContext *, FemeRayStageArgs *Caller,
                          const FemeHitObject *H, void *Payload, uint32_t) {
  auto Kind = static_cast<HitObjectKind>(H->Kind & FEME_HIT_OBJECT_KIND_MASK);
  if (Kind != HitObjectKind::Hit && Kind != HitObjectKind::Miss)
    return;
  if (canRecurse(getFrame(Caller), "HitObject::Invoke"))
    invokeHitObject(Caller, *H, Payload);
}

// Reads the 32-bit local root argument at byte \p Offset of \p H's shader
// record. A NOP, a hit object without a shader table index, or a read
// outside the record or the shader table gives zero.
uint32_t hitObjectLoadLocalRootTableConstantThunk(const FemeRayContext *,
                                                  FemeRayStageArgs *Caller,
                                                  const FemeHitObject *H,
                                                  uint32_t Offset) {
  auto Kind = static_cast<HitObjectKind>(H->Kind & FEME_HIT_OBJECT_KIND_MASK);
  if ((Kind != HitObjectKind::Hit && Kind != HitObjectKind::Miss) ||
      (H->Kind & FEME_HIT_OBJECT_NO_SHADER_TABLE_INDEX))
    return 0;
  const TraceState &S = *getFrame(Caller).State;
  const ShaderTableRegion &Region =
      Kind == HitObjectKind::Hit ? S.Trace.HitGroup : S.Trace.Miss;
  uint64_t Index = Kind == HitObjectKind::Hit ? H->ShaderTableIndex
                                              : H->ShaderTableIndex & 0xFFFF;
  // Index < 2^32 and Stride, Offset and RecordDataOffset are bounded by
  // their 64-bit/32-bit types, so the products below cannot wrap.
  uint64_t RecordOffset = Index * Region.Stride;
  if (!Region.Base || (Region.Stride && RecordOffset / Region.Stride != Index))
    return 0;
  uint64_t Field = uint64_t(S.Trace.RecordDataOffset) + Offset;
  if ((Region.Stride && Field + 4 > Region.Stride) ||
      RecordOffset > Region.Size || Region.Size - RecordOffset < Field + 4)
    return 0;
  uint32_t Value;
  std::memcpy(&Value, Region.Base + RecordOffset + Field, sizeof(Value));
  return Value;
}

void maybeReorderThreadThunk(const FemeRayContext *, FemeRayStageArgs *,
                             const FemeHitObject *, uint32_t, uint32_t) {}
uint32_t reportHitThunk(const FemeRayContext *, FemeRayStageArgs *Caller,
                        float T, uint32_t HitKind, const void *Attributes,
                        uint32_t AttributeSize) {
  Frame &F = getFrame(Caller);
  if (!F.Reporting || !F.Reporter) {
    F.State->fail("ReportHit called outside an intersection stage");
    return 0;
  }
  return F.Reporting->reportHit(*Caller, *F.Reporter, T, HitKind, Attributes,
                                AttributeSize);
}

void callShaderThunk(const FemeRayContext *, FemeRayStageArgs *Caller,
                     uint32_t Index, void *Data, uint32_t) {
  Frame &F = getFrame(Caller);
  TraceState &S = *F.State;
  if (F.CallDepth >= S.Pipeline.Limits.MaxCallableDepth) {
    S.fail("CallShader exceeds the pipeline's maximum callable depth of " +
           Twine(S.Pipeline.Limits.MaxCallableDepth));
    return;
  }
  if (!S.checkStack(F))
    return;
  const void *Record = nullptr;
  const RayShaderGroup *G = S.lookup(S.Trace.Callable, Index, "callable",
                                     Record, RayGeneralKind::Callable);
  if (!G || !G->General) {
    if (G)
      S.fail("callable shader record " + Twine(Index) +
             " has no callable shader");
    return;
  }
  Frame Next = F;
  Next.CallDepth = F.CallDepth + 1;
  Next.Reporting = nullptr;
  Next.Reporter = nullptr;
  FemeRayStageArgs Args;
  S.initArgs(Args, Next, Record, Data, nullptr, G->GeneralResources);
  std::copy(std::begin(Caller->SystemValues.LaunchIndex),
            std::end(Caller->SystemValues.LaunchIndex),
            Args.SystemValues.LaunchIndex);
  std::copy(std::begin(Caller->SystemValues.LaunchSize),
            std::end(Caller->SystemValues.LaunchSize),
            Args.SystemValues.LaunchSize);
  G->General(&Args);
}

} // namespace

RayQueryContext::RayQueryContext(const AddressResolver *Resolver,
                                 bool AllowPreSM69OpacityMicromaps)
    : Host{Resolver, AllowPreSM69OpacityMicromaps} {
  initQueryTable(Ctx, &Host);
}

ShaderRecordResolver::~ShaderRecordResolver() = default;

Error feme::raytracing::dispatchRays(const RayPipeline &Pipeline,
                                     const PreparedTrace &Trace,
                                     ThreadPoolInterface *Pool) {
  if (!Trace.Records)
    return createStringError(inconvertibleErrorCode(),
                             "dispatchRays needs a shader record resolver");
  TraceState S(Pipeline, Trace);
  initQueryTable(S.Ctx, &S);
  S.Ctx.TraceRay = traceRayThunk;
  S.Ctx.ReportHit = reportHitThunk;
  S.Ctx.CallShader = callShaderThunk;
  S.Ctx.HitObjectTraceRay = hitObjectTraceRayThunk;
  S.Ctx.HitObjectInvoke = hitObjectInvokeThunk;
  S.Ctx.HitObjectLoadLocalRootTableConstant =
      hitObjectLoadLocalRootTableConstantThunk;
  S.Ctx.MaybeReorderThread = maybeReorderThreadThunk;

  const void *RayGenRecord = nullptr;
  const RayShaderGroup *RayGen =
      S.lookup(Trace.RayGen, 0, "ray generation", RayGenRecord,
               RayGeneralKind::RayGeneration);
  if (S.HadError)
    return createStringError(inconvertibleErrorCode(), S.FirstError);
  // A null ray generation record launches nothing, as on stock WARP.
  if (!RayGen)
    return Error::success();
  if (!RayGen->General)
    return createStringError(inconvertibleErrorCode(),
                             "dispatchRays has no ray generation shader");

  std::array<uint32_t, 3> Size = Trace.LaunchSize;
  uint64_t Plane = uint64_t(Size[0]) * Size[1];
  if (Size[2] && Plane > UINT64_MAX / Size[2])
    return createStringError(inconvertibleErrorCode(),
                             "dispatchRays launch size overflows");
  uint64_t Total = Plane * Size[2];
  if (!Total)
    return Error::success();

  auto RunRange = [&](uint64_t Begin, uint64_t End) {
    char Base;
    for (uint64_t I = Begin; I != End; ++I) {
      Frame F{&S, 0, 0, reinterpret_cast<uintptr_t>(&Base)};
      FemeRayStageArgs Args;
      S.initArgs(Args, F, RayGenRecord, nullptr, nullptr,
                 RayGen->GeneralResources);
      Args.SystemValues.LaunchIndex[0] = I % Size[0];
      Args.SystemValues.LaunchIndex[1] = I / Size[0] % Size[1];
      Args.SystemValues.LaunchIndex[2] = I / (uint64_t(Size[0]) * Size[1]);
      std::copy(Size.begin(), Size.end(), Args.SystemValues.LaunchSize);
      RayGen->General(&Args);
    }
  };

  if (!Pool || Total == 1) {
    RunRange(0, Total);
  } else {
    // Ray cost varies across the launch, so workers claim small chunks.
    constexpr uint64_t Chunk = 64;
    std::atomic<uint64_t> Cursor{0};
    ThreadPoolTaskGroup Group(*Pool);
    unsigned Tasks = static_cast<unsigned>(std::min<uint64_t>(
        Pool->getMaxConcurrency(), (Total + Chunk - 1) / Chunk));
    for (unsigned Task = 0; Task != Tasks; ++Task)
      Group.async([&] {
        for (;;) {
          uint64_t Begin = Cursor.fetch_add(Chunk);
          if (Begin >= Total)
            return;
          RunRange(Begin, std::min(Total, Begin + Chunk));
        }
      });
    Group.wait();
  }
  if (S.HadError)
    return createStringError(inconvertibleErrorCode(), S.FirstError);
  return Error::success();
}
