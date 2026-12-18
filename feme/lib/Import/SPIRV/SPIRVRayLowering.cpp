//===- SPIRVRayLowering.cpp - SPIR-V ray-tracing word-stream rewrite ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// MLIR's SPIR-V dialect has no ray-tracing types or instructions, so this
// rewrites them in the binary before deserialization:
//
// - `OpTypeAccelerationStructureKHR` becomes `OpTypeInt 64 0` (the
//   structure's device address) and `OpTypeRayQueryKHR` becomes
//   `OpTypeInt 32 0` (a query handle).
// - An acceleration-structure descriptor variable becomes a read-only
//   storage buffer holding one 64-bit address, so it binds like any other
//   buffer; loading the structure loads that address.
// - `OpConvertUToAccelerationStructureKHR` is the identity.
// - Every other ray instruction becomes an `OpFunctionCall` to an
//   `Import`-linkage declaration named `feme.spv.ray.op.<opcode>.<n>`,
//   taking the instruction's operands unchanged.
//   `feme::cpu::SPIRVRayRaisingPass` raises those calls to the canonical
//   `feme.ray.*` contract.
// - The ray storage classes and ray built-in inputs become `Private`
//   variables. Built-ins are named `feme.spv.ray.builtin.<BuiltIn>`; the
//   incoming payload, incoming callable data, hit attributes and shader
//   record are named `feme.spv.ray.var.<kind>`. The raising pass binds them.
//
//===----------------------------------------------------------------------===//

#include "SPIRVRayLowering.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"

#include <string>

using namespace llvm;

namespace feme::spirv_import {
namespace {

enum : uint32_t {
  OpNop = 0,
  OpSourceContinued = 2,
  OpSource = 3,
  OpSourceExtension = 4,
  OpName = 5,
  OpMemberName = 6,
  OpString = 7,
  OpLine = 8,
  OpExtension = 10,
  OpExtInstImport = 11,
  OpMemoryModel = 14,
  OpEntryPoint = 15,
  OpExecutionMode = 16,
  OpCapability = 17,
  OpTypeVoid = 19,
  OpTypeInt = 21,
  OpTypeVector = 23,
  OpTypeArray = 28,
  OpTypeRuntimeArray = 29,
  OpTypeStruct = 30,
  OpTypePointer = 32,
  OpTypeFunction = 33,
  OpTypeForwardPointer = 39,
  OpConstant = 43,
  OpFunction = 54,
  OpFunctionParameter = 55,
  OpFunctionEnd = 56,
  OpFunctionCall = 57,
  OpVariable = 59,
  OpLoad = 61,
  OpAccessChain = 65,
  OpInBoundsAccessChain = 66,
  OpDecorate = 71,
  OpMemberDecorate = 72,
  OpDecorationGroup = 73,
  OpGroupDecorate = 74,
  OpGroupMemberDecorate = 75,
  OpCopyObject = 83,
  OpBitcast = 124,
  OpIAdd = 128,
  OpUnreachable = 255,
  OpNoLine = 317,
  OpModuleProcessed = 330,
  OpExecutionModeId = 331,
  OpDecorateId = 332,
  OpTraceRayKHR = 4445,
  OpExecuteCallableKHR = 4446,
  OpConvertUToAccelerationStructureKHR = 4447,
  OpIgnoreIntersectionKHR = 4448,
  OpTerminateRayKHR = 4449,
  OpTypeRayQueryKHR = 4472,
  OpRayQueryInitializeKHR = 4473,
  OpRayQueryTerminateKHR = 4474,
  OpRayQueryGenerateIntersectionKHR = 4475,
  OpRayQueryConfirmIntersectionKHR = 4476,
  OpRayQueryProceedKHR = 4477,
  OpRayQueryGetIntersectionTypeKHR = 4479,
  OpReportIntersectionKHR = 5334,
  OpRayQueryGetIntersectionTriangleVertexPositionsKHR = 5340,
  OpTypeAccelerationStructureKHR = 5341,
  OpDecorateString = 5632,
  OpMemberDecorateString = 5633,
  OpRayQueryGetRayTMinKHR = 6016,
  OpRayQueryGetIntersectionWorldToObjectKHR = 6032,
};

enum : uint32_t {
  StorageClassUniformConstant = 0,
  StorageClassInput = 1,
  StorageClassPrivate = 6,
  StorageClassStorageBuffer = 12,
  StorageClassCallableDataKHR = 5328,
  StorageClassIncomingCallableDataKHR = 5329,
  StorageClassRayPayloadKHR = 5338,
  StorageClassHitAttributeKHR = 5339,
  StorageClassIncomingRayPayloadKHR = 5342,
  StorageClassShaderRecordBufferKHR = 5343,
};

enum : uint32_t {
  CapabilityLinkage = 5,
  CapabilityInt64 = 11,
  DecorationBlock = 2,
  DecorationBuiltIn = 11,
  DecorationNonWritable = 24,
  DecorationOffset = 35,
  DecorationLinkageAttributes = 41,
  LinkageTypeImport = 1,
  BuiltInInstanceId = 6,
  BuiltInPrimitiveId = 7,
  HeaderWords = 5,
};

bool isRayCapability(uint32_t Cap) {
  switch (Cap) {
  case 4471: // RayQueryProvisionalKHR
  case 4472: // RayQueryKHR
  case 4478: // RayTraversalPrimitiveCullingKHR
  case 4479: // RayTracingKHR
  case 5336: // RayTracingPositionFetchKHR
  case 5353: // RayTracingProvisionalKHR
  case 5391: // RayQueryPositionFetchKHR
  case 6020: // RayCullMaskKHR
    return true;
  default:
    return false;
  }
}

bool isRayExtension(StringRef Name) {
  return Name == "SPV_KHR_ray_tracing" || Name == "SPV_KHR_ray_query" ||
         Name == "SPV_KHR_ray_tracing_position_fetch" ||
         Name == "SPV_KHR_ray_cull_mask";
}

bool isRayExecutionModel(uint32_t Model) {
  return Model >= 5313 && Model <= 5318;
}

bool isRayStorageClass(uint32_t SC) {
  switch (SC) {
  case StorageClassCallableDataKHR:
  case StorageClassIncomingCallableDataKHR:
  case StorageClassRayPayloadKHR:
  case StorageClassHitAttributeKHR:
  case StorageClassIncomingRayPayloadKHR:
  case StorageClassShaderRecordBufferKHR:
    return true;
  default:
    return false;
  }
}

/// The ray-stage built-ins the raising pass materializes.
bool isRayBuiltIn(uint32_t BuiltIn) {
  switch (BuiltIn) {
  case BuiltInInstanceId:
  case BuiltInPrimitiveId:
  case 5319: // LaunchIdKHR
  case 5320: // LaunchSizeKHR
  case 5321: // WorldRayOriginKHR
  case 5322: // WorldRayDirectionKHR
  case 5323: // ObjectRayOriginKHR
  case 5324: // ObjectRayDirectionKHR
  case 5325: // RayTminKHR
  case 5326: // RayTmaxKHR
  case 5327: // InstanceCustomIndexKHR
  case 5330: // ObjectToWorldKHR
  case 5331: // WorldToObjectKHR
  case 5333: // HitKindKHR
  case 5335: // HitTriangleVertexPositionsKHR
  case 5351: // IncomingRayFlagsKHR
  case 5352: // RayGeometryIndexKHR
  case 6021: // CullMaskKHR
    return true;
  default:
    return false;
  }
}

bool isTypeOpcode(uint32_t Op) {
  return (Op >= OpTypeVoid && Op < OpTypeForwardPointer) || Op == 322 ||
         Op == 327 || Op == 4417 || Op == 4456 || Op == OpTypeRayQueryKHR ||
         Op == OpTypeAccelerationStructureKHR || Op == 5358;
}

/// Opcodes of the logical layout's sections before the first type
/// declaration (capabilities through annotations).
bool isPreTypeSectionOpcode(uint32_t Op) {
  switch (Op) {
  case OpNop:
  case OpSourceContinued:
  case OpSource:
  case OpSourceExtension:
  case OpName:
  case OpMemberName:
  case OpString:
  case OpLine:
  case OpNoLine:
  case OpExtension:
  case OpExtInstImport:
  case OpMemoryModel:
  case OpEntryPoint:
  case OpExecutionMode:
  case OpExecutionModeId:
  case OpCapability:
  case OpModuleProcessed:
  case OpDecorate:
  case OpMemberDecorate:
  case OpDecorationGroup:
  case OpGroupDecorate:
  case OpGroupMemberDecorate:
  case OpDecorateId:
  case OpDecorateString:
  case OpMemberDecorateString:
    return true;
  default:
    return false;
  }
}

/// Ray instructions lowered to calls, and whether each has a result.
std::optional<bool> getCallLoweredOpcodeHasResult(uint32_t Op) {
  switch (Op) {
  case OpRayQueryInitializeKHR:
  case OpRayQueryTerminateKHR:
  case OpRayQueryGenerateIntersectionKHR:
  case OpRayQueryConfirmIntersectionKHR:
  case OpTraceRayKHR:
  case OpExecuteCallableKHR:
  case OpIgnoreIntersectionKHR:
  case OpTerminateRayKHR:
    return false;
  case OpRayQueryProceedKHR:
  case OpRayQueryGetIntersectionTypeKHR:
  case OpRayQueryGetIntersectionTriangleVertexPositionsKHR:
  case OpReportIntersectionKHR:
    return true;
  default:
    if (Op >= OpRayQueryGetRayTMinKHR &&
        Op <= OpRayQueryGetIntersectionWorldToObjectKHR)
      return true;
    return std::nullopt;
  }
}

std::string decodeString(ArrayRef<uint32_t> Words, size_t Begin, size_t End) {
  std::string Result;
  for (size_t I = Begin; I < End; ++I)
    for (unsigned Shift = 0; Shift < 32; Shift += 8) {
      char C = static_cast<char>((Words[I] >> Shift) & 0xff);
      if (C == '\0')
        return Result;
      Result.push_back(C);
    }
  return Result;
}

void appendString(SmallVectorImpl<uint32_t> &Out, StringRef Str) {
  size_t Start = Out.size();
  Out.resize(Start + Str.size() / 4 + 1, 0);
  for (size_t I = 0; I < Str.size(); ++I)
    Out[Start + I / 4] |= static_cast<uint32_t>(static_cast<uint8_t>(Str[I]))
                          << ((I % 4) * 8);
}

void emit(SmallVectorImpl<uint32_t> &Out, uint32_t Opcode,
          ArrayRef<uint32_t> Operands) {
  Out.push_back((static_cast<uint32_t>(Operands.size() + 1) << 16) | Opcode);
  Out.append(Operands.begin(), Operands.end());
}

void emitName(SmallVectorImpl<uint32_t> &Out, uint32_t Id, StringRef Name) {
  size_t Start = Out.size();
  Out.push_back(0);
  Out.push_back(Id);
  appendString(Out, Name);
  Out[Start] = (static_cast<uint32_t>(Out.size() - Start) << 16) | OpName;
}

} // namespace

SmallVector<uint32_t> lowerRayTracingOpcodes(ArrayRef<uint32_t> Words) {
  SmallVector<uint32_t> Unchanged(Words);
  if (Words.size() <= HeaderWords)
    return Unchanged;

  // Pass 1: collect types, pointer shapes, variables and decorations.
  bool HasRayCapability = false, HasRayEntry = false;
  bool HasLinkage = false, HasInt64 = false;
  uint32_t VoidType = 0;
  DenseSet<uint32_t> TypeIds, ASTypes, ASArrayTypes, VectorTypes;
  DenseMap<uint32_t, uint32_t> ValueType, ArrayElement, BuiltInOf;
  DenseMap<uint32_t, std::pair<uint32_t, uint32_t>> PointerInfo, GlobalVars;
  SmallVector<uint32_t, 8> GlobalOrder;
  size_t FuncStart = Words.size();
  for (size_t I = HeaderWords; I < Words.size();) {
    uint32_t WC = Words[I] >> 16, Op = Words[I] & 0xffff;
    if (WC == 0 || I + WC > Words.size())
      return Unchanged;
    if (Op == OpFunction && FuncStart == Words.size())
      FuncStart = I;
    if (Op == OpCapability && WC == 2) {
      HasRayCapability |= isRayCapability(Words[I + 1]);
      HasLinkage |= Words[I + 1] == CapabilityLinkage;
      HasInt64 |= Words[I + 1] == CapabilityInt64;
    } else if (Op == OpEntryPoint && WC >= 3) {
      HasRayEntry |= isRayExecutionModel(Words[I + 1]);
    } else if (Op == OpDecorate && WC == 4 &&
               Words[I + 2] == DecorationBuiltIn) {
      BuiltInOf[Words[I + 1]] = Words[I + 3];
    } else if (isTypeOpcode(Op) && WC >= 2) {
      TypeIds.insert(Words[I + 1]);
      if (Op == OpTypeVoid)
        VoidType = Words[I + 1];
      else if (Op == OpTypeAccelerationStructureKHR)
        ASTypes.insert(Words[I + 1]);
      else if (Op == OpTypeVector)
        VectorTypes.insert(Words[I + 1]);
      else if ((Op == OpTypeArray || Op == OpTypeRuntimeArray) && WC >= 3)
        ArrayElement[Words[I + 1]] = Words[I + 2];
      else if (Op == OpTypePointer && WC == 4)
        PointerInfo[Words[I + 1]] = {Words[I + 2], Words[I + 3]};
    } else if (Op == OpVariable && WC >= 4) {
      ValueType[Words[I + 2]] = Words[I + 1];
      if (FuncStart == Words.size()) {
        GlobalVars[Words[I + 2]] = {Words[I + 1], Words[I + 3]};
        GlobalOrder.push_back(Words[I + 2]);
      }
    } else if (WC >= 3 && TypeIds.count(Words[I + 1])) {
      // Every instruction whose first operand is a type <id> has a result
      // type and a result <id>: type <id>s are never used as values.
      ValueType.try_emplace(Words[I + 2], Words[I + 1]);
    }
    I += WC;
  }
  if (!HasRayCapability && ASTypes.empty())
    return Unchanged;
  if (!VoidType || FuncStart == Words.size())
    return Unchanged;

  for (auto [Array, Element] : ArrayElement)
    if (ASTypes.count(Element))
      ASArrayTypes.insert(Array);
  DenseSet<uint32_t> ASDescPointerTypes;
  for (auto &[Ptr, Info] : PointerInfo)
    if (Info.first == StorageClassUniformConstant &&
        (ASTypes.count(Info.second) || ASArrayTypes.count(Info.second)))
      ASDescPointerTypes.insert(Ptr);

  uint32_t Bound = Words[3];
  auto AllocId = [&Bound]() { return Bound++; };

  // Names the raising pass keys on.
  SmallVector<std::pair<uint32_t, std::string>, 8> Renames;
  DenseSet<uint32_t> RenamedIds, RayBuiltInVars;
  for (uint32_t Var : GlobalOrder) {
    auto [PtrType, SC] = GlobalVars[Var];
    std::string Name;
    if (SC == StorageClassInput && HasRayEntry) {
      auto It = BuiltInOf.find(Var);
      if (It != BuiltInOf.end() && isRayBuiltIn(It->second)) {
        Name = ("feme.spv.ray.builtin." + Twine(It->second)).str();
        RayBuiltInVars.insert(Var);
      }
    } else if (SC == StorageClassIncomingRayPayloadKHR) {
      Name = "feme.spv.ray.var.incoming_payload";
    } else if (SC == StorageClassIncomingCallableDataKHR) {
      Name = "feme.spv.ray.var.incoming_callable";
    } else if (SC == StorageClassHitAttributeKHR) {
      Name = "feme.spv.ray.var.hit_attribute";
    } else if (SC == StorageClassShaderRecordBufferKHR) {
      Name = "feme.spv.ray.var.shader_record";
    }
    if (Name.empty())
      continue;
    Renames.push_back({Var, Name});
    RenamedIds.insert(Var);
  }

  // A `Private` twin for every `Input` pointer type a ray built-in (or an
  // access chain into one) may have.
  DenseMap<uint32_t, uint32_t> PrivateTwin;
  if (!RayBuiltInVars.empty())
    for (auto &[Ptr, Info] : PointerInfo)
      if (Info.first == StorageClassInput)
        PrivateTwin[Ptr] = AllocId();

  // The storage-buffer block an acceleration-structure descriptor becomes.
  uint32_t ASBlock = 0, ASAddrPtr = 0, U32Type = 0, U32Zero = 0;
  if (!ASDescPointerTypes.empty()) {
    ASBlock = AllocId();
    ASAddrPtr = AllocId();
    U32Type = AllocId();
    U32Zero = AllocId();
  }
  DenseMap<uint32_t, uint32_t> ASZero;
  for (uint32_t AS : ASTypes)
    ASZero[AS] = AllocId();

  // Pass 2a: rewrite the preamble.
  SmallVector<uint32_t> Preamble(Words.begin(), Words.begin() + HeaderWords);
  if (!HasLinkage)
    emit(Preamble, OpCapability, {CapabilityLinkage});
  if (!HasInt64 && !ASTypes.empty())
    emit(Preamble, OpCapability, {CapabilityInt64});
  bool Flushed = false;
  auto Flush = [&]() {
    Flushed = true;
    for (auto &[Id, Name] : Renames)
      emitName(Preamble, Id, Name);
    if (ASBlock) {
      emit(Preamble, OpDecorate, {ASBlock, DecorationBlock});
      emit(Preamble, OpMemberDecorate, {ASBlock, 0, DecorationOffset, 0});
      emit(Preamble, OpMemberDecorate, {ASBlock, 0, DecorationNonWritable});
    }
  };
  bool EmittedASBlock = false;
  for (size_t I = HeaderWords; I < FuncStart;) {
    uint32_t WC = Words[I] >> 16, Op = Words[I] & 0xffff;
    ArrayRef<uint32_t> Inst = Words.slice(I, WC);
    I += WC;
    if (!Flushed && !isPreTypeSectionOpcode(Op))
      Flush();
    switch (Op) {
    case OpCapability:
      if (isRayCapability(Inst[1]))
        continue;
      break;
    case OpExtension:
      if (isRayExtension(decodeString(Inst, 1, Inst.size())))
        continue;
      break;
    case OpName:
      if (RenamedIds.count(Inst[1]))
        continue;
      break;
    case OpDecorate:
      if (Inst.size() == 4 && Inst[2] == DecorationBuiltIn &&
          RayBuiltInVars.count(Inst[1]))
        continue;
      break;
    case OpTypeRayQueryKHR:
      emit(Preamble, OpTypeInt, {Inst[1], 32, 0});
      continue;
    case OpTypeAccelerationStructureKHR:
      emit(Preamble, OpTypeInt, {Inst[1], 64, 0});
      emit(Preamble, OpConstant, {Inst[1], ASZero[Inst[1]], 0, 0});
      if (ASBlock && !EmittedASBlock) {
        EmittedASBlock = true;
        emit(Preamble, OpTypeStruct, {ASBlock, Inst[1]});
        emit(Preamble, OpTypePointer,
             {ASAddrPtr, StorageClassStorageBuffer, Inst[1]});
        emit(Preamble, OpTypeInt, {U32Type, 32, 0});
        emit(Preamble, OpConstant, {U32Type, U32Zero, 0});
      }
      continue;
    case OpTypeArray:
    case OpTypeRuntimeArray:
      if (ASBlock && ASArrayTypes.count(Inst[1])) {
        SmallVector<uint32_t, 3> Ops(Inst.drop_front());
        Ops[1] = ASBlock;
        emit(Preamble, Op, Ops);
        continue;
      }
      break;
    case OpTypePointer: {
      uint32_t SC = Inst[2], Pointee = Inst[3];
      if (ASDescPointerTypes.count(Inst[1])) {
        emit(Preamble, OpTypePointer,
             {Inst[1], StorageClassStorageBuffer,
              ASTypes.count(Pointee) ? ASBlock : Pointee});
        continue;
      }
      if (isRayStorageClass(SC)) {
        emit(Preamble, OpTypePointer, {Inst[1], StorageClassPrivate, Pointee});
        continue;
      }
      Preamble.append(Inst.begin(), Inst.end());
      if (auto It = PrivateTwin.find(Inst[1]); It != PrivateTwin.end())
        emit(Preamble, OpTypePointer,
             {It->second, StorageClassPrivate, Pointee});
      continue;
    }
    case OpVariable: {
      SmallVector<uint32_t, 4> Ops(Inst.drop_front());
      if (ASDescPointerTypes.count(Ops[0]))
        Ops[2] = StorageClassStorageBuffer;
      else if (isRayStorageClass(Ops[2]))
        Ops[2] = StorageClassPrivate;
      else if (RayBuiltInVars.count(Ops[1])) {
        Ops[0] = PrivateTwin.lookup(Ops[0]);
        Ops[2] = StorageClassPrivate;
      }
      emit(Preamble, OpVariable, Ops);
      continue;
    }
    default:
      break;
    }
    Preamble.append(Inst.begin(), Inst.end());
  }
  if (!Flushed)
    Flush();

  // Pass 2b: rewrite function bodies, synthesizing one `Import` declaration
  // per (opcode, signature).
  SmallVector<uint32_t> Decls, Body;
  StringMap<uint32_t> FunctionTypes, Functions;
  unsigned NextFunction = 0;
  auto GetFunction = [&](uint32_t Opcode, uint32_t ResultType,
                         ArrayRef<uint32_t> ParamTypes) -> uint32_t {
    std::string Sig = (Twine(ResultType) + ":").str();
    for (uint32_t T : ParamTypes)
      Sig += (Twine(T) + ",").str();
    uint32_t &FnType = FunctionTypes[Sig];
    if (!FnType) {
      FnType = AllocId();
      SmallVector<uint32_t, 16> Ops = {FnType, ResultType};
      Ops.append(ParamTypes.begin(), ParamTypes.end());
      emit(Preamble, OpTypeFunction, Ops);
    }
    uint32_t &Fn = Functions[(Twine(Opcode) + "/" + Sig).str()];
    if (Fn)
      return Fn;
    Fn = AllocId();
    std::string Name =
        ("feme.spv.ray.op." + Twine(Opcode) + "." + Twine(NextFunction++))
            .str();
    emitName(Preamble, Fn, Name);
    size_t Start = Preamble.size();
    Preamble.append({0, Fn, DecorationLinkageAttributes});
    appendString(Preamble, Name);
    Preamble.push_back(LinkageTypeImport);
    Preamble[Start] =
        (static_cast<uint32_t>(Preamble.size() - Start) << 16) | OpDecorate;
    emit(Decls, OpFunction, {ResultType, Fn, 0, FnType});
    for (uint32_t T : ParamTypes)
      emit(Decls, OpFunctionParameter, {T, AllocId()});
    emit(Decls, OpFunctionEnd, {});
    return Fn;
  };

  DenseSet<uint32_t> BuiltInPointers = RayBuiltInVars;
  for (size_t I = FuncStart; I < Words.size();) {
    uint32_t WC = Words[I] >> 16, Op = Words[I] & 0xffff;
    ArrayRef<uint32_t> Inst = Words.slice(I, WC);
    I += WC;

    if ((Op == OpAccessChain || Op == OpInBoundsAccessChain ||
         Op == OpCopyObject) &&
        WC >= 4 && BuiltInPointers.count(Inst[3])) {
      SmallVector<uint32_t, 8> Ops(Inst.drop_front());
      if (uint32_t Twin = PrivateTwin.lookup(Ops[0]))
        Ops[0] = Twin;
      BuiltInPointers.insert(Ops[1]);
      emit(Body, Op, Ops);
      continue;
    }

    if (Op == OpLoad && WC >= 4 && ASBlock) {
      auto It = ValueType.find(Inst[3]);
      if (It != ValueType.end() && ASDescPointerTypes.count(It->second) &&
          ASTypes.count(PointerInfo.lookup(It->second).second)) {
        uint32_t Addr = AllocId();
        emit(Body, OpAccessChain, {ASAddrPtr, Addr, Inst[3], U32Zero});
        emit(Body, OpLoad, {Inst[1], Inst[2], Addr});
        continue;
      }
    }

    if (Op == OpConvertUToAccelerationStructureKHR && WC == 4) {
      uint32_t SrcType = ValueType.lookup(Inst[3]);
      if (ASTypes.count(Inst[1]) && SrcType) {
        // A `uvec2` source bitcasts; a 64-bit scalar is already the address.
        if (VectorTypes.count(SrcType))
          emit(Body, OpBitcast, {Inst[1], Inst[2], Inst[3]});
        else
          emit(Body, OpIAdd, {Inst[1], Inst[2], Inst[3], ASZero[Inst[1]]});
        continue;
      }
    }

    std::optional<bool> HasResult = getCallLoweredOpcodeHasResult(Op);
    if (!HasResult) {
      Body.append(Inst.begin(), Inst.end());
      continue;
    }
    uint32_t ResultType = *HasResult ? Inst[1] : VoidType;
    uint32_t Result = *HasResult ? Inst[2] : AllocId();
    ArrayRef<uint32_t> Args = Inst.drop_front(*HasResult ? 3 : 1);
    SmallVector<uint32_t, 12> ParamTypes;
    for (uint32_t Arg : Args) {
      uint32_t T = ValueType.lookup(Arg);
      if (!T)
        break;
      ParamTypes.push_back(T);
    }
    if (ParamTypes.size() != Args.size()) {
      // Unresolvable operand: leave it for the deserializer to reject.
      Body.append(Inst.begin(), Inst.end());
      continue;
    }
    uint32_t Fn = GetFunction(Op, ResultType, ParamTypes);
    SmallVector<uint32_t, 16> Ops = {ResultType, Result, Fn};
    Ops.append(Args.begin(), Args.end());
    emit(Body, OpFunctionCall, Ops);
    if (Op == OpIgnoreIntersectionKHR || Op == OpTerminateRayKHR)
      emit(Body, OpUnreachable, {});
  }

  SmallVector<uint32_t> Result(std::move(Preamble));
  Result.append(Decls.begin(), Decls.end());
  Result.append(Body.begin(), Body.end());
  Result[3] = Bound;
  return Result;
}

} // namespace feme::spirv_import
