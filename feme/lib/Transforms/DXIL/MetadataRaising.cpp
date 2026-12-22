//===- MetadataRaising.cpp - Raise dx.* module metadata ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/DXIL/MetadataRaising.h"

#include "feme/Core/ShaderStage.h"
#include "feme/Transforms/DXIL/NodeRaising.h"
#include "feme/Transforms/DXIL/SignatureImport.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/bit.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include <algorithm>
#include <optional>
#include <string>

using namespace llvm;
using namespace feme::dxil;

namespace {

/// The tag values DXIL uses in an entry point's flat "properties" metadata
/// list (a sequence of tag/value pairs). These are DXIL's frozen wire-format
/// encoding -- see `DxilMDHelper::kDxil*Tag` in the DirectX Shader Compiler
/// -- so hard-coding the handful this pass consumes is safe.
enum EntryPropTag : unsigned {
  ShaderFlagsTag = 0,
  GSStateTag = 1,
  DSStateTag = 2,
  HSStateTag = 3,
  NumThreadsTag = 4,
  ShaderKindTag = 8,
  MSStateTag = 9,
  ASStateTag = 10,
  WaveSizeTag = 11,
  // `DxilMDHelper::kDxilEntryRootSigTag`: an entry's serialized root
  // signature, stored as a byte blob (see `applyEntryProps`'s
  // `RootSignature` handling and `feme::dxil::setRootSignature`) rather
  // than by reference to a separate named metadata node. FeMe does not
  // interpret the blob here; the separate checked binding-plan reader does.
  EntryRootSigTag = 12,
  // SM 6.8 node shaders: their launch type (1 broadcasting, 2 coalescing,
  // 3 thread, and 4 for work graphs tier 1.1 mesh nodes).
  NodeLaunchTypeTag = 13,
  // `DxilMDHelper::kDxilRangedWaveSizeTag`: SM 6.8's (min, max, preferred)
  // `[WaveSize]` range; SM 6.6's single size stays under `WaveSizeTag`.
  RangedWaveSizeTag = 23,
  // Mesh nodes keep their mesh state in separate tags offset by 0x10000. DXC
  // writes the maximum primitive count's tag as 655368, not 65538.
  MeshNodeOutputTopologyTag = 65536,
  MeshNodeMaxVertexCountTag = 65537,
  MeshNodeMaxPrimitiveCountTag = 655368,
};

/// Maps a DXIL shader model profile string (the first operand of
/// `!dx.shaderModel`) to the target triple environment naming the same
/// pipeline stage.
std::optional<Triple::EnvironmentType> getEnvForProfile(StringRef Profile) {
  return StringSwitch<std::optional<Triple::EnvironmentType>>(Profile)
      .Case("ps", Triple::Pixel)
      .Case("vs", Triple::Vertex)
      .Case("gs", Triple::Geometry)
      .Case("hs", Triple::Hull)
      .Case("ds", Triple::Domain)
      .Case("cs", Triple::Compute)
      .Case("lib", Triple::Library)
      .Case("ms", Triple::Mesh)
      .Case("as", Triple::Amplification)
      .Default(std::nullopt);
}

/// Maps a DXIL `ShaderKind` (the value of an entry point's `ShaderKindTag`
/// property, only present in library shader models where each entry declares
/// its own stage) to the corresponding triple environment. Written out
/// explicitly rather than relying on the two enumerations happening to share
/// an ordering today.
std::optional<Triple::EnvironmentType> getEnvForShaderKind(uint64_t Kind) {
  switch (Kind) {
  case 0:
    return Triple::Pixel;
  case 1:
    return Triple::Vertex;
  case 2:
    return Triple::Geometry;
  case 3:
    return Triple::Hull;
  case 4:
    return Triple::Domain;
  case 5:
    return Triple::Compute;
  case 6:
    return Triple::Library;
  case 7:
    return Triple::RayGeneration;
  case 8:
    return Triple::Intersection;
  case 9:
    return Triple::AnyHit;
  case 10:
    return Triple::ClosestHit;
  case 11:
    return Triple::Miss;
  case 12:
    return Triple::Callable;
  case 13:
    return Triple::Mesh;
  case 14:
    return Triple::Amplification;
  case 15: // Node shaders run as compute entries; see NodeRaising.h.
    return Triple::Compute;
  default:
    return std::nullopt;
  }
}

/// Reads \p MD as a constant integer, or returns `std::nullopt` if it isn't
/// one (i.e. the metadata isn't shaped the way DXIL's writer produces).
std::optional<uint64_t> getMDInt(const Metadata *MD) {
  const auto *CAM = dyn_cast_or_null<ConstantAsMetadata>(MD);
  if (!CAM)
    return std::nullopt;
  const auto *CI = dyn_cast<ConstantInt>(CAM->getValue());
  if (!CI)
    return std::nullopt;
  return CI->getZExtValue();
}

/// The shader model and stage a DXIL module was compiled for, recovered from
/// its `!dx.shaderModel` metadata (`!{!"cs", i32 6, i32 5}`).
struct ShaderModel {
  Triple::EnvironmentType Env;
  uint64_t Major;
  uint64_t Minor;
};

std::optional<ShaderModel> getShaderModel(const Module &M) {
  const NamedMDNode *SMNode = M.getNamedMetadata("dx.shaderModel");
  if (!SMNode || SMNode->getNumOperands() != 1)
    return std::nullopt;
  const MDNode *SM = SMNode->getOperand(0);
  if (SM->getNumOperands() != 3)
    return std::nullopt;

  const auto *Profile = dyn_cast<MDString>(SM->getOperand(0));
  if (!Profile)
    return std::nullopt;
  std::optional<Triple::EnvironmentType> Env =
      getEnvForProfile(Profile->getString());
  std::optional<uint64_t> Major = getMDInt(SM->getOperand(1));
  std::optional<uint64_t> Minor = getMDInt(SM->getOperand(2));
  if (!Env || !Major || !Minor)
    return std::nullopt;
  return ShaderModel{*Env, *Major, *Minor};
}

/// Records DXIL's geometry-shader state tuple (`kDxilGSStateTag`:
/// input primitive, max vertex count, active stream mask, output topology,
/// instance count) as the `feme.geometry.*` attributes
/// `feme::graphics::getGeometryState` reads back (spelled out here since
/// FeMeTransformsDXIL does not link FeMeGraphics).
void applyGeometryState(Function &F, const MDNode *State) {
  if (!State || State->getNumOperands() != 5)
    return;
  std::optional<uint64_t> Input = getMDInt(State->getOperand(0));
  std::optional<uint64_t> MaxVertices = getMDInt(State->getOperand(1));
  std::optional<uint64_t> StreamMask = getMDInt(State->getOperand(2));
  std::optional<uint64_t> Topology = getMDInt(State->getOperand(3));
  std::optional<uint64_t> Instances = getMDInt(State->getOperand(4));
  if (!Input || !MaxVertices || !StreamMask || !Topology || !Instances)
    return;
  StringRef InputName;
  switch (*Input) {
  case 1:
    InputName = "points";
    break;
  case 2:
    InputName = "lines";
    break;
  case 3:
    InputName = "triangles";
    break;
  case 6:
    InputName = "lines_adjacency";
    break;
  case 7:
    InputName = "triangles_adjacency";
    break;
  default:
    return;
  }
  StringRef OutputName;
  switch (*Topology) {
  case 1:
    OutputName = "points";
    break;
  case 3:
    OutputName = "line_strip";
    break;
  case 5:
    OutputName = "triangle_strip";
    break;
  default:
    return;
  }
  F.addFnAttr("feme.geometry.input_primitive", InputName);
  F.addFnAttr("feme.geometry.output_primitive", OutputName);
  F.addFnAttr("feme.geometry.max_output_vertices",
              std::to_string(*MaxVertices));
  F.addFnAttr("feme.geometry.invocations",
              std::to_string(std::max<uint64_t>(*Instances, 1)));
  // A stream count of 0 means "stream 0 only" (see `GeometryState`).
  if (*StreamMask > 1)
    F.addFnAttr("feme.geometry.stream_count",
                std::to_string(64 - llvm::countl_zero(*StreamMask)));
}

/// Returns the value of tag \p Tag in an entry's flat property list.
const Metadata *findEntryProp(const MDNode *Props, unsigned Tag) {
  if (!Props)
    return nullptr;
  for (unsigned I = 0, E = Props->getNumOperands(); I + 1 < E; I += 2)
    if (getMDInt(Props->getOperand(I)) == Tag)
      return Props->getOperand(I + 1);
  return nullptr;
}

/// The `feme.tessellation.domain` spelling of a DXIL `TessellatorDomain`.
std::optional<StringRef> getTessellationDomainName(uint64_t Domain) {
  switch (Domain) {
  case 1:
    return StringRef("isoline");
  case 2:
    return StringRef("triangle");
  case 3:
    return StringRef("quad");
  default:
    return std::nullopt;
  }
}

/// Records DXIL's hull-shader state tuple (`kDxilHSStateTag`: patch-constant
/// function, input and output control point counts, domain, partitioning,
/// output primitive, max tessellation factor) as the `feme.tessellation.*`
/// attributes `feme::graphics::getTessellationState` reads back, on both
/// \p F and the patch-constant function, which is returned.
Function *applyHullState(Function &F, const MDNode *State) {
  if (!State || State->getNumOperands() != 7)
    return nullptr;
  const auto *PCMD = dyn_cast_or_null<ConstantAsMetadata>(State->getOperand(0));
  auto *PatchConstant = PCMD ? dyn_cast<Function>(PCMD->getValue()) : nullptr;
  std::optional<uint64_t> OutputPoints = getMDInt(State->getOperand(2));
  std::optional<uint64_t> Domain = getMDInt(State->getOperand(3));
  std::optional<uint64_t> Partitioning = getMDInt(State->getOperand(4));
  std::optional<uint64_t> Primitive = getMDInt(State->getOperand(5));
  if (!PatchConstant || PatchConstant == &F || PatchConstant->isDeclaration() ||
      !OutputPoints || !Domain || !Partitioning || !Primitive)
    return nullptr;
  std::optional<StringRef> DomainName = getTessellationDomainName(*Domain);
  constexpr StringLiteral PartitioningNames[] = {
      "", "integer", "pow2", "fractional_odd", "fractional_even"};
  constexpr StringLiteral PrimitiveNames[] = {"", "point", "line",
                                              "triangle_cw", "triangle_ccw"};
  if (!DomainName || !*Partitioning || *Partitioning > 4 || !*Primitive ||
      *Primitive > 4)
    return nullptr;
  for (Function *Phase : {&F, PatchConstant}) {
    Phase->addFnAttr("feme.tessellation.domain", *DomainName);
    Phase->addFnAttr("feme.tessellation.partitioning",
                     PartitioningNames[*Partitioning]);
    Phase->addFnAttr("feme.tessellation.output_primitive",
                     PrimitiveNames[*Primitive]);
    Phase->addFnAttr("feme.tessellation.output_control_points",
                     std::to_string(*OutputPoints));
  }
  return PatchConstant;
}

/// Records a {x, y, z} numthreads tuple as hlsl.numthreads.
void applyNumThreads(Function &F, const MDNode *Dims) {
  if (!Dims || Dims->getNumOperands() != 3)
    return;
  SmallString<32> NumThreads;
  raw_svector_ostream OS(NumThreads);
  for (unsigned D = 0; D != 3; ++D) {
    std::optional<uint64_t> Dim = getMDInt(Dims->getOperand(D));
    if (!Dim)
      return;
    OS << (D ? "," : "") << *Dim;
  }
  F.addFnAttr("hlsl.numthreads", NumThreads);
}

/// Applies the `hlsl.*` function attributes described by an entry point's
/// flat tag/value property list \p Props to \p F, records its root
/// signature bytes (if any -- see `feme::dxil::setRootSignature`), and
/// returns the stage the entry declares for itself, if any (only library
/// shader models carry a per-entry `ShaderKindTag`).
std::optional<Triple::EnvironmentType> applyEntryProps(Function &F,
                                                       const MDNode *Props) {
  std::optional<Triple::EnvironmentType> Env;
  if (!Props)
    return Env;

  bool MeshNode = false;
  for (unsigned I = 0, E = Props->getNumOperands(); I + 1 < E; I += 2) {
    std::optional<uint64_t> Tag = getMDInt(Props->getOperand(I));
    if (!Tag)
      continue;
    const Metadata *Value = Props->getOperand(I + 1);

    if (*Tag == ShaderKindTag) {
      if (std::optional<uint64_t> Kind = getMDInt(Value))
        Env = getEnvForShaderKind(*Kind);
      continue;
    }

    if (*Tag == ShaderFlagsTag) {
      // `ShaderFlags::ForceEarlyDepthStencil` is HLSL's
      // `[earlydepthstencil]`, the same promise as SPIR-V's
      // `EarlyFragmentTests` execution mode.
      constexpr uint64_t ForceEarlyDepthStencil = 1u << 3;
      if (std::optional<uint64_t> Flags = getMDInt(Value);
          Flags && (*Flags & ForceEarlyDepthStencil))
        F.addFnAttr("feme.fragment.early_fragment_tests");
      continue;
    }

    if (*Tag == GSStateTag) {
      applyGeometryState(F, dyn_cast_or_null<MDNode>(Value));
      continue;
    }

    if (*Tag == NodeLaunchTypeTag) {
      std::optional<uint64_t> Launch = getMDInt(Value);
      if (Launch && *Launch >= 1 && *Launch <= 4)
        F.addFnAttr(feme::dxil::node::getLaunchAttrName(),
                    *Launch == 1   ? "broadcasting"
                    : *Launch == 2 ? "coalescing"
                    : *Launch == 3 ? "thread"
                                   : "mesh");
      // A mesh node is a mesh shader without a payload whose input is the
      // node's input record; it raises as a mesh entry.
      MeshNode |= Launch == 4u;
      continue;
    }

    if (*Tag == MeshNodeOutputTopologyTag ||
        *Tag == MeshNodeMaxVertexCountTag ||
        *Tag == MeshNodeMaxPrimitiveCountTag) {
      std::optional<uint64_t> Count = getMDInt(Value);
      if (!Count)
        continue;
      if (*Tag == MeshNodeOutputTopologyTag) {
        if (*Count == 1 || *Count == 2)
          F.addFnAttr("feme.mesh.output_topology",
                      *Count == 1 ? "lines" : "triangles");
      } else {
        F.addFnAttr(*Tag == MeshNodeMaxVertexCountTag
                        ? "feme.mesh.max_output_vertices"
                        : "feme.mesh.max_output_primitives",
                    utostr(*Count));
      }
      continue;
    }

    if (*Tag == NumThreadsTag) {
      applyNumThreads(F, dyn_cast_or_null<MDNode>(Value));
      continue;
    }

    // Mesh state is {numthreads, max vertices, max primitives, topology,
    // payload bytes}; amplification state is {numthreads, payload bytes}.
    if (*Tag == MSStateTag || *Tag == ASStateTag) {
      const auto *State = dyn_cast_or_null<MDNode>(Value);
      bool Mesh = *Tag == MSStateTag;
      if (!State || State->getNumOperands() != (Mesh ? 5u : 2u))
        continue;
      applyNumThreads(F, dyn_cast_or_null<MDNode>(State->getOperand(0).get()));
      std::optional<uint64_t> Payload =
          getMDInt(State->getOperand(Mesh ? 4 : 1));
      if (Payload)
        F.addFnAttr(feme::dxil::getPayloadBytesAttrName(), utostr(*Payload));
      if (!Mesh)
        continue;
      std::optional<uint64_t> MaxVertices = getMDInt(State->getOperand(1));
      std::optional<uint64_t> MaxPrimitives = getMDInt(State->getOperand(2));
      std::optional<uint64_t> Topology = getMDInt(State->getOperand(3));
      if (!MaxVertices || !MaxPrimitives || !Topology ||
          (*Topology != 1 && *Topology != 2))
        continue;
      F.addFnAttr("feme.mesh.output_topology",
                  *Topology == 1 ? "lines" : "triangles");
      F.addFnAttr("feme.mesh.max_output_vertices", utostr(*MaxVertices));
      F.addFnAttr("feme.mesh.max_output_primitives", utostr(*MaxPrimitives));
      continue;
    }

    if (*Tag == WaveSizeTag || *Tag == RangedWaveSizeTag) {
      // SM 6.6 encodes a single preferred size (tag 11), SM 6.8 a (min, max,
      // preferred) range (tag 23, preferred 0 when omitted);
      // `DXILMetadataAnalysis` always expects the latter's three-component
      // spelling, so widen the single-value form to it.
      const auto *Sizes = dyn_cast_or_null<MDNode>(Value);
      if (!Sizes ||
          (Sizes->getNumOperands() != 1 && Sizes->getNumOperands() != 3))
        continue;
      SmallVector<uint64_t, 3> Values;
      for (const MDOperand &Op : Sizes->operands())
        if (std::optional<uint64_t> Size = getMDInt(Op.get()))
          Values.push_back(*Size);
      if (Values.size() != Sizes->getNumOperands())
        continue;
      if (Values.size() == 1)
        Values.assign({Values[0], 0, 0});
      SmallString<32> WaveSize;
      raw_svector_ostream OS(WaveSize);
      OS << Values[0] << "," << Values[1] << "," << Values[2];
      F.addFnAttr("hlsl.wavesize", WaveSize);
      continue;
    }

    if (*Tag == EntryRootSigTag) {
      // The blob is a single-operand `MDNode` around a `ConstantDataArray`
      // of bytes (see `feme::dxil::setRootSignature`'s comment for the
      // matching DXC encoding); preserved verbatim for the separate checked
      // root-binding-plan reader.
      const auto *Blob = dyn_cast_or_null<MDNode>(Value);
      const auto *CAM = Blob && Blob->getNumOperands() == 1
                            ? dyn_cast_or_null<ConstantAsMetadata>(
                                  Blob->getOperand(0))
                            : nullptr;
      const auto *CDA =
          CAM ? dyn_cast<ConstantDataArray>(CAM->getValue()) : nullptr;
      if (CDA && CDA->getElementType()->isIntegerTy(8)) {
        StringRef Raw = CDA->getRawDataValues();
        feme::dxil::setRootSignature(
            F, ArrayRef(reinterpret_cast<const uint8_t *>(Raw.data()),
                       Raw.size()));
      }
      continue;
    }
  }
  if (MeshNode && Env == Triple::Compute) {
    F.addFnAttr(feme::dxil::getPayloadBytesAttrName(), "0");
    Env = Triple::Mesh;
  }
  return Env;
}

/// DXIL keeps SV_SampleIndex and input SV_Coverage out of the signature
/// metadata (they have no packed register) and reads them through the
/// SampleIndex/Coverage ops instead. Append an unpacked input element for
/// each one the module reads so FeMe's signature-driven stage interface
/// sees them like the DXBC path's `vSampleIndex`/`vCoverage` inputs.
void appendUnpackedFragmentInputs(const Module &M, feme::EntrySignature &Sig) {
  auto Append = [&](StringRef OpName, StringRef Semantic,
                    feme::SignatureSystemValue SV) {
    const Function *Op = M.getFunction(OpName);
    if (!Op || Op->use_empty())
      return;
    for (const feme::SignatureElement &E : Sig.Elements)
      if (E.Direction == feme::SignatureDirection::Input && E.SystemValue == SV)
        return;
    uint32_t NextID = 0;
    for (const feme::SignatureElement &E : Sig.Elements)
      NextID = std::max(NextID, E.ElementID + 1);
    feme::SignatureElement Elt;
    Elt.ElementID = NextID;
    Elt.Direction = feme::SignatureDirection::Input;
    Elt.SemanticName = Semantic.str();
    Elt.SystemValue = SV;
    Elt.ComponentType = feme::SignatureComponentType::UInt;
    Elt.Interpolation = feme::SignatureInterpolationMode::Flat;
    Sig.Elements.push_back(std::move(Elt));
  };
  Append("dx.op.sampleIndex.i32", "SV_SampleIndex",
         feme::SignatureSystemValue::SampleIndex);
  Append("dx.op.coverage.i32", "SV_Coverage",
         feme::SignatureSystemValue::Coverage);
  Append("dx.op.innerCoverage.i32", "SV_InnerCoverage",
         feme::SignatureSystemValue::InnerCoverage);
}

/// The geometry-stage counterpart: SV_PrimitiveID and SV_GSInstanceID are
/// read through the PrimitiveID/GSInstanceID ops, not LoadInput.
void appendUnpackedGeometryInputs(const Module &M, feme::EntrySignature &Sig) {
  auto Append = [&](StringRef OpName, StringRef Semantic,
                    feme::SignatureSystemValue SV) {
    const Function *Op = M.getFunction(OpName);
    if (!Op || Op->use_empty())
      return;
    for (const feme::SignatureElement &E : Sig.Elements)
      if (E.Direction == feme::SignatureDirection::Input && E.SystemValue == SV)
        return;
    uint32_t NextID = 0;
    for (const feme::SignatureElement &E : Sig.Elements)
      NextID = std::max(NextID, E.ElementID + 1);
    feme::SignatureElement Elt;
    Elt.ElementID = NextID;
    Elt.Direction = feme::SignatureDirection::Input;
    Elt.SemanticName = Semantic.str();
    Elt.SystemValue = SV;
    Elt.ComponentType = feme::SignatureComponentType::UInt;
    Elt.Interpolation = feme::SignatureInterpolationMode::Flat;
    Sig.Elements.push_back(std::move(Elt));
  };
  Append("dx.op.primitiveID.i32", "SV_PrimitiveID",
         feme::SignatureSystemValue::PrimitiveID);
  Append("dx.op.gsInstanceID.i32", "SV_GSInstanceID",
         feme::SignatureSystemValue::InvocationID);
}

/// Whether \p F calls a `dx.op.<Name>.*` overload.
bool callsDXOp(const Function &F, StringRef Name) {
  for (const Function &Callee : F.getParent()->functions())
    if (Callee.isDeclaration() && Callee.getName().starts_with(Name))
      for (const User *U : Callee.users())
        if (const auto *CI = dyn_cast<CallInst>(U);
            CI && CI->getFunction() == &F)
          return true;
  return false;
}

/// Appends an unpacked input element carrying system value \p SV, which
/// DXIL reads through a dedicated op rather than LoadInput.
void appendUnpackedInput(
    feme::EntrySignature &Sig, StringRef Semantic,
    feme::SignatureSystemValue SV,
    feme::SignatureComponentType Type = feme::SignatureComponentType::UInt,
    uint32_t Components = 1) {
  uint32_t NextID = 0;
  for (const feme::SignatureElement &E : Sig.Elements)
    NextID = std::max(NextID, E.ElementID + 1);
  feme::SignatureElement Elt;
  Elt.ElementID = NextID;
  Elt.Direction = feme::SignatureDirection::Input;
  Elt.SemanticName = Semantic.str();
  Elt.SystemValue = SV;
  Elt.ComponentType = Type;
  Elt.ComponentCount = Components;
  Elt.Interpolation = feme::SignatureInterpolationMode::Flat;
  Sig.Elements.push_back(std::move(Elt));
}

/// The domain-stage counterpart: SV_DomainLocation (\p Components wide) and
/// SV_PrimitiveID are read through the DomainLocation/PrimitiveID ops. The
/// appended elements follow every DXIL-numbered input row.
void appendUnpackedDomainInputs(const Module &M, feme::EntrySignature &Sig,
                                uint32_t Components) {
  for (const Function &F : M)
    if (!F.isDeclaration() &&
        feme::getShaderStage(F) == std::optional(feme::ShaderStage::Domain)) {
      if (callsDXOp(F, "dx.op.domainLocation."))
        appendUnpackedInput(Sig, "SV_DomainLocation",
                            feme::SignatureSystemValue::DomainLocation,
                            feme::SignatureComponentType::Float, Components);
      if (callsDXOp(F, "dx.op.primitiveID."))
        appendUnpackedInput(Sig, "SV_PrimitiveID",
                            feme::SignatureSystemValue::PrimitiveID);
      return;
    }
}

/// Splits a DXIL hull entry's signature between its two phases, which
/// FeMe compiles as separate `ShaderStage::Hull` entries: the control-point
/// phase \p ControlPoint keeps the input and output rows, and the
/// patch-constant function \p PatchConstant, renamed
/// `<entry>.patchconstant`, reads the input patch (`FromInputPatch`) and the
/// completed output patch as inputs and writes the patch-constant rows. Each
/// phase's signature keeps DXIL's per-list row order, which
/// `CanonicalizeStagePass` resolves DXIL signature IDs through.
void raiseHullPhases(Function &ControlPoint, Function &PatchConstant,
                     const feme::EntrySignature &Sig) {
  feme::EntrySignature Control, Patch;
  for (feme::SignatureDirection Dir :
       {feme::SignatureDirection::Input, feme::SignatureDirection::Output})
    for (const feme::SignatureElement &E : Sig.Elements)
      if (E.Direction == Dir) {
        Control.Elements.push_back(E);
        Control.Elements.back().ElementID = Control.Elements.size() - 1;
      }
  if (callsDXOp(ControlPoint, "dx.op.outputControlPointID."))
    appendUnpackedInput(Control, "SV_OutputControlPointID",
                        feme::SignatureSystemValue::OutputControlPointID);
  if (callsDXOp(ControlPoint, "dx.op.primitiveID."))
    appendUnpackedInput(Control, "SV_PrimitiveID",
                        feme::SignatureSystemValue::PrimitiveID);
  if (callsDXOp(ControlPoint, "dx.op.viewID."))
    appendUnpackedInput(Control, "SV_ViewID",
                        feme::SignatureSystemValue::ViewIndex);

  for (feme::SignatureDirection Dir :
       {feme::SignatureDirection::Input, feme::SignatureDirection::Output,
        feme::SignatureDirection::PatchOutput})
    for (const feme::SignatureElement &E : Sig.Elements)
      if (E.Direction == Dir) {
        feme::SignatureElement Elt = E;
        Elt.ElementID = Patch.Elements.size();
        if (Dir != feme::SignatureDirection::PatchOutput) {
          Elt.Direction = feme::SignatureDirection::Input;
          Elt.FromInputPatch = Dir == feme::SignatureDirection::Input;
        }
        Patch.Elements.push_back(std::move(Elt));
      }
  if (callsDXOp(PatchConstant, "dx.op.primitiveID."))
    appendUnpackedInput(Patch, "SV_PrimitiveID",
                        feme::SignatureSystemValue::PrimitiveID);
  if (callsDXOp(PatchConstant, "dx.op.viewID."))
    appendUnpackedInput(Patch, "SV_ViewID",
                        feme::SignatureSystemValue::ViewIndex);

  PatchConstant.setName(ControlPoint.getName() + ".patchconstant");
  PatchConstant.setLinkage(GlobalValue::ExternalLinkage);
  PatchConstant.addFnAttr("hlsl.shader", "hull");
  feme::setShaderStage(PatchConstant, feme::ShaderStage::Hull);
  if (MDNode *Root =
          ControlPoint.getMetadata(feme::dxil::getRootSignatureMDKind()))
    PatchConstant.setMetadata(feme::dxil::getRootSignatureMDKind(), Root);
  feme::dxil::setEntrySignature(ControlPoint, Control);
  feme::dxil::setEntrySignature(PatchConstant, Patch);
}

/// The name a DXIL library exports \p Name as: `\01?Name@@...` mangled
/// entry names export their unqualified identifier.
StringRef getLibraryExportName(StringRef Name) {
  if (!Name.consume_front("\1?"))
    return Name;
  return Name.take_until([](char C) { return C == '@'; });
}

/// Rewrites a ray tracing entry's payload/attribute/callable-data
/// parameters into `feme.ray.incoming` calls (argument N is
/// `RayIncoming` N) and names it by its library export, returning the
/// replacement function.
Function *raiseRayEntry(Function &F) {
  Module &M = *F.getParent();
  LLVMContext &Ctx = M.getContext();
  std::string Name = getLibraryExportName(F.getName()).str();
  Function *Entry = &F;
  if (!F.arg_empty()) {
    Entry = Function::Create(FunctionType::get(Type::getVoidTy(Ctx), false),
                             F.getLinkage(), F.getAddressSpace(), "", &M);
    Entry->setAttributes(AttributeList::get(Ctx, F.getAttributes().getFnAttrs(),
                                            AttributeSet(), {}));
    Entry->copyMetadata(&F, 0);
    Entry->splice(Entry->begin(), &F);
    IRBuilder<> B(&*Entry->getEntryBlock().getFirstInsertionPt());
    FunctionCallee Incoming = M.getOrInsertFunction(
        "feme.ray.incoming", PointerType::getUnqual(Ctx), B.getInt32Ty());
    for (Argument &A : F.args())
      A.replaceAllUsesWith(B.CreateCall(Incoming, {B.getInt32(A.getArgNo())}));
    Entry->takeName(&F);
    F.replaceAllUsesWith(Entry);
    F.eraseFromParent();
  }
  Entry->addFnAttr("feme.entry.name", Name);
  if (Name != Entry->getName() && !M.getNamedValue(Name))
    Entry->setName(Name);
  return Entry;
}

} // namespace

PreservedAnalyses MetadataRaisingPass::run(Module &M, ModuleAnalysisManager &) {
  std::optional<ShaderModel> SM = getShaderModel(M);
  if (!SM)
    return PreservedAnalyses::all();

  SmallString<48> TripleStr;
  raw_svector_ostream TripleOS(TripleStr);
  TripleOS << "dxil-unknown-shadermodel" << SM->Major << "." << SM->Minor << "-"
           << Triple::getEnvironmentTypeName(SM->Env);
  M.setTargetTriple(Triple(TripleStr.str()));

  if (NamedMDNode *Entries = M.getNamedMetadata("dx.entryPoints")) {
    for (const MDNode *Entry : Entries->operands()) {
      if (Entry->getNumOperands() != 5)
        continue;
      const auto *FnMD =
          dyn_cast_or_null<ConstantAsMetadata>(Entry->getOperand(0).get());
      auto *F = FnMD ? dyn_cast<Function>(FnMD->getValue()) : nullptr;
      if (!F)
        continue;

      std::optional<Triple::EnvironmentType> EntryEnv = applyEntryProps(
          *F, dyn_cast_or_null<MDNode>(Entry->getOperand(4).get()));
      Triple::EnvironmentType Env = EntryEnv.value_or(SM->Env);
      F->addFnAttr("hlsl.shader", Triple::getEnvironmentTypeName(Env));

      // The stage this entry point declares, recorded as the checked
      // `feme.shader.stage` enumeration described by "Stage identity" in
      // feme/docs/FeMeGraphicsDesign.md, and diagnosed against the module
      // triple's own environment: a `lib` shader model lets each entry
      // declare its own stage, but a stage-specific profile disagreeing
      // with an entry's `ShaderKind` is malformed input, not a stage FeMe
      // should silently pick a winner for.
      std::optional<feme::ShaderStage> Stage =
          feme::getShaderStageForEnvironment(Env);
      if (!Stage) {
        M.getContext().emitError("feme-dxil-raise-metadata: entry point '" +
                                 F->getName() + "' declares no shader stage");
        continue;
      }
      if (!feme::isShaderStageCompatibleWithEnvironment(*Stage, SM->Env)) {
        M.getContext().emitError(
            "feme-dxil-raise-metadata: entry point '" + F->getName() +
            "' declares stage '" + feme::getShaderStageName(*Stage) +
            "', which disagrees with the module's '" +
            Triple::getEnvironmentTypeName(SM->Env) + "' shader model");
        continue;
      }
      if (isRayTracingStage(*Stage))
        F = raiseRayEntry(*F);
      feme::setShaderStage(*F, *Stage);
      // The target triple is replaced before codegen, so keep the shader
      // model, which gates stage-dependent legality, on the entry itself.
      F->addFnAttr("feme.dxil.shader_model",
                   (Twine(SM->Major) + "." + Twine(SM->Minor)).str());
      // D3D wave operations in a pixel shader skip helper lanes unless the
      // entry opts in with Shader Model 6.7's [WaveOpsIncludeHelperLanes].
      if (*Stage == feme::ShaderStage::Fragment &&
          !F->hasFnAttribute("waveops-include-helper-lanes"))
        F->addFnAttr("feme.wave.exclude-helper-lanes");
      // Shader Model 6.6 compute, mesh and amplification derivatives form
      // quads from 2x2 tiles of the group when its X and Y sizes are even,
      // else from four consecutive flattened threads.
      if ((SM->Major > 6 || (SM->Major == 6 && SM->Minor >= 6)) &&
          (*Stage == feme::ShaderStage::Compute ||
           *Stage == feme::ShaderStage::Mesh ||
           *Stage == feme::ShaderStage::Amplification)) {
        SmallVector<StringRef, 3> Size;
        F->getFnAttribute("hlsl.numthreads")
            .getValueAsString()
            .split(Size, ',');
        unsigned X = 0, Y = 0;
        if (Size.size() == 3 && !Size[0].getAsInteger(10, X) &&
            !Size[1].getAsInteger(10, Y) && X % 2 == 0 && Y % 2 == 0 && Y)
          F->addFnAttr("feme.compute.derivative.group", "quads");
      }
      // Preserve the entry's input/output/patch-constant signature rows
      // (roadmap R18) into feme's source-independent `feme::EntrySignature`
      // model before the `Signatures` operand below is erased along with
      // the rest of `!dx.entryPoints`; see "Signature reflection" in
      // feme/docs/FeMeGraphicsDesign.md.
      const auto *Signatures =
          dyn_cast_or_null<MDNode>(Entry->getOperand(2).get());
      feme::EntrySignature Sig =
          feme::dxil::convertEntrySignature(Signatures, *Stage);
      if (*Stage == feme::ShaderStage::Fragment)
        appendUnpackedFragmentInputs(M, Sig);
      if (*Stage == feme::ShaderStage::Geometry)
        appendUnpackedGeometryInputs(M, Sig);
      if (*Stage == feme::ShaderStage::Hull) {
        Function *PatchConstant = applyHullState(
            *F, dyn_cast_or_null<MDNode>(findEntryProp(
                    dyn_cast_or_null<MDNode>(Entry->getOperand(4).get()),
                    HSStateTag)));
        if (!PatchConstant) {
          M.getContext().emitError("feme-dxil-raise-metadata: hull entry '" +
                                   F->getName() +
                                   "' has no valid hull-shader state");
          continue;
        }
        raiseHullPhases(*F, *PatchConstant, Sig);
        continue;
      }
      if (*Stage == feme::ShaderStage::Domain) {
        const auto *State = dyn_cast_or_null<MDNode>(findEntryProp(
            dyn_cast_or_null<MDNode>(Entry->getOperand(4).get()), DSStateTag));
        std::optional<uint64_t> Domain = State && State->getNumOperands() == 2
                                             ? getMDInt(State->getOperand(0))
                                             : std::nullopt;
        std::optional<StringRef> DomainName =
            Domain ? getTessellationDomainName(*Domain) : std::nullopt;
        if (!DomainName) {
          M.getContext().emitError("feme-dxil-raise-metadata: domain entry '" +
                                   F->getName() +
                                   "' has no valid domain-shader state");
          continue;
        }
        F->addFnAttr("feme.tessellation.domain", *DomainName);
        appendUnpackedDomainInputs(M, Sig, *Domain == 2 ? 3 : 2);
      }
      // EmitIndices writes a mesh entry's index list, which DXIL keeps out of
      // the signature; it follows every DXIL-numbered row.
      if (*Stage == feme::ShaderStage::Mesh) {
        uint32_t NextID = 0;
        for (const feme::SignatureElement &E : Sig.Elements)
          NextID = std::max(NextID, E.ElementID + 1);
        feme::SignatureElement Elt;
        Elt.ElementID = NextID;
        Elt.Direction = feme::SignatureDirection::Output;
        Elt.Frequency = feme::SignatureFrequency::PerPrimitive;
        Elt.SemanticName = "SV_PrimitiveIndices";
        Elt.SystemValue = feme::SignatureSystemValue::PrimitiveIndices;
        Elt.ComponentType = feme::SignatureComponentType::UInt;
        Elt.ComponentCount =
            F->getFnAttribute("feme.mesh.output_topology").getValueAsString() ==
                    "lines"
                ? 2
                : 3;
        Elt.Interpolation = feme::SignatureInterpolationMode::Flat;
        Sig.Elements.push_back(std::move(Elt));
      }
      if (callsDXOp(*F, "dx.op.viewID."))
        appendUnpackedInput(Sig, "SV_ViewID",
                            feme::SignatureSystemValue::ViewIndex);
      // Shader Model 6.8's SV_StartVertexLocation/SV_StartInstanceLocation
      // are read through the StartVertexLocation/StartInstanceLocation ops.
      if (callsDXOp(*F, "dx.op.startVertexLocation."))
        appendUnpackedInput(Sig, "SV_StartVertexLocation",
                            feme::SignatureSystemValue::BaseVertex,
                            feme::SignatureComponentType::SInt);
      if (callsDXOp(*F, "dx.op.startInstanceLocation."))
        appendUnpackedInput(Sig, "SV_StartInstanceLocation",
                            feme::SignatureSystemValue::BaseInstance);
      feme::dxil::setEntrySignature(*F, Sig);
    }
  }

  // Everything below is regenerated from scratch by `DXILTranslateMetadata`
  // when re-emitting DXIL, and is meaningless for any other target; leaving
  // it in place would make the backend append to (rather than replace) these
  // nodes. `dx.valver` is deliberately kept: `DXILMetadataAnalysis` reads the
  // original validator version back out of it.
  for (StringRef Name :
       {"dx.shaderModel", "dx.version", "dx.entryPoints", "dx.resources"})
    if (NamedMDNode *Node = M.getNamedMetadata(Name))
      M.eraseNamedMetadata(Node);

  return PreservedAnalyses::none();
}
