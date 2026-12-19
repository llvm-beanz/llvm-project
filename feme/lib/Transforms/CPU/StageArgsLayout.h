//===- StageArgsLayout.h - Graphics stage ABI LLVM struct layouts -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Private to feme/lib/Transforms/CPU: LLVM struct types mirroring the graphics
// stage ABI structs in feme/include/feme/Target/CPU/RuntimeABI.h, shared by
// the stage wrapper passes.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_TRANSFORMS_CPU_STAGEARGSLAYOUT_H
#define FEME_LIB_TRANSFORMS_CPU_STAGEARGSLAYOUT_H

#include "feme/Transforms/CPU/SIMDize.h"

#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"

namespace feme::cpu {

/// Inactive tail lanes must address a valid record even when their loaded
/// values are subsequently masked out. Every executing wave has record zero.
inline llvm::Value *getFlatInvocationIndex(llvm::IRBuilder<> &Builder,
                                           const WaveBodyEnv &Env,
                                           unsigned WaveSize, unsigned Lane) {
  llvm::Value *Base =
      Builder.CreateMul(Env.WaveIndex, Builder.getInt32(WaveSize), "flat.base");
  llvm::Value *Index =
      Builder.CreateAdd(Base, Builder.getInt32(Lane), "flat.index");
  llvm::Value *Active =
      Builder.CreateExtractElement(Env.EntryMask, Builder.getInt32(Lane));
  return Builder.CreateSelect(Active, Index, Builder.getInt32(0),
                              "flat.safe.index");
}

enum StageElementField : unsigned {
  StageElementFieldElementID = 0,
  StageElementFieldScalarKind = 1,
  StageElementFieldBitWidth = 2,
  StageElementFieldFirstComponent = 3,
  StageElementFieldComponentCount = 4,
  StageElementFieldRowCount = 5,
  StageElementFieldInterpolation = 6,
  StageElementFieldFrequency = 7,
  StageElementFieldSystemValue = 8,
  StageElementFieldInvocationStride = 9,
  StageElementFieldComponentStride = 10,
  StageElementFieldRowStride = 11,
  StageElementFieldDataOffset = 12,
  StageElementFieldFlags = 13,
  StageElementFieldReserved = 14,
};

enum StageLayoutField : unsigned {
  StageLayoutFieldElements = 0,
  StageLayoutFieldElementCount = 1,
  StageLayoutFieldReserved = 2,
};

enum ShaderResourcesField : unsigned {
  ShaderResourcesFieldResourceHeap = 0,
  ShaderResourcesFieldResourceHeapCount = 1,
  ShaderResourcesFieldImageHeap = 2,
  ShaderResourcesFieldImageHeapCount = 3,
  ShaderResourcesFieldSamplerHeap = 4,
  ShaderResourcesFieldSamplerHeapCount = 5,
  ShaderResourcesFieldRootConstants = 6,
  ShaderResourcesFieldRootConstantSize = 7,
  ShaderResourcesFieldSubpassInputHeap = 8,
  ShaderResourcesFieldSubpassInputHeapCount = 9,
  ShaderResourcesFieldBoundRanges = 10,
  ShaderResourcesFieldBoundRangeCount = 11,
};

enum VertexInvocationField : unsigned {
  VertexInvocationFieldVertexID = 0,
  VertexInvocationFieldInstanceID = 1,
  VertexInvocationFieldBaseVertex = 2,
  VertexInvocationFieldBaseInstance = 3,
  VertexInvocationFieldDrawID = 4,
  VertexInvocationFieldViewIndex = 5,
  VertexInvocationFieldReserved = 6,
};

enum FragmentInvocationField : unsigned {
  FragmentInvocationFieldPosition = 0,
  FragmentInvocationFieldPrimitiveID = 1,
  FragmentInvocationFieldSampleIndex = 2,
  FragmentInvocationFieldCoverage = 3,
  // (Roadmap ENV6(b)(2)(a)) Inserted between `Coverage` and
  // `IsFrontFace`, mirroring `FemeFragmentInvocation`'s own field order
  // exactly.
  FragmentInvocationFieldFullCoverage = 4,
  FragmentInvocationFieldIsFrontFace = 5,
  FragmentInvocationFieldViewportIndex = 6,
  FragmentInvocationFieldRenderTargetArrayIndex = 7,
  FragmentInvocationFieldViewIndex = 8,
  // (Roadmap L114) Inserted between `ViewIndex` and `LiveMask` to mirror
  // `FemeFragmentInvocation`'s own field order exactly.
  FragmentInvocationFieldSamplePosition = 9,
  // (Roadmap L280) Inserted between `SamplePosition` and `LiveMask`,
  // mirroring `FemeFragmentInvocation`'s own field order exactly.
  FragmentInvocationFieldPointCoord = 10,
  FragmentInvocationFieldLiveMask = 11,
  FragmentInvocationFieldSideEffectMask = 12,
  FragmentInvocationFieldInnerCoverageMask = 13,
  FragmentInvocationFieldReserved = 14,
};

enum FragmentResultField : unsigned {
  FragmentResultFieldLiveMask = 0,
  FragmentResultFieldSideEffectMask = 1,
  FragmentResultFieldReserved = 2,
};

enum VertexArgsField : unsigned {
  VertexArgsFieldAbiVersion = 0,
  VertexArgsFieldInvocationCount = 1,
  VertexArgsFieldReserved32 = 2,
  VertexArgsFieldResources = 3,
  VertexArgsFieldInputLayout = 4,
  VertexArgsFieldInputs = 5,
  VertexArgsFieldOutputLayout = 6,
  VertexArgsFieldOutputs = 7,
  VertexArgsFieldInvocations = 8,
  VertexArgsFieldRayContext = 9,
  VertexArgsFieldReserved = 10,
};

enum FragmentArgsField : unsigned {
  FragmentArgsFieldAbiVersion = 0,
  FragmentArgsFieldQuadCount = 1,
  FragmentArgsFieldReserved32 = 2,
  FragmentArgsFieldResources = 3,
  FragmentArgsFieldInputLayout = 4,
  FragmentArgsFieldInputs = 5,
  FragmentArgsFieldOutputLayout = 6,
  FragmentArgsFieldOutputs = 7,
  FragmentArgsFieldInvocations = 8,
  FragmentArgsFieldResults = 9,
  // (Roadmap L115(b)) Consumed from this struct's own former
  // `Reserved[4]` (now fully consumed) -- see `FemeFragmentArgs::
  // Primitives`'s own comment.
  FragmentArgsFieldPrimitives = 10,
  FragmentArgsFieldVertexInputs = 11,
  FragmentArgsFieldVertexInputLayout = 12,
  FragmentArgsFieldSamplePositions = 13,
  FragmentArgsFieldRayContext = 14,
};

enum PatchArgsField : unsigned {
  PatchArgsFieldAbiVersion = 0,
  PatchArgsFieldOutputControlPointCount = 1,
  PatchArgsFieldInputPatchControlPointCount = 2,
  PatchArgsFieldPrimitiveID = 3,
  // (Roadmap L109) `ViewIndex`/`Reserved32` split the space `FemePatchArgs`'s
  // own former `Reserved[4]` (now `Reserved[3]`) freed up -- see that
  // struct's own comment.
  PatchArgsFieldViewIndex = 4,
  PatchArgsFieldReserved32 = 5,
  PatchArgsFieldResources = 6,
  PatchArgsFieldInputLayout = 7,
  PatchArgsFieldInputs = 8,
  PatchArgsFieldOutputLayout = 9,
  PatchArgsFieldOutputs = 10,
  PatchArgsFieldRayContext = 11,
  PatchArgsFieldReserved = 12,
};

enum PatchConstantArgsField : unsigned {
  PatchConstantArgsFieldAbiVersion = 0,
  PatchConstantArgsFieldOutputControlPointCount = 1,
  PatchConstantArgsFieldInputPatchControlPointCount = 2,
  PatchConstantArgsFieldPrimitiveID = 3,
  // (Roadmap L109) Mirrors `PatchArgsField`'s own `ViewIndex`/`Reserved32`
  // split, donated the same way from this struct's own reserved headroom.
  PatchConstantArgsFieldViewIndex = 4,
  PatchConstantArgsFieldReserved32 = 5,
  PatchConstantArgsFieldResources = 6,
  PatchConstantArgsFieldInputLayout = 7,
  PatchConstantArgsFieldInputs = 8,
  PatchConstantArgsFieldInputPatchLayout = 9,
  PatchConstantArgsFieldInputPatch = 10,
  PatchConstantArgsFieldOutputLayout = 11,
  PatchConstantArgsFieldOutputs = 12,
  // (Roadmap L339) Consumed from this struct's own former `Reserved[1]` --
  // see `FemePatchConstantArgs::PerVertexOutputLayout`'s own comment.
  PatchConstantArgsFieldPerVertexOutputLayout = 13,
  PatchConstantArgsFieldPerVertexOutputs = 14,
  PatchConstantArgsFieldRayContext = 15,
};

enum DomainInvocationField : unsigned {
  DomainInvocationFieldDomainLocation = 0,
  DomainInvocationFieldPrimitiveID = 1,
  // (Roadmap L109) Donated from this struct's own former `Reserved[4]`
  // (now `Reserved[3]`) -- see `FemeDomainInvocation::ViewIndex`'s own
  // comment.
  DomainInvocationFieldViewIndex = 2,
  DomainInvocationFieldReserved = 3,
};

enum DomainArgsField : unsigned {
  DomainArgsFieldAbiVersion = 0,
  DomainArgsFieldDomainPointCount = 1,
  DomainArgsFieldOutputControlPointCount = 2,
  DomainArgsFieldReserved32 = 3,
  DomainArgsFieldResources = 4,
  DomainArgsFieldInputLayout = 5,
  DomainArgsFieldInputs = 6,
  DomainArgsFieldPatchConstantLayout = 7,
  DomainArgsFieldPatchConstants = 8,
  DomainArgsFieldOutputLayout = 9,
  DomainArgsFieldOutputs = 10,
  DomainArgsFieldInvocations = 11,
  DomainArgsFieldRayContext = 12,
  DomainArgsFieldReserved = 13,
};

enum GeometryInvocationField : unsigned {
  GeometryInvocationFieldPrimitiveID = 0,
  GeometryInvocationFieldInvocationID = 1,
  // (Roadmap L109) Donated from this struct's own former `Reserved[6]`
  // (now `Reserved[5]`) -- see `FemeGeometryInvocation::ViewIndex`'s own
  // comment.
  GeometryInvocationFieldViewIndex = 2,
  GeometryInvocationFieldReserved = 3,
};

enum GeometryArgsField : unsigned {
  GeometryArgsFieldAbiVersion = 0,
  GeometryArgsFieldPrimitiveCount = 1,
  GeometryArgsFieldVerticesPerPrimitive = 2,
  GeometryArgsFieldMaxVerticesPerStream = 3,
  GeometryArgsFieldOutputScalarsPerVertex = 4,
  // (Roadmap H21e) Was `GeometryArgsFieldReserved32`; repurposed in place
  // (same field index/size, no ABI version bump) to name the number of
  // independent output streams -- see `FemeGeometryArgs::StreamCount`'s
  // own comment.
  GeometryArgsFieldStreamCount = 5,
  GeometryArgsFieldResources = 6,
  GeometryArgsFieldInputLayout = 7,
  GeometryArgsFieldInputs = 8,
  GeometryArgsFieldOutputLayout = 9,
  GeometryArgsFieldOutputs = 10,
  GeometryArgsFieldInvocations = 11,
  GeometryArgsFieldEmittedVertices = 12,
  GeometryArgsFieldEmittedVertexCounts = 13,
  GeometryArgsFieldStripEndsAfter = 14,
  GeometryArgsFieldRayContext = 15,
  GeometryArgsFieldReserved = 16,
};

inline llvm::StructType *getStageElementType(llvm::LLVMContext &Ctx) {
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  llvm::Type *I64Ty = llvm::Type::getInt64Ty(Ctx);
  return llvm::StructType::get(
      Ctx, {I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty,
            I32Ty, I32Ty, I32Ty, I64Ty, I32Ty, llvm::ArrayType::get(I32Ty, 3)});
}

inline llvm::StructType *getStageLayoutType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx,
                               {PtrTy, I32Ty, llvm::ArrayType::get(I32Ty, 7)});
}

inline llvm::StructType *getShaderResourcesType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx, {PtrTy, I32Ty, PtrTy, I32Ty, PtrTy, I32Ty,
                                     PtrTy, I32Ty, PtrTy, I32Ty, PtrTy, I32Ty});
}

inline llvm::StructType *getVertexInvocationType(llvm::LLVMContext &Ctx) {
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx, {I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty,
                                     llvm::ArrayType::get(I32Ty, 2)});
}

inline llvm::StructType *getFragmentInvocationType(llvm::LLVMContext &Ctx) {
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  llvm::Type *F32Ty = llvm::Type::getFloatTy(Ctx);
  llvm::Type *PositionTy =
      llvm::ArrayType::get(llvm::ArrayType::get(F32Ty, 4), 4);
  llvm::Type *I32x4 = llvm::ArrayType::get(I32Ty, 4);
  // (Roadmap L114) `SamplePositionTy` mirrors `PositionTy`'s own
  // `[Lane][Component]` shape, just with 2 components (x, y) instead of 4.
  llvm::Type *SamplePositionTy =
      llvm::ArrayType::get(llvm::ArrayType::get(F32Ty, 2), 4);
  // (Roadmap L280) `PointCoordTy` mirrors `SamplePositionTy` exactly (same
  // `[Lane][2]` shape).
  llvm::Type *PointCoordTy =
      llvm::ArrayType::get(llvm::ArrayType::get(F32Ty, 2), 4);
  return llvm::StructType::get(
      Ctx, {PositionTy, I32x4, I32x4, I32x4, I32x4, I32x4, I32x4, I32x4, I32Ty,
            SamplePositionTy, PointCoordTy, I32Ty, I32Ty, I32Ty,
            llvm::ArrayType::get(I32Ty, 2)});
}

inline llvm::StructType *getFragmentResultType(llvm::LLVMContext &Ctx) {
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx,
                               {I32Ty, I32Ty, llvm::ArrayType::get(I32Ty, 6)});
}

inline llvm::StructType *getVertexArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(
      Ctx, {I32Ty, I32Ty, llvm::ArrayType::get(I32Ty, 2), PtrTy, PtrTy, PtrTy,
            PtrTy, PtrTy, PtrTy, PtrTy, llvm::ArrayType::get(PtrTy, 3)});
}

inline llvm::StructType *getFragmentArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(
      Ctx, {I32Ty, I32Ty, llvm::ArrayType::get(I32Ty, 2), PtrTy, PtrTy, PtrTy,
            PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy});
}

/// (Roadmap L115(b)) Builds the LLVM struct type mirroring
/// `FemeFragmentPrimitive`: a `[3][2] x float` vertex-position array
/// followed by a `[3] x float` reciprocal-`w` array, field-for-field.
inline llvm::StructType *getFragmentPrimitiveType(llvm::LLVMContext &Ctx) {
  llvm::Type *F32Ty = llvm::Type::getFloatTy(Ctx);
  return llvm::StructType::get(
      Ctx, {llvm::ArrayType::get(llvm::ArrayType::get(F32Ty, 2), 3),
            llvm::ArrayType::get(F32Ty, 3)});
}

inline llvm::StructType *getPatchArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx, {I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty,
                                     PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy,
                                     llvm::ArrayType::get(PtrTy, 2)});
}

/// Distinct from `getPatchArgsType` (see `FemePatchConstantArgs`'s own
/// comment for why): this phase's ABI carries a second, independent
/// structure-of-arrays input block (`InputPatch`/`InputPatchLayout`) for the
/// original, pre-control-stage input control points, alongside the
/// completed `OutputPatch` every patch-constant invocation reads.
inline llvm::StructType *getPatchConstantArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx, {I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty,
                                     PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy,
                                     PtrTy, PtrTy, PtrTy, PtrTy});
}

/// Mirrors `FemeDomainInvocation`: the tessellator-generated domain
/// coordinate one domain-stage invocation evaluates.
inline llvm::StructType *getDomainInvocationType(llvm::LLVMContext &Ctx) {
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  llvm::Type *F32Ty = llvm::Type::getFloatTy(Ctx);
  return llvm::StructType::get(Ctx, {llvm::ArrayType::get(F32Ty, 3), I32Ty,
                                     I32Ty, llvm::ArrayType::get(I32Ty, 3)});
}

/// Mirrors `FemeDomainArgs`: a vertex-shaped per-invocation batch whose
/// inputs additionally carry the completed patch's control points and the
/// per-patch tessellation factors/patch constants.
inline llvm::StructType *getDomainArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx, {I32Ty, I32Ty, I32Ty, I32Ty, PtrTy, PtrTy,
                                     PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy,
                                     PtrTy, llvm::ArrayType::get(PtrTy, 1)});
}

/// Mirrors `FemeGeometryInvocation`: the input primitive one geometry-stage
/// invocation processes, and (roadmap H5d-a) which of that primitive's
/// `GeometryState::Invocations` invocations it is.
inline llvm::StructType *getGeometryInvocationType(llvm::LLVMContext &Ctx) {
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(
      Ctx, {I32Ty, I32Ty, I32Ty, llvm::ArrayType::get(I32Ty, 5)});
}

/// Mirrors `FemeGeometryArgs`: a vertex-shaped per-invocation batch whose
/// inputs are structure-of-arrays over assembled primitives (not single
/// vertices) and whose output is bounded, multi-vertex `emit`/`cut` stream
/// storage rather than one fixed per-invocation result slot.
inline llvm::StructType *getGeometryArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  return llvm::StructType::get(Ctx,
                               {I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, I32Ty, PtrTy,
                                PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy,
                                PtrTy, PtrTy, llvm::ArrayType::get(PtrTy, 1)});
}

/// Field indices into the `FemeMeshArgs`-shaped LLVM struct `getMeshArgsType`
/// builds, matching feme/include/feme/Target/CPU/RuntimeABI.h field-for-
/// field. `Resources` through `GroupShared` (roadmap H6c) deliberately
/// share `DispatchArgsField`'s own values for the same four fields --
/// `feme::cpu::EntryWrapperPass` reads that shared prefix through either
/// enum interchangeably (see `FemeMeshArgs`'s own comment).
enum MeshArgsField : unsigned {
  MeshArgsFieldResources = 0,
  MeshArgsFieldGroupID = 1,
  MeshArgsFieldGroupCount = 2,
  MeshArgsFieldGroupShared = 3,
  MeshArgsFieldMaxOutputVertices = 4,
  MeshArgsFieldMaxOutputPrimitives = 5,
  MeshArgsFieldOutputTopology = 6,
  MeshArgsFieldDrawID = 7,
  MeshArgsFieldVertexOutputLayout = 8,
  MeshArgsFieldVertexOutputs = 9,
  MeshArgsFieldPrimitiveOutputLayout = 10,
  MeshArgsFieldPrimitiveOutputs = 11,
  MeshArgsFieldPrimitiveIndices = 12,
  MeshArgsFieldActualVertexCount = 13,
  MeshArgsFieldActualPrimitiveCount = 14,
  MeshArgsFieldPayloadLayout = 15,
  MeshArgsFieldPayload = 16,
  MeshArgsFieldRayContext = 17,
  MeshArgsFieldReserved = 18,
};

/// Builds the LLVM struct type mirroring `FemeMeshArgs`: field types/order
/// match that struct exactly (roadmap H6c-a-a), relying on ordinary LLVM
/// struct layout to reproduce its C layout -- including its shared
/// `Resources`/`GroupID`/`GroupCount`/`GroupShared` prefix, which lets
/// `feme::cpu::EntryWrapperPass` GEP into either this type or
/// `getDispatchArgsType`'s shorter one for those four fields
/// interchangeably.
inline llvm::StructType *getMeshArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  llvm::Type *I32x3 = llvm::ArrayType::get(I32Ty, 3);
  return llvm::StructType::get(
      Ctx, {getShaderResourcesType(Ctx), I32x3, I32x3, PtrTy, I32Ty, I32Ty,
            I32Ty, I32Ty, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy, PtrTy,
            PtrTy, PtrTy, PtrTy, llvm::ArrayType::get(PtrTy, 1)});
}

/// Field indices into the `FemeTaskArgs`-shaped LLVM struct
/// `getTaskArgsType` builds, matching
/// feme/include/feme/Target/CPU/RuntimeABI.h field-for-field. `Resources`
/// through `GroupShared` (roadmap H6c) deliberately share
/// `DispatchArgsField`'s own values for the same four fields, mirroring
/// `MeshArgsField`'s own comment.
enum TaskArgsField : unsigned {
  TaskArgsFieldResources = 0,
  TaskArgsFieldGroupID = 1,
  TaskArgsFieldGroupCount = 2,
  TaskArgsFieldGroupShared = 3,
  TaskArgsFieldMaxPayloadBytes = 4,
  /// (Roadmap H6t) SPIR-V's `DrawIndex` builtin (`gl_DrawID`); mirrors
  /// `MeshArgsFieldDrawID`'s own precedent (roadmap H6p) exactly.
  TaskArgsFieldDrawID = 5,
  TaskArgsFieldPayload = 6,
  TaskArgsFieldMeshGroupCount = 7,
  TaskArgsFieldRayContext = 8,
  TaskArgsFieldReserved = 9,
};

/// Builds the LLVM struct type mirroring `FemeTaskArgs`: field types/order
/// match that struct exactly (roadmap H6c-a-b), the same "ordinary LLVM
/// struct layout reproduces the C layout" convention `getMeshArgsType`
/// above already relies on.
inline llvm::StructType *getTaskArgsType(llvm::LLVMContext &Ctx) {
  llvm::Type *PtrTy = llvm::PointerType::get(Ctx, 0);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  llvm::Type *I32x3 = llvm::ArrayType::get(I32Ty, 3);
  return llvm::StructType::get(Ctx, {getShaderResourcesType(Ctx), I32x3, I32x3,
                                     PtrTy, I32Ty, I32Ty, PtrTy, PtrTy, PtrTy,
                                     llvm::ArrayType::get(PtrTy, 1)});
}

inline llvm::Value *loadStructField(llvm::IRBuilder<> &Builder,
                                    llvm::StructType *Ty, llvm::Value *Ptr,
                                    unsigned Field, llvm::Type *FieldTy) {
  llvm::Value *FieldPtr = Builder.CreateStructGEP(Ty, Ptr, Field);
  return Builder.CreateLoad(FieldTy, FieldPtr);
}

} // namespace feme::cpu

#endif // FEME_LIB_TRANSFORMS_CPU_STAGEARGSLAYOUT_H
