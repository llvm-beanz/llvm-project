//===- OpRaising.cpp - Raise dx.op.* calls to idiomatic LLVM IR ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/DXIL/OpRaising.h"
#include "feme/Transforms/DXIL/LinAlgOps.h"
#include "feme/Transforms/DXIL/NodeRaising.h"

#include "ResourceMetadata.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/FloatingPointMode.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/DXILResource.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/DXILABI.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"
#include <array>
#include <limits>
#include <optional>

using namespace llvm;
using namespace feme::dxil;

namespace {

/// A DXIL opcode (see `llvm/lib/Target/DirectX/DXIL.td`) that this pass
/// knows how to raise, and the single LLVM intrinsic call it was lowered
/// from. The opcode values below are DXIL's frozen wire-format encoding (the
/// numeric literal in each `DXILOp<N, ...>` tablegen definition), not
/// something FeMe controls or that changes across DXIL versions, so they are
/// safe to hard-code here rather than needing a dependency on the
/// DirectX-target-private generated tables that back `llvm::dxil::OpCode`.
struct RaisableOp {
  unsigned Opcode;
  Intrinsic::ID ID;
  /// Whether this intrinsic is overloaded on its (sole, after the opcode)
  /// operand's type, i.e. whether `getOrInsertDeclaration` needs that type
  /// passed as an explicit overload argument.
  bool Overloaded;
};

// All entries below were confirmed against LLVM's own `-dxil-op-lower` pass
// (the forward direction this pass inverts): for each row, a small `.ll`
// with the listed intrinsic call was run through `opt -S -dxil-op-lower`
// and the resulting `dx.op.*` call's opcode/signature cross-checked against
// `llvm/lib/Target/DirectX/DXIL.td`, rather than trusting the `.td` file's
// opcode-to-intrinsic-name association alone (a handful of ops -- e.g.
// `FMad`/`Fma`, both `tertiary`-shaped -- select their source intrinsic via
// dedicated C++ in `DXILOpLowering.cpp`, not a declarative `intrinsics =`
// list, so reading the `.td` file alone would have been insufficient).
//
// This covers every DXIL op with a direct, context-free mapping to a single
// LLVM intrinsic call, regardless of arity (unary/binary/tertiary/wider,
// e.g. `Dot2`..`Dot4`) or DXIL's "class" grouping (`unary`, `binary`,
// `tertiary`, `dot2`, ... are grouping-only; this pass doesn't need to
// distinguish them, since `raiseCall` below handles any argument count
// uniformly). Opcodes intentionally NOT covered by *this* table (documented
// in feme/docs/Design.md) either:
//  - pick their source intrinsic based on an extra "kind"/flag operand
//    rather than the opcode alone -- `Barrier`'s mode flags are covered by
//    `raiseBarrierCall`/`RaisableBarriers` below (required for the CPU
//    target, see feme/docs/FeMeCPUDesign.md's "Raised IR prerequisites");
//    `WaveActiveOp`/`WavePrefixOp`'s reduce-kind/signedness flag pair is
//    covered by `raiseReduceOpCall`/`RaisableReduceOp`; `WaveActiveBit`'s
//    bitwise-op flag is covered by `raiseWaveActiveBitCall`/`RaisableBitOp`;
//    and `QuadOp`'s direction flag is covered by `raiseQuadOpCall`/
//    `RaisableQuadOp` (roadmap step R4) -- or
//  - are resource-handle ops, which need `llvm::hlsl`-style resource
//    metadata reconstruction (`CreateHandle`, `AnnotateHandle`,
//    `CreateHandleFromBinding`, buffer/texture loads and stores, ...) --
//    those are covered by the separate `ResourceOps` table below instead.
// Ops that return an aggregate needing `extractvalue` reconstruction
// (`IMul`/`UMul`, `UAddc`, `SplitDouble`, `WaveActiveBallot`) are covered by
// the separate `AggregateOps` table/`raiseAggregateCall` below instead of
// this one, since they need per-`extractvalue` rewriting rather than a
// whole-value `replaceAllUsesWith` (see `RaisableAggregateOp`'s comment).
// clang-format off
static const RaisableOp DirectOps[] = {
    // Scalar unary math raised to a standard LLVM intrinsic.
    {6, Intrinsic::fabs, true},              // Abs
    {7, Intrinsic::dx_saturate, true},       // Saturate
    {8, Intrinsic::dx_isnan, true},          // IsNan
    {9, Intrinsic::dx_isinf, true},          // IsInf
    {12, Intrinsic::cos, true},              // Cos
    {13, Intrinsic::sin, true},              // Sin
    {14, Intrinsic::tan, true},              // Tan
    {15, Intrinsic::acos, true},             // ACos
    {16, Intrinsic::asin, true},             // ASin
    {17, Intrinsic::atan, true},             // ATan
    {18, Intrinsic::cosh, true},             // HCos
    {19, Intrinsic::sinh, true},             // HSin
    {20, Intrinsic::tanh, true},             // HTan
    {21, Intrinsic::exp2, true},             // Exp2
    {22, Intrinsic::dx_frac, true},          // Frac
    {23, Intrinsic::log2, true},             // Log2
    {24, Intrinsic::sqrt, true},             // Sqrt
    {25, Intrinsic::dx_rsqrt, true},         // RSqrt
    {26, Intrinsic::roundeven, true},        // Round (round-to-nearest-even)
    {27, Intrinsic::floor, true},            // Floor
    {28, Intrinsic::ceil, true},             // Ceil
    {29, Intrinsic::trunc, true},            // Trunc
    {30, Intrinsic::bitreverse, true},       // Rbits
    {31, Intrinsic::ctpop, true},            // CountBits
    {32, Intrinsic::dx_firstbitlow, true},   // FirstbitLo
    {33, Intrinsic::dx_firstbituhigh, true}, // FirstbitHi
    {34, Intrinsic::dx_firstbitshigh, true}, // FirstbitSHi

    // Scalar binary math, overloaded on the (shared) operand type.
    {35, Intrinsic::maxnum, true}, // FMax
    {36, Intrinsic::minnum, true}, // FMin
    {37, Intrinsic::smax, true},   // SMax
    {38, Intrinsic::smin, true},   // SMin
    {39, Intrinsic::umax, true},   // UMax
    {40, Intrinsic::umin, true},   // UMin

    // Scalar tertiary (multiply-add family) math.
    {46, Intrinsic::fmuladd, true}, // FMad
    {47, Intrinsic::fma, true},     // Fma (DXIL1_0: double-only overload)
    {48, Intrinsic::dx_imad, true}, // IMad
    {49, Intrinsic::dx_umad, true}, // UMad

    // Vector dot products: fixed arg count (2/3/4 float pairs), overloaded
    // on the (shared) operand type.
    {54, Intrinsic::dx_dot2, true}, // Dot2
    {55, Intrinsic::dx_dot3, true}, // Dot3
    {56, Intrinsic::dx_dot4, true}, // Dot4

    // SM6.9's unified, arity-agnostic vector dot product: unlike Dot2..Dot4
    // above (which take 2*N separate scalar operands), FDot takes its two
    // operand *vectors* directly (`int_dx_fdot`'s signature), so a single
    // opcode covers every vector width DXC emits it for (see
    // `dx.op.dot.v2f32`/`dx.op.dot.v3f32` in a `-T cs_6_9` shader that calls
    // HLSL's `dot()`). It still fits this table's generic `raiseCall` path:
    // the overload key is still the (sole) first operand's type.
    {311, Intrinsic::dx_fdot, true}, // FDot

    // Pixel-shader-family screen-space derivatives. Like the arithmetic ops
    // above, raising doesn't need to re-validate DXIL's stage restrictions
    // (pixel/library/mesh/amplification/node) -- these calls are only
    // reachable here if `DXILOpLowering` already legally produced them.
    {83, Intrinsic::dx_ddx_coarse, true}, // DerivCoarseX
    {84, Intrinsic::dx_ddy_coarse, true}, // DerivCoarseY
    {85, Intrinsic::dx_ddx_fine, true},   // DerivFineX
    {86, Intrinsic::dx_ddy_fine, true},   // DerivFineY

    // Thread/wave/quad queries: fixed i32 (or no) operands, never overloaded.
    {93, Intrinsic::dx_thread_id, false},                    // ThreadId
    {94, Intrinsic::dx_group_id, false},                     // GroupId
    {95, Intrinsic::dx_thread_id_in_group, false},            // ThreadIdInGroup
    {96, Intrinsic::dx_flattened_thread_id_in_group, false},  // FlattenedThreadIdInGroup
    {101, Intrinsic::dx_asdouble, true},                      // MakeDouble (overloaded on the i32 operand type)
    {110, Intrinsic::dx_wave_is_first_lane, false},           // WaveIsFirstLane
    {111, Intrinsic::dx_wave_getlaneindex, false},            // WaveGetLaneIndex
    {112, Intrinsic::dx_wave_get_lane_count, false},          // WaveGetLaneCount
    {113, Intrinsic::dx_wave_any, false},                     // WaveActiveAnyTrue
    {114, Intrinsic::dx_wave_all, false},                     // WaveActiveAllTrue
    {115, Intrinsic::dx_wave_all_equal, true},                // WaveActiveAllEqual (overloaded on the operand, not the i1 result)
    {117, Intrinsic::dx_wave_readlane, true},                 // WaveReadLaneAt
    {118, Intrinsic::dx_wave_readlane_first, true},           // WaveReadLaneFirst
    {130, Intrinsic::dx_legacyf32tof16, true},                // LegacyF32ToF16 (overloaded on the float operand, though DXIL only uses f32)
    {131, Intrinsic::dx_legacyf16tof32, true},                // LegacyF16ToF32 (overloaded on the int operand, though DXIL only uses i32)
    {135, Intrinsic::dx_wave_active_countbits, false},        // WaveAllBitCount
    {136, Intrinsic::dx_wave_prefix_bit_count, false},        // WavePrefixBitCount

    // Fixed-shape ops with no overload at all.
    {82, Intrinsic::dx_discard, false},          // Discard
    {162, Intrinsic::dx_dot2add, false},         // Dot2AddHalf
    {163, Intrinsic::dx_dot4add_i8packed, false}, // Dot4AddI8Packed
    {164, Intrinsic::dx_dot4add_u8packed, false}, // Dot4AddU8Packed
};
// clang-format on

const RaisableOp *lookupRaisableOp(unsigned Opcode) {
  for (const RaisableOp &Op : DirectOps)
    if (Op.Opcode == Opcode)
      return &Op;
  return nullptr;
}

/// Raises the `IsFinite` (opcode 10) and `IsNormal` (opcode 11) DXIL ops.
/// Unlike `IsNaN`/`IsInf` (which round-trip through their own dedicated
/// `llvm.dx.isnan`/`llvm.dx.isinf` intrinsics), `DXILOpLowering` lowers both
/// of these from the generic `llvm.is.fpclass` intrinsic, selecting the
/// DXIL op via the `FPClassTest` bitmask in `is.fpclass`'s second operand
/// (`fcFinite` -> `IsFinite`, `fcNormal` -> `IsNormal`; see
/// `DXILOpLowering::lowerIsFPClass`). Raising therefore has to reconstruct
/// that second (mask) operand rather than a simple opcode -> intrinsic
/// lookup, so it doesn't fit the table-driven `raiseCall` path above.
bool raiseIsFPClassCall(CallInst &CI, unsigned Opcode) {
  if (CI.arg_size() != 2)
    return false;
  FPClassTest Mask = Opcode == 10 ? fcFinite : fcNormal;

  Module &M = *CI.getModule();
  IRBuilder<> Builder(&CI);
  Function *IsFPClassFn = Intrinsic::getOrInsertDeclaration(
      &M, Intrinsic::is_fpclass, {CI.getArgOperand(1)->getType()});
  CallInst *NewCall = Builder.CreateCall(
      IsFPClassFn, {CI.getArgOperand(1), Builder.getInt32(Mask)}, CI.getName());
  CI.replaceAllUsesWith(NewCall);
  CI.eraseFromParent();
  return true;
}

bool raiseBitcastCall(CallInst &CI, unsigned Opcode) {
  if (CI.arg_size() != 2)
    return false;
  Value *Source = CI.getArgOperand(1);
  bool ToFloat = Opcode == 126;
  if (ToFloat
          ? (!Source->getType()->isIntegerTy(32) || !CI.getType()->isFloatTy())
          : (!Source->getType()->isFloatTy() || !CI.getType()->isIntegerTy(32)))
    return false;
  IRBuilder<> Builder(&CI);
  Value *Cast = Builder.CreateBitCast(Source, CI.getType(), CI.getName());
  CI.replaceAllUsesWith(Cast);
  CI.eraseFromParent();
  return true;
}

/// Raises the SM 6.6 `Pack4x8` (220): the four 32- or 16-bit operands are
/// truncated (mode 0), clamped to [0, 255] (mode 1) or clamped to
/// [-128, 127] (mode 2), and their low bytes packed into an i32, x lowest.
bool raisePack4x8Call(CallInst &CI) {
  if (CI.arg_size() != 6)
    return false;
  auto *Mode = dyn_cast<ConstantInt>(CI.getArgOperand(1));
  if (!Mode || Mode->getZExtValue() > 2 || !CI.getType()->isIntegerTy(32))
    return false;
  Type *ElemTy = CI.getArgOperand(2)->getType();
  if (!ElemTy->isIntegerTy(16) && !ElemTy->isIntegerTy(32))
    return false;
  for (unsigned K = 1; K != 4; ++K)
    if (CI.getArgOperand(2 + K)->getType() != ElemTy)
      return false;
  IRBuilder<> B(&CI);
  Value *Packed = B.getInt32(0);
  for (unsigned K = 0; K != 4; ++K) {
    Value *Elem = CI.getArgOperand(2 + K);
    if (Mode->getZExtValue() != 0) {
      bool Unsigned = Mode->getZExtValue() == 1;
      Elem = B.CreateBinaryIntrinsic(
          Intrinsic::smax, Elem,
          ConstantInt::getSigned(ElemTy, Unsigned ? 0 : -128));
      Elem = B.CreateBinaryIntrinsic(
          Intrinsic::smin, Elem,
          ConstantInt::getSigned(ElemTy, Unsigned ? 255 : 127));
    }
    Value *Byte =
        B.CreateZExt(B.CreateTrunc(Elem, B.getInt8Ty()), B.getInt32Ty());
    Packed = B.CreateOr(Packed, B.CreateShl(Byte, 8 * K));
  }
  CI.replaceAllUsesWith(Packed);
  CI.eraseFromParent();
  return true;
}

/// Raises the SM 6.6 `Unpack4x8` (219): byte k of the packed i32 is zero-
/// (mode 0) or sign-extended (mode 1) into element k of the returned
/// four-element struct of i32 or i16.
bool raiseUnpack4x8Call(CallInst &CI) {
  if (CI.arg_size() != 3)
    return false;
  auto *Mode = dyn_cast<ConstantInt>(CI.getArgOperand(1));
  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!Mode || Mode->getZExtValue() > 1 || !RetTy ||
      RetTy->getNumElements() != 4 ||
      !CI.getArgOperand(2)->getType()->isIntegerTy(32))
    return false;
  Type *ElemTy = RetTy->getElementType(0);
  if (!ElemTy->isIntegerTy(16) && !ElemTy->isIntegerTy(32))
    return false;
  SmallVector<ExtractValueInst *, 4> Extracts;
  for (User *U : CI.users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] >= 4)
      return false;
    Extracts.push_back(EV);
  }
  IRBuilder<> B(&CI);
  std::array<Value *, 4> Elems;
  for (unsigned K = 0; K != 4; ++K) {
    Value *Byte =
        B.CreateTrunc(B.CreateLShr(CI.getArgOperand(2), 8 * K), B.getInt8Ty());
    Elems[K] = Mode->isZero() ? B.CreateZExt(Byte, ElemTy)
                              : B.CreateSExt(Byte, ElemTy);
  }
  for (ExtractValueInst *EV : Extracts) {
    EV->replaceAllUsesWith(Elems[EV->getIndices()[0]]);
    EV->eraseFromParent();
  }
  CI.eraseFromParent();
  return true;
}

/// Raises `Ibfe` (51), `Ubfe` (52) and `Bfi` (53), which have no LLVM
/// intrinsic, to the shifts and masks Direct3D defines them by. Width and
/// offset use their low five bits.
bool raiseBitFieldCall(CallInst &CI, unsigned Opcode) {
  if (CI.arg_size() != (Opcode == 53 ? 5u : 4u) ||
      !CI.getType()->isIntegerTy(32))
    return false;
  IRBuilder<> B(&CI);
  Type *Ty = CI.getType();
  Constant *Low5 = ConstantInt::get(Ty, 31);
  Constant *ThirtyTwo = ConstantInt::get(Ty, 32);
  Constant *Zero = ConstantInt::get(Ty, 0);
  Value *Width = B.CreateAnd(CI.getArgOperand(1), Low5);
  Value *Offset = B.CreateAnd(CI.getArgOperand(2), Low5);
  Value *Source = CI.getArgOperand(3);
  Value *Result;
  if (Opcode == 53) {
    Value *Ones = B.CreateSub(B.CreateShl(ConstantInt::get(Ty, 1), Width),
                              ConstantInt::get(Ty, 1));
    Value *Mask = B.CreateShl(Ones, Offset);
    Value *Inserted = B.CreateAnd(B.CreateShl(Source, Offset), Mask);
    Value *Kept = B.CreateAnd(CI.getArgOperand(4), B.CreateNot(Mask));
    Result = B.CreateOr(Inserted, Kept);
  } else {
    bool Signed = Opcode == 51;
    Value *End = B.CreateAdd(Width, Offset);
    // Left-align the field, then shift it down; a field reaching bit 31
    // is only shifted down by its offset. The shift amounts stay below 32
    // whenever their result is selected.
    Value *Up =
        B.CreateShl(Source, B.CreateAnd(B.CreateSub(ThirtyTwo, End), Low5));
    Value *Down = B.CreateAnd(B.CreateSub(ThirtyTwo, Width), Low5);
    Value *Inside = Signed ? B.CreateAShr(Up, Down) : B.CreateLShr(Up, Down);
    Value *Tail =
        Signed ? B.CreateAShr(Source, Offset) : B.CreateLShr(Source, Offset);
    Result = B.CreateSelect(B.CreateICmpULT(End, ThirtyTwo), Inside, Tail);
    Result = B.CreateSelect(B.CreateICmpEQ(Width, Zero), Zero, Result);
  }
  Result->takeName(&CI);
  CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
  return true;
}

/// Maps a DXIL `dxil::ElementType` (the wire-format element type encoded in
/// `AnnotateHandle`'s `ResourceProperties` operand, see
/// `llvm/include/llvm/Support/DXILABI.h`) to the LLVM scalar type used as a
/// resource target extension type's element type parameter (see
/// `llvm/include/llvm/Analysis/DXILResource.h`'s `TypedBufferExtType`).
/// UNORM/SNORM kinds map to their underlying floating-point type: the
/// qualifier describes the view's storage format, which the runtime's
/// format conversion already applies, so shader-visible values are plain
/// floats. Returns nullptr for the packed-8x32 formats, which this pass
/// doesn't (yet) reconstruct.
Type *getElementLLVMType(dxil::ElementType ET, LLVMContext &Ctx) {
  switch (ET) {
  case dxil::ElementType::I1:
    return Type::getInt1Ty(Ctx);
  case dxil::ElementType::I16:
  case dxil::ElementType::U16:
    return Type::getInt16Ty(Ctx);
  case dxil::ElementType::I32:
  case dxil::ElementType::U32:
    return Type::getInt32Ty(Ctx);
  case dxil::ElementType::I64:
  case dxil::ElementType::U64:
    return Type::getInt64Ty(Ctx);
  case dxil::ElementType::F16:
  case dxil::ElementType::SNormF16:
  case dxil::ElementType::UNormF16:
    return Type::getHalfTy(Ctx);
  case dxil::ElementType::F32:
  case dxil::ElementType::SNormF32:
  case dxil::ElementType::UNormF32:
    return Type::getFloatTy(Ctx);
  case dxil::ElementType::F64:
  case dxil::ElementType::SNormF64:
  case dxil::ElementType::UNormF64:
    return Type::getDoubleTy(Ctx);
  default:
    return nullptr;
  }
}

/// Widens \p ScalarTy into the vector type a TypedBuffer's `Word1`
/// component-count field (bits 8-15; see `ResourceInfo::getAnnotateProps`)
/// calls for: e.g. a `RWBuffer<float4>` reports a `CompCount` of 4, not the
/// bare scalar `getElementLLVMType` returns on its own, so that width has to
/// be recovered here to reconstruct the element type raiseTypedBufferStore/
/// raiseTypedBufferLoad expect to see. Returns nullptr if \p ScalarTy itself
/// is null (an unreconstructed component type) or `CompCount` is 0, which
/// never occurs for a real typed resource.
Type *widenToTypedBufferElement(Type *ScalarTy, uint64_t Word1) {
  uint32_t CompCount = (Word1 >> 8) & 0xFF;
  if (!ScalarTy || CompCount == 0)
    return nullptr;
  return CompCount > 1 ? cast<Type>(FixedVectorType::get(ScalarTy, CompCount))
                       : ScalarTy;
}

/// `TypedBufferExtType::isSigned()` distinguishes signed/unsigned *integer*
/// formats (`I32` vs `U32`), which `dxil::ElementType` already encodes
/// directly -- so this only needs to special-case the `U*` element kinds.
/// For non-integer element types (float, and the not-yet-reconstructed
/// norm/packed kinds) DXIL's wire format has no separate signedness bit at
/// all, so `true` here is an inherent-to-the-format best effort, not a
/// recoverable fact -- it doesn't affect codegen for those element types.
bool isSignedElementType(dxil::ElementType ET) {
  switch (ET) {
  case dxil::ElementType::U16:
  case dxil::ElementType::U32:
  case dxil::ElementType::U64:
    return false;
  default:
    return true;
  }
}

/// Reads \p V as a constant `i32`/`i8`, or returns `std::nullopt` if it isn't
/// one (e.g. because the resource binding isn't fully constant-folded, which
/// this pass doesn't attempt to reason about further).
std::optional<uint64_t> getConstInt(const Value *V) {
  if (const auto *CI = dyn_cast<ConstantInt>(V))
    return CI->getZExtValue();
  return std::nullopt;
}

/// Returns \p V read as a constant struct with exactly \p NumFields fields,
/// or nullptr if it isn't one. `CreateHandleFromBinding`'s `%dx.types.
/// ResBind`/`AnnotateHandle`'s `%dx.types.ResourceProperties` struct operands
/// are `ConstantStruct`s in general, but LLVM folds an *all-zero* struct
/// literal (e.g. the very common `t0`/`u0`/space-0 binding, whose `LowerBound`
/// /`UpperBound`/`Space` fields -- or `s0`'s `Word0`/`Word1` -- are then all
/// zero) into a `ConstantAggregateZero` instead, a different `Constant`
/// subclass `dyn_cast<ConstantStruct>` alone does not recognize. Callers read
/// fields back out via `Constant::getAggregateElement`, which (unlike
/// `ConstantStruct::getOperand`) already handles both subclasses uniformly.
Constant *getConstStruct(Value *V, unsigned NumFields) {
  auto *C = dyn_cast<Constant>(V);
  auto *Ty = C ? dyn_cast<StructType>(C->getType()) : nullptr;
  if (!Ty || Ty->getNumElements() != NumFields)
    return nullptr;
  return C;
}

/// The `Barrier` DXIL op's (opcode 80) constant mode operand -> the LLVM
/// intrinsic it was lowered from (see `Barrier`'s `intrinsics` list in
/// `llvm/lib/Target/DirectX/DXIL.td`, which enumerates exactly these six
/// mode values -- this table is that list's inverse). `Barrier` is a
/// required raised operation for the CPU target (see the "Raised IR
/// prerequisites" section of feme/docs/FeMeCPUDesign.md): every one of
/// these six intrinsics is what feme::cpu::EntryWrapperPass's barrier
/// region splitting (Phase 6) will eventually consume.
struct RaisableBarrier {
  uint64_t Mode;
  Intrinsic::ID ID;
};
// clang-format off
static const RaisableBarrier RaisableBarriers[] = {
    {2, Intrinsic::dx_device_memory_barrier},
    {3, Intrinsic::dx_device_memory_barrier_with_group_sync},
    {8, Intrinsic::dx_group_memory_barrier},
    {9, Intrinsic::dx_group_memory_barrier_with_group_sync},
    {10, Intrinsic::dx_all_memory_barrier},
    {11, Intrinsic::dx_all_memory_barrier_with_group_sync},
};
// clang-format on

/// Raises a `dx.op.barrier` (opcode 80) call, selecting the LLVM intrinsic
/// via its constant mode operand rather than the opcode alone (see
/// `RaisableBarriers` above), so it doesn't fit the table-driven `raiseCall`
/// path.
bool raiseBarrierCall(CallInst &CI) {
  if (CI.arg_size() != 2)
    return false;
  std::optional<uint64_t> Mode = getConstInt(CI.getArgOperand(1));
  if (!Mode)
    return false;

  for (const RaisableBarrier &B : RaisableBarriers) {
    if (B.Mode != *Mode)
      continue;
    IRBuilder<> Builder(&CI);
    Function *BarrierFn =
        Intrinsic::getOrInsertDeclaration(CI.getModule(), B.ID);
    Builder.CreateCall(BarrierFn);
    CI.eraseFromParent();
    return true;
  }
  return false; // An unrecognized mode: leave the call unmodified.
}

/// Raises SM 6.8 `BarrierByMemoryType` (244: memory-type flags, semantic
/// flags) or `BarrierByMemoryHandle` (245: UAV handle, semantic flags) onto
/// the same six barrier intrinsics `Barrier` (80) raises to. The memory side
/// picks group (groupshared only), device (UAV or node memory, or a UAV
/// handle) or all (both) memory; the `GroupSync` semantic flag (bit 0) picks
/// the `_with_group_sync` form. Scope flags only narrow visibility, so the
/// raised barrier is at least as strong as the requested one. A barrier
/// naming no memory and no sync is a no-op and is erased.
bool raiseBarrierByMemoryCall(CallInst &CI, bool IsHandle) {
  if (CI.arg_size() != 3)
    return false;
  std::optional<uint64_t> Semantics = getConstInt(CI.getArgOperand(2));
  if (!Semantics)
    return false;
  constexpr uint64_t UAVMemory = 1, GroupSharedMemory = 2, NodeMemory = 0xC;
  constexpr uint64_t GroupSync = 1;
  uint64_t MemoryTypes = UAVMemory;
  if (!IsHandle) {
    std::optional<uint64_t> Flags = getConstInt(CI.getArgOperand(1));
    if (!Flags)
      return false;
    MemoryTypes = *Flags;
  }
  bool Device = MemoryTypes & (UAVMemory | NodeMemory);
  bool Group = MemoryTypes & GroupSharedMemory;
  bool Sync = *Semantics & GroupSync;
  // The handle only names the memory. Drop it with the call once unused: an
  // already-raised handle is a `dx.resource.casthandle` call, which is not
  // trivially dead, and its aggregate result cannot be widened.
  auto *Handle =
      IsHandle ? dyn_cast<Instruction>(CI.getArgOperand(1)) : nullptr;
  auto Erase = [&] {
    CI.eraseFromParent();
    if (!Handle || !Handle->use_empty())
      return;
    SmallVector<Value *, 2> Operands(Handle->operands());
    Handle->eraseFromParent();
    for (Value *Op : Operands)
      RecursivelyDeleteTriviallyDeadInstructions(Op);
  };
  if (!Device && !Group && !Sync) {
    Erase();
    return true;
  }
  Intrinsic::ID ID;
  if (Device && Group)
    ID = Sync ? Intrinsic::dx_all_memory_barrier_with_group_sync
              : Intrinsic::dx_all_memory_barrier;
  else if (Device)
    ID = Sync ? Intrinsic::dx_device_memory_barrier_with_group_sync
              : Intrinsic::dx_device_memory_barrier;
  else
    ID = Sync ? Intrinsic::dx_group_memory_barrier_with_group_sync
              : Intrinsic::dx_group_memory_barrier;
  IRBuilder<> Builder(&CI);
  Builder.CreateCall(Intrinsic::getOrInsertDeclaration(CI.getModule(), ID));
  Erase();
  return true;
}

/// The `WaveOpKind_*`/`SignedOpKind_*`/`WaveBitOpKind_*`/`QuadOpKind_*`
/// `defvar`s `WaveActiveOp`/`WaveActiveBit`/`WavePrefixOp`/`QuadOp` select
/// their source intrinsic with (see the `defvar`s of the same name in
/// `llvm/lib/Target/DirectX/DXIL.td`, alongside each op's definition).
/// Mirrored here as plain constants (rather than an `enum class`) so they
/// compare directly against the `uint64_t` `getConstInt` reads off the
/// call's flag operand(s).
constexpr uint64_t WaveOpKind_Sum = 0;
constexpr uint64_t WaveOpKind_Product = 1;
constexpr uint64_t WaveOpKind_Min = 2;
constexpr uint64_t WaveOpKind_Max = 3;

constexpr uint64_t WaveBitOpKind_And = 0;
constexpr uint64_t WaveBitOpKind_Or = 1;
constexpr uint64_t WaveBitOpKind_Xor = 2;

constexpr uint64_t SignedOpKind_Signed = 0;
constexpr uint64_t SignedOpKind_Unsigned = 1;

constexpr uint64_t QuadOpKind_ReadAcrossX = 0;
constexpr uint64_t QuadOpKind_ReadAcrossY = 1;
constexpr uint64_t QuadOpKind_ReadAcrossDiagonal = 2;

/// `WaveActiveOp` (opcode 119) and `WavePrefixOp` (opcode 121) both select
/// their source intrinsic from the same pair of Int8Ty flag operands -- a
/// `WaveOpKind_*` reduce/scan kind, then a `SignedOpKind_*` signedness --
/// rather than the opcode alone (see each op's `intrinsics` list in
/// `llvm/lib/Target/DirectX/DXIL.td`). `WavePrefixOp` only ever selects
/// `Sum`/`Product` (DXIL has no prefix min/max), so this table's four
/// `WavePrefixOp` rows are exactly that DXIL.td subset, not an omission
/// here.
struct RaisableReduceOp {
  unsigned Opcode;
  uint64_t OpKind;
  uint64_t SignKind;
  Intrinsic::ID ID;
};

// clang-format off
static const RaisableReduceOp ReduceOps[] = {
    // WaveActiveOp (119): reduces its operand across the whole wave.
    {119, WaveOpKind_Sum, SignedOpKind_Signed, Intrinsic::dx_wave_reduce_sum},
    {119, WaveOpKind_Sum, SignedOpKind_Unsigned, Intrinsic::dx_wave_reduce_usum},
    {119, WaveOpKind_Product, SignedOpKind_Signed, Intrinsic::dx_wave_product},
    {119, WaveOpKind_Product, SignedOpKind_Unsigned, Intrinsic::dx_wave_uproduct},
    {119, WaveOpKind_Max, SignedOpKind_Signed, Intrinsic::dx_wave_reduce_max},
    {119, WaveOpKind_Max, SignedOpKind_Unsigned, Intrinsic::dx_wave_reduce_umax},
    {119, WaveOpKind_Min, SignedOpKind_Signed, Intrinsic::dx_wave_reduce_min},
    {119, WaveOpKind_Min, SignedOpKind_Unsigned, Intrinsic::dx_wave_reduce_umin},
    // WavePrefixOp (121): an exclusive scan of the same reduction, one wave
    // lane at a time.
    {121, WaveOpKind_Sum, SignedOpKind_Signed, Intrinsic::dx_wave_prefix_sum},
    {121, WaveOpKind_Sum, SignedOpKind_Unsigned, Intrinsic::dx_wave_prefix_usum},
    {121, WaveOpKind_Product, SignedOpKind_Signed, Intrinsic::dx_wave_prefix_product},
    {121, WaveOpKind_Product, SignedOpKind_Unsigned, Intrinsic::dx_wave_prefix_uproduct},
};
// clang-format on

const RaisableReduceOp *lookupRaisableReduceOp(unsigned Opcode, uint64_t OpKind,
                                               uint64_t SignKind) {
  for (const RaisableReduceOp &Op : ReduceOps)
    if (Op.Opcode == Opcode && Op.OpKind == OpKind && Op.SignKind == SignKind)
      return &Op;
  return nullptr;
}

/// Raises a `dx.op.waveActiveOp`/`dx.op.wavePrefixOp` (opcodes 119/121)
/// call, selecting the LLVM intrinsic via its two constant flag operands
/// (see `RaisableReduceOp` above) rather than the opcode alone, so it
/// doesn't fit the table-driven `raiseCall` path. Both intrinsics are
/// overloaded on the value operand's type, matching `OverloadTy` in
/// `WaveActiveOp`/`WavePrefixOp`'s DXIL.td definition.
bool raiseReduceOpCall(CallInst &CI, unsigned Opcode) {
  if (CI.arg_size() != 4)
    return false;
  std::optional<uint64_t> OpKind = getConstInt(CI.getArgOperand(2));
  std::optional<uint64_t> SignKind = getConstInt(CI.getArgOperand(3));
  if (!OpKind || !SignKind)
    return false;
  const RaisableReduceOp *RaiseAs =
      lookupRaisableReduceOp(Opcode, *OpKind, *SignKind);
  if (!RaiseAs)
    return false; // An unrecognized flag combination: leave the call as-is.

  Value *Operand = CI.getArgOperand(1);
  Function *IntrinFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), RaiseAs->ID, {Operand->getType()});
  IRBuilder<> Builder(&CI);
  CallInst *NewCall = Builder.CreateCall(IntrinFn, {Operand}, CI.getName());
  CI.replaceAllUsesWith(NewCall);
  CI.eraseFromParent();
  return true;
}

/// `WaveActiveBit` (opcode 120) selects its source intrinsic from a single
/// `WaveBitOpKind_*` flag operand (see its `intrinsics` list in DXIL.td).
struct RaisableBitOp {
  uint64_t BitOpKind;
  Intrinsic::ID ID;
};

static const RaisableBitOp BitOps[] = {
    {WaveBitOpKind_And, Intrinsic::dx_wave_reduce_and},
    {WaveBitOpKind_Or, Intrinsic::dx_wave_reduce_or},
    {WaveBitOpKind_Xor, Intrinsic::dx_wave_reduce_xor},
};

/// Raises a `dx.op.waveActiveBit` (opcode 120) call, selecting the LLVM
/// intrinsic via its constant `WaveBitOpKind_*` flag operand (see
/// `RaisableBitOp` above) rather than the opcode alone.
bool raiseWaveActiveBitCall(CallInst &CI) {
  if (CI.arg_size() != 3)
    return false;
  std::optional<uint64_t> BitOpKind = getConstInt(CI.getArgOperand(2));
  if (!BitOpKind)
    return false;

  for (const RaisableBitOp &Op : BitOps) {
    if (Op.BitOpKind != *BitOpKind)
      continue;
    Value *Operand = CI.getArgOperand(1);
    Function *IntrinFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Op.ID, {Operand->getType()});
    IRBuilder<> Builder(&CI);
    CallInst *NewCall = Builder.CreateCall(IntrinFn, {Operand}, CI.getName());
    CI.replaceAllUsesWith(NewCall);
    CI.eraseFromParent();
    return true;
  }
  return false; // An unrecognized flag value: leave the call as-is.
}

/// `QuadOp` (opcode 123) selects its source intrinsic from a single
/// `QuadOpKind_*` flag operand (see its `intrinsics` list in DXIL.td).
struct RaisableQuadOp {
  uint64_t QuadKind;
  Intrinsic::ID ID;
};

static const RaisableQuadOp QuadOps[] = {
    {QuadOpKind_ReadAcrossX, Intrinsic::dx_quad_read_across_x},
    {QuadOpKind_ReadAcrossY, Intrinsic::dx_quad_read_across_y},
    {QuadOpKind_ReadAcrossDiagonal, Intrinsic::dx_quad_read_across_diagonal},
};

/// Raises a `dx.op.quadOp` (opcode 123) call, selecting the LLVM intrinsic
/// via its constant `QuadOpKind_*` flag operand (see `RaisableQuadOp`
/// above) rather than the opcode alone. Note this only raises the op; the
/// FeMe CPU target does not yet lower the resulting `llvm.dx.quad.read.*`
/// calls (quad/derivative support is an explicit v1 non-goal -- see
/// feme/docs/FeMeCPUDesign.md's "Non-Goals" section).
bool raiseQuadOpCall(CallInst &CI) {
  if (CI.arg_size() != 3)
    return false;
  std::optional<uint64_t> QuadKind = getConstInt(CI.getArgOperand(2));
  if (!QuadKind)
    return false;

  for (const RaisableQuadOp &Op : QuadOps) {
    if (Op.QuadKind != *QuadKind)
      continue;
    Value *Operand = CI.getArgOperand(1);
    Function *IntrinFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Op.ID, {Operand->getType()});
    IRBuilder<> Builder(&CI);
    CallInst *NewCall = Builder.CreateCall(IntrinFn, {Operand}, CI.getName());
    CI.replaceAllUsesWith(NewCall);
    CI.eraseFromParent();
    return true;
  }
  return false; // An unrecognized flag value: leave the call as-is.
}

/// Raises a `dx.op.quadVote` (opcode 222: condition, `QuadVoteOpKind`) call:
/// QuadAny (0) ORs and QuadAll (1) ANDs the condition across the quad, read
/// through the three `llvm.dx.quad.read.across.*` lanes.
bool raiseQuadVoteCall(CallInst &CI) {
  if (CI.arg_size() != 3 || !CI.getType()->isIntegerTy(1) ||
      !CI.getArgOperand(1)->getType()->isIntegerTy(1))
    return false;
  std::optional<uint64_t> Kind = getConstInt(CI.getArgOperand(2));
  if (!Kind || *Kind > 1)
    return false;
  IRBuilder<> Builder(&CI);
  Value *Lane = Builder.CreateZExt(CI.getArgOperand(1), Builder.getInt32Ty());
  Value *Result = Lane;
  for (const RaisableQuadOp &Op : QuadOps) {
    Function *ReadFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Op.ID, {Builder.getInt32Ty()});
    Value *Other = Builder.CreateCall(ReadFn, {Lane});
    Result = *Kind ? Builder.CreateAnd(Result, Other)
                   : Builder.CreateOr(Result, Other);
  }
  Value *Vote = Builder.CreateICmpNE(Result, Builder.getInt32(0));
  Vote->takeName(&CI);
  CI.replaceAllUsesWith(Vote);
  CI.eraseFromParent();
  return true;
}

/// A DXIL opcode that returns an aggregate (a fixed-shape struct of two or
/// more scalars) needing `extractvalue` reconstruction, and the single LLVM
/// intrinsic call it was lowered from -- the general mechanism `IMul`/
/// `UMul`/`UAddc`/`SplitDouble`/`WaveActiveBallot` were all deferred for
/// together (see this pass's header comment). Unlike `RaisableOp` above,
/// the result here is a genuine multi-value struct on both sides
/// (`dx.types.twoi32`/`dx.types.i32c`/`dx.types.splitdouble`/
/// `dx.types.fouri32` on the DXIL side, an equivalent-shaped anonymous LLVM
/// struct on the intrinsic side), so raising cannot simply RAUW the whole
/// call the way `raiseCall` does: the two struct types are never
/// `llvm::Type`-identical (one is named, the other a literal struct
/// uniqued by shape), only "layout identical" the way
/// `DXILOpLowering::replaceNamedStructUses` checks for the forward
/// direction. Raising therefore rewrites each `extractvalue` of the old
/// call individually to read the new one instead (mirroring
/// `raiseTypedBufferLoad`/`raiseRawBufferLoad`'s per-`extractvalue`
/// rewriting), rather than replacing the aggregate value itself.
struct RaisableAggregateOp {
  unsigned Opcode;
  Intrinsic::ID ID;
  /// The call's total argument count, opcode operand included (e.g. 3 for
  /// `IMul`'s `(opcode, a, b)`).
  unsigned ArgCount;
  /// The result struct's field count (2 for `IMul`/`UMul`/`UAddc`/
  /// `SplitDouble`'s `{iN, iN}`, 4 for `WaveActiveBallot`'s `{i32 x 4}`).
  unsigned NumResults;
  /// Whether the intrinsic's overload type is the first operand's type
  /// (`IMul`/`UMul`/`UAddc`, all `LLVMMatchType`-shaped between their
  /// operands and result) rather than a fixed `i32` (`SplitDouble`'s
  /// result halves and `WaveActiveBallot`'s result words are always `i32`,
  /// regardless of the `double`/`i1` operand's own type).
  bool OverloadOnOperand;
};

// clang-format off
static const RaisableAggregateOp AggregateOps[] = {
    {41, Intrinsic::dx_imul, 3, 2, true},          // IMul
    {42, Intrinsic::dx_umul, 3, 2, true},          // UMul
    {44, Intrinsic::uadd_with_overflow, 3, 2, true}, // UAddc
    {102, Intrinsic::dx_splitdouble, 2, 2, false}, // SplitDouble
    {116, Intrinsic::dx_wave_ballot, 2, 4, false},  // WaveActiveBallot
};
// clang-format on

const RaisableAggregateOp *lookupRaisableAggregateOp(unsigned Opcode) {
  for (const RaisableAggregateOp &Op : AggregateOps)
    if (Op.Opcode == Opcode)
      return &Op;
  return nullptr;
}

/// Raises a `dx.op.*` call returning an aggregate, per \p RaiseAs (see
/// `RaisableAggregateOp` above). Declines (leaving \p CI untouched) if the
/// call's argument count doesn't match, or if any of its uses isn't a
/// single-index `extractvalue` naming one of the result's fields -- the
/// only shape `DXILOpLowering`'s forward direction ever produces (see
/// `replaceNamedStructUses`), so anything else is unexpected input this
/// pass doesn't try to reason about further.
bool raiseAggregateCall(CallInst &CI, const RaisableAggregateOp &RaiseAs) {
  if (CI.arg_size() != RaiseAs.ArgCount)
    return false;

  SmallVector<ExtractValueInst *, 4> Extracts;
  for (User *U : CI.users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1 ||
        EV->getIndices()[0] >= RaiseAs.NumResults)
      return false;
    Extracts.push_back(EV);
  }

  // Operand 0 is always the opcode; the remaining operands are the op's
  // actual arguments, in order (see `raiseCall`'s identical comment).
  SmallVector<Value *, 2> Args(llvm::drop_begin(CI.args()));

  Module &M = *CI.getModule();
  Type *OverloadTy = RaiseAs.OverloadOnOperand
                         ? Args[0]->getType()
                         : Type::getInt32Ty(M.getContext());
  Function *IntrinFn =
      Intrinsic::getOrInsertDeclaration(&M, RaiseAs.ID, {OverloadTy});

  IRBuilder<> Builder(&CI);
  CallInst *NewCall = Builder.CreateCall(IntrinFn, Args, CI.getName());

  for (ExtractValueInst *EV : Extracts) {
    Builder.SetInsertPoint(EV);
    Value *Field = Builder.CreateExtractValue(NewCall, EV->getIndices()[0]);
    EV->replaceAllUsesWith(Field);
    EV->eraseFromParent();
  }
  CI.eraseFromParent();
  return true;
}

bool raiseUDivCall(CallInst &CI) {
  auto *ResultTy = dyn_cast<StructType>(CI.getType());
  if (CI.arg_size() != 3 || !ResultTy || ResultTy->isOpaque() ||
      ResultTy->getNumElements() != 2)
    return false;
  Type *WordTy = CI.getArgOperand(1)->getType();
  if (!WordTy->isIntegerTy(32) || CI.getArgOperand(2)->getType() != WordTy ||
      ResultTy->getElementType(0) != WordTy ||
      ResultTy->getElementType(1) != WordTy)
    return false;

  IRBuilder<> Builder(&CI);
  Value *Dividend = CI.getArgOperand(1);
  Value *Divisor = CI.getArgOperand(2);
  Value *Zero = Builder.CreateICmpEQ(Divisor, Builder.getInt32(0));
  // DXBC defines both results as UINT_MAX for zero, not LLVM poison or a
  // host divide fault. Guard the divisor before evaluating either operation.
  Value *SafeDivisor = Builder.CreateSelect(Zero, Builder.getInt32(1), Divisor);
  Value *Quotient = Builder.CreateUDiv(Dividend, SafeDivisor);
  Value *Remainder = Builder.CreateURem(Dividend, SafeDivisor);
  Quotient = Builder.CreateSelect(Zero, Builder.getInt32(-1), Quotient);
  Remainder = Builder.CreateSelect(Zero, Builder.getInt32(-1), Remainder);
  Value *Result =
      Builder.CreateInsertValue(PoisonValue::get(ResultTy), Quotient, 0);
  Result = Builder.CreateInsertValue(Result, Remainder, 1);
  CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
  return true;
}

/// Builds a type of exactly \p SizeInBytes bytes' ABI alloc size to stand in
/// for the original `StructuredBuffer`/`CBuffer` element/layout struct type,
/// which DXIL's binding metadata doesn't carry (only that struct's size and,
/// for `StructuredBuffer` only, its alignment -- see
/// `ResourceTypeInfo::getStruct`/`getCBufferSize` in
/// `llvm/lib/Analysis/DXILResource.cpp`). Reconstructing a plausible-looking
/// but fake field layout would silently produce a handle type that doesn't
/// match what actually flowed through the real frontend, so this
/// deliberately does the opposite: an opaque byte-sized placeholder that
/// makes no claim about field structure, honest about being a
/// reconstruction. This is enough for the handle to round-trip back through
/// `-dxil-op-lower` with the original binding size (and, when \p
/// AlignLog2 is nonzero, alignment) intact, which is what matters for
/// re-targeting the IR -- nothing downstream of a not-yet-raised handle
/// (see `raiseResourceHandleFromBinding`'s cast-back below) inspects the
/// element type's field structure.
///
/// \p AlignLog2 is only meaningful for `StructuredBuffer` (`CBuffer`'s
/// `ResourceProperties` encoding carries no alignment bits at all, so
/// callers pass 0 for it, which this treats as "no alignment to recover").
/// Only the alignments HLSL structs actually produce in practice (a power
/// of two from 1 to 16, driven by their largest scalar/vector member) are
/// reconstructed precisely, via a leading field of that natural alignment
/// (an integer for 1/2/4/8 bytes, a `<4 x i32>` for 16, matching what
/// produces align-16 struct layout in DXIL's own data layout); anything
/// else -- or an \p SizeInBytes not a multiple of the alignment, which
/// shouldn't happen for a real struct's alloc size -- falls back to a plain
/// byte array (ABI alignment 1), which is always a conservative
/// under-approximation of the true alignment, never an unsafe
/// over-approximation.
Type *getOpaqueSizedType(LLVMContext &Ctx, uint32_t SizeInBytes,
                         uint32_t AlignLog2) {
  Type *Int8Ty = Type::getInt8Ty(Ctx);
  Type *AlignFieldTy = nullptr;
  switch (AlignLog2) {
  case 0:
    break; // No (or no recoverable) alignment: plain byte array below.
  case 1:
    AlignFieldTy = Type::getInt16Ty(Ctx);
    break;
  case 2:
    AlignFieldTy = Type::getInt32Ty(Ctx);
    break;
  case 3:
    AlignFieldTy = Type::getInt64Ty(Ctx);
    break;
  case 4:
    AlignFieldTy = FixedVectorType::get(Type::getInt32Ty(Ctx), 4);
    break;
  default:
    break; // Unrecognized alignment: fall back to the byte array too.
  }

  uint32_t AlignBytes = 1u << AlignLog2;
  if (!AlignFieldTy || SizeInBytes % AlignBytes != 0)
    return ArrayType::get(Int8Ty, SizeInBytes);
  if (SizeInBytes == AlignBytes)
    return AlignFieldTy;
  return StructType::get(
      Ctx, {AlignFieldTy, ArrayType::get(Int8Ty, SizeInBytes - AlignBytes)});
}

/// Returns whether \p Kind is one of the non-multisampled, non-feedback
/// texture dimensions (`Texture1D`.."TextureCubeArray`), which share
/// `TypedBuffer`'s component-type/count encoding and therefore raise to
/// `dx.Texture` via the same `widenToTypedBufferElement` decode (see
/// Design.md's "Decision: texture and sampler handle kinds": "`isTyped()`
/// returns true for every non-feedback texture kind, which is why the
/// component type/count/sample-count layout is shared with `TypedBuffer`").
bool isPlainTextureKind(dxil::ResourceKind Kind) {
  switch (Kind) {
  case dxil::ResourceKind::Texture1D:
  case dxil::ResourceKind::Texture1DArray:
  case dxil::ResourceKind::Texture2D:
  case dxil::ResourceKind::Texture2DArray:
  case dxil::ResourceKind::Texture3D:
  case dxil::ResourceKind::TextureCube:
  case dxil::ResourceKind::TextureCubeArray:
    return true;
  default:
    return false;
  }
}

/// The element type of a raised `RaytracingAccelerationStructure` handle: the
/// SRV is modelled as a read-only structured buffer of one 8-byte element
/// holding the structure's GPU address (see "Ray tracing" in
/// feme/docs/FeMeCPUDesign.md). Root binding planning recognizes the name.
constexpr StringLiteral AccelerationStructureTypeName =
    "feme.dx.RTAccelerationStructure";

TargetExtType *getAccelerationStructureHandleType(LLVMContext &Ctx) {
  StructType *Element =
      StructType::getTypeByName(Ctx, AccelerationStructureTypeName);
  if (!Element)
    Element = StructType::create(Ctx, {Type::getInt64Ty(Ctx)},
                                 AccelerationStructureTypeName);
  return TargetExtType::get(Ctx, "dx.RawBuffer", {Element}, {0, 0});
}

/// Reconstructs the `target("dx.")` handle type an `AnnotateHandle`'s
/// `%dx.types.ResourceProperties` two-word constant (\p Word0/\p Word1)
/// describes -- the decode `raiseResourceHandleFromBinding` and
/// `raiseResourceHandleFromHeap` both need identically, factored out here so
/// the two paths cannot disagree. See Design.md's "Decision: texture and
/// sampler handle kinds" for the field layout and the raised handle type
/// table this implements verbatim: `TypedBuffer` and the plain texture
/// dimensions (`isPlainTextureKind`) share their component type/count decode
/// and raise to `dx.TypedBuffer`/`dx.Texture` respectively;
/// `Texture2DMS(Array)` additionally carries a sample count and raises to
/// `dx.MSTexture`; `FeedbackTexture2D(Array)` carries only a
/// `SamplerFeedbackType` (the whole of \p Word1) and raises to
/// `dx.FeedbackTexture`; `Sampler` raises to `dx.Sampler`, keyed off
/// `SamplerCmpOrHasCounter` (Word0 bit 15). An unstructured `RawBuffer`
/// (`ByteAddressBuffer`), `StructuredBuffer` and `CBuffer` are unchanged from
/// before this function existed. Returns nullptr for a resource kind or element
/// format this pass doesn't (yet) reconstruct: `TBuffer`,
/// `RTAccelerationStructure`, and any packed typed element format (see
/// `getElementLLVMType`) on any of the typed/texture/multisample-texture
/// kinds.
TargetExtType *buildAnnotatedHandleType(LLVMContext &Ctx, uint64_t Word0,
                                        uint64_t Word1) {
  auto Kind = static_cast<dxil::ResourceKind>(Word0 & 0xFF);
  bool IsUAV = (Word0 >> 12) & 1;
  bool IsROV = (Word0 >> 13) & 1;

  if (Kind == dxil::ResourceKind::TypedBuffer || isPlainTextureKind(Kind)) {
    auto ElemKind = static_cast<dxil::ElementType>(Word1 & 0xFF);
    Type *ElemTy =
        widenToTypedBufferElement(getElementLLVMType(ElemKind, Ctx), Word1);
    if (!ElemTy)
      return nullptr;
    unsigned IsSigned = isSignedElementType(ElemKind);
    if (Kind == dxil::ResourceKind::TypedBuffer)
      return TargetExtType::get(Ctx, "dx.TypedBuffer", {ElemTy},
                                {static_cast<unsigned>(IsUAV),
                                 static_cast<unsigned>(IsROV), IsSigned});
    return TargetExtType::get(Ctx, "dx.Texture", {ElemTy},
                              {static_cast<unsigned>(IsUAV),
                               static_cast<unsigned>(IsROV), IsSigned,
                               static_cast<unsigned>(Kind)});
  }

  if (Kind == dxil::ResourceKind::Texture2DMS ||
      Kind == dxil::ResourceKind::Texture2DMSArray) {
    auto ElemKind = static_cast<dxil::ElementType>(Word1 & 0xFF);
    Type *ElemTy =
        widenToTypedBufferElement(getElementLLVMType(ElemKind, Ctx), Word1);
    if (!ElemTy)
      return nullptr;
    uint32_t SampleCount = (Word1 >> 16) & 0xFF;
    return TargetExtType::get(
        Ctx, "dx.MSTexture", {ElemTy},
        {static_cast<unsigned>(IsUAV), SampleCount,
         static_cast<unsigned>(isSignedElementType(ElemKind)),
         static_cast<unsigned>(Kind)});
  }

  if (Kind == dxil::ResourceKind::FeedbackTexture2D ||
      Kind == dxil::ResourceKind::FeedbackTexture2DArray) {
    // A feedback texture's whole `Word1` is its `SamplerFeedbackType`, not a
    // packed component-type/count/sample-count field (see the field table
    // in Design.md's "Decision" section).
    return TargetExtType::get(
        Ctx, "dx.FeedbackTexture", {},
        {static_cast<unsigned>(Word1), static_cast<unsigned>(Kind)});
  }

  if (Kind == dxil::ResourceKind::Sampler) {
    // `SamplerCmpOrHasCounter` is a single bit whose two values (0, 1)
    // already match `dxil::SamplerType::{Default,Comparison}`.
    unsigned SamplerTy = (Word0 >> 15) & 1;
    return TargetExtType::get(Ctx, "dx.Sampler", {}, {SamplerTy});
  }

  if (Kind == dxil::ResourceKind::RawBuffer && Word1 == 0)
    return TargetExtType::get(
        Ctx, "dx.RawBuffer", {Type::getInt8Ty(Ctx)},
        {static_cast<unsigned>(IsUAV), static_cast<unsigned>(IsROV)});

  if (Kind == dxil::ResourceKind::StructuredBuffer) {
    // Word0's AlignLog2 field (bits 8-11) is only populated for structured
    // buffers (see `ResourceInfo::getAnnotateProps`), and Word1 is the
    // element stride in bytes for this kind.
    uint32_t AlignLog2 = (Word0 >> 8) & 0xF;
    Type *ElemTy =
        getOpaqueSizedType(Ctx, static_cast<uint32_t>(Word1), AlignLog2);
    return TargetExtType::get(
        Ctx, "dx.RawBuffer", {ElemTy},
        {static_cast<unsigned>(IsUAV), static_cast<unsigned>(IsROV)});
  }

  if (Kind == dxil::ResourceKind::CBuffer) {
    // CBuffer's ResourceProperties encoding carries no alignment bits at
    // all (`AlignLog2` is only ever set for `StructuredBuffer`), so there's
    // nothing to recover beyond size here.
    Type *ElemTy = getOpaqueSizedType(Ctx, static_cast<uint32_t>(Word1), 0);
    return TargetExtType::get(Ctx, "dx.CBuffer", {ElemTy});
  }

  if (Kind == dxil::ResourceKind::RTAccelerationStructure && !IsUAV)
    return getAccelerationStructureHandleType(Ctx);

  return nullptr; // TBuffer: not (yet) reconstructed.
}

/// Raises a `dx.op.annotateHandle` (opcode 216) call whose handle operand is
/// a `dx.op.createHandleFromBinding` (opcode 217) call back into a single
/// `llvm.dx.resource.handlefrombinding` intrinsic call, reconstructing the
/// resource's `target("dx.")` handle type from the two ops' constant
/// `%dx.types.ResBind`/`%dx.types.ResourceProperties` struct operands via
/// `buildAnnotatedHandleType` (see that function for which resource kinds,
/// including texture and sampler, are reconstructed and which are not).
/// Since the buffer/texture load and store ops that would actually consume
/// this handle aren't all raised yet either, the reconstructed handle is
/// bridged back to the legacy `%dx.types.Handle` type via
/// `llvm.dx.resource.casthandle` -- the same "temporary" cast
/// `DXILOpLowering` itself uses for this exact purpose (see
/// `DXILOpLowering::createTmpHandleCast`) -- so the result stays valid IR.
bool raiseResourceHandleFromBinding(CallInst &AnnotateCI) {
  if (AnnotateCI.arg_size() != 3)
    return false;
  auto *HandleCI = dyn_cast<CallInst>(AnnotateCI.getArgOperand(1));
  Function *HandleFn = HandleCI ? HandleCI->getCalledFunction() : nullptr;
  if (!HandleFn ||
      !HandleFn->getName().starts_with("dx.op.createHandleFromBinding") ||
      HandleCI->arg_size() != 4)
    return false;
  std::optional<uint64_t> HandleOpcode =
      getConstInt(HandleCI->getArgOperand(0));
  if (HandleOpcode != 217)
    return false;

  Constant *ResBind = getConstStruct(HandleCI->getArgOperand(1), 4);
  Constant *ResProps = getConstStruct(AnnotateCI.getArgOperand(2), 2);
  if (!ResBind || !ResProps)
    return false;

  std::optional<uint64_t> LowerBound =
      getConstInt(ResBind->getAggregateElement(0u));
  std::optional<uint64_t> UpperBound =
      getConstInt(ResBind->getAggregateElement(1u));
  std::optional<uint64_t> Space = getConstInt(ResBind->getAggregateElement(2u));
  std::optional<uint64_t> Word0 =
      getConstInt(ResProps->getAggregateElement(0u));
  std::optional<uint64_t> Word1 =
      getConstInt(ResProps->getAggregateElement(1u));
  if (!LowerBound || !UpperBound || !Space || !Word0 || !Word1)
    return false;

  LLVMContext &Ctx = AnnotateCI.getContext();
  TargetExtType *HandleTy = buildAnnotatedHandleType(Ctx, *Word0, *Word1);
  if (!HandleTy)
    return false; // Unsupported resource kind: leave both ops unmodified.

  uint32_t Size = *UpperBound == std::numeric_limits<uint32_t>::max()
                      ? 0
                      : static_cast<uint32_t>(*UpperBound - *LowerBound + 1);

  IRBuilder<> Builder(&AnnotateCI);
  // `DXILOpLowering` biases the binding-relative index it passes to
  // `CreateHandleFromBinding` by `LowerBound` (see
  // `DXILOpLowering::lowerToBindAndAnnotateHandle`); undo that here rather
  // than pattern-matching the `add` it emits to do so, since subtracting a
  // known constant is exact regardless of whether the original index was
  // itself a constant (already folded away) or a runtime value.
  Value *Index = HandleCI->getArgOperand(2);
  if (*LowerBound != 0)
    Index = Builder.CreateSub(Index, Builder.getInt32(*LowerBound));

  Function *HandleFromBindingFn = Intrinsic::getOrInsertDeclaration(
      AnnotateCI.getModule(), Intrinsic::dx_resource_handlefrombinding,
      {HandleTy});
  Value *NewHandle = Builder.CreateCall(
      HandleFromBindingFn,
      {Builder.getInt32(*Space), Builder.getInt32(*LowerBound),
       Builder.getInt32(Size), Index,
       ConstantPointerNull::get(PointerType::getUnqual(Ctx))});

  Function *CastFn = Intrinsic::getOrInsertDeclaration(
      AnnotateCI.getModule(), Intrinsic::dx_resource_casthandle,
      {AnnotateCI.getType(), HandleTy});
  Value *CastBack =
      Builder.CreateCall(CastFn, {NewHandle}, AnnotateCI.getName());

  AnnotateCI.replaceAllUsesWith(CastBack);
  AnnotateCI.eraseFromParent();
  if (HandleCI->use_empty())
    HandleCI->eraseFromParent();
  return true;
}

/// Raises a `dx.op.annotateHandle` (opcode 216) call whose handle operand is
/// a `dx.op.createHandleFromHeap` (opcode 218) call into a single
/// `llvm.dx.resource.handlefromheap` intrinsic call -- the bindless
/// descriptor-heap counterpart of `raiseResourceHandleFromBinding` above
/// (SM 6.6+ dynamic resource indexing, `ResourceDescriptorHeap[i]`/
/// `SamplerDescriptorHeap[i]`; see the "Resource Model" section of
/// feme/docs/FeMeCPUDesign.md). This is required raised IR for the CPU
/// target, which accepts bindless shaders only.
///
/// Unlike `CreateHandleFromBinding`, there is no `%dx.types.ResBind` operand
/// to reconstruct a register binding from -- a heap index is not a
/// register -- so this only needs `AnnotateHandle`'s
/// `%dx.types.ResourceProperties` operand to recover the resource's
/// `target("dx.")` handle type, via `buildAnnotatedHandleType`, exactly as
/// `raiseResourceHandleFromBinding` does. The heap index carries over
/// unchanged; a non-uniform one is wrapped in
/// `llvm.dx.resource.nonuniformindex`, which is how the canonical
/// intrinsic (whose own operand list is just the index) spells that. The raw
/// op's
/// `SamplerHeap` operand (`CreateHandleFromHeap`'s second argument) does not
/// need to survive separately: which heap a handle indexes is already
/// implied by whether its reconstructed resource kind is `dx.Sampler`.
bool raiseResourceHandleFromHeap(CallInst &AnnotateCI) {
  if (AnnotateCI.arg_size() != 3)
    return false;
  auto *HandleCI = dyn_cast<CallInst>(AnnotateCI.getArgOperand(1));
  Function *HandleFn = HandleCI ? HandleCI->getCalledFunction() : nullptr;
  if (!HandleFn ||
      !HandleFn->getName().starts_with("dx.op.createHandleFromHeap") ||
      HandleCI->arg_size() != 4)
    return false;
  std::optional<uint64_t> HandleOpcode =
      getConstInt(HandleCI->getArgOperand(0));
  if (HandleOpcode != 218)
    return false;

  Constant *ResProps = getConstStruct(AnnotateCI.getArgOperand(2), 2);
  if (!ResProps)
    return false;

  std::optional<uint64_t> Word0 =
      getConstInt(ResProps->getAggregateElement(0u));
  std::optional<uint64_t> Word1 =
      getConstInt(ResProps->getAggregateElement(1u));
  if (!Word0 || !Word1)
    return false;

  LLVMContext &Ctx = AnnotateCI.getContext();
  TargetExtType *HandleTy = buildAnnotatedHandleType(Ctx, *Word0, *Word1);
  if (!HandleTy)
    return false; // Unsupported resource kind: leave both ops unmodified.

  IRBuilder<> Builder(&AnnotateCI);
  Value *Index = HandleCI->getArgOperand(1);

  // Anything but a provably-zero NonUniformIndex operand (including a
  // non-constant one) is conservatively treated as non-uniform.
  if (getConstInt(HandleCI->getArgOperand(3)) != 0) {
    Function *NonUniformFn = Intrinsic::getOrInsertDeclaration(
        AnnotateCI.getModule(), Intrinsic::dx_resource_nonuniformindex);
    Index = Builder.CreateCall(NonUniformFn, {Index});
  }

  Function *HandleFromHeapFn = Intrinsic::getOrInsertDeclaration(
      AnnotateCI.getModule(), Intrinsic::dx_resource_handlefromheap,
      {HandleTy});
  Value *NewHandle = Builder.CreateCall(HandleFromHeapFn, {Index});

  Function *CastFn = Intrinsic::getOrInsertDeclaration(
      AnnotateCI.getModule(), Intrinsic::dx_resource_casthandle,
      {AnnotateCI.getType(), HandleTy});
  Value *CastBack =
      Builder.CreateCall(CastFn, {NewHandle}, AnnotateCI.getName());

  AnnotateCI.replaceAllUsesWith(CastBack);
  AnnotateCI.eraseFromParent();
  if (HandleCI->use_empty())
    HandleCI->eraseFromParent();
  return true;
}

/// Rewrites a single `dx.op.*` call to the LLVM intrinsic call it was
/// lowered from, per \p RaiseAs. Returns false (leaving \p CI untouched) if
/// the call's shape doesn't match what's expected for \p RaiseAs (e.g. a
/// missing opcode operand), so callers can leave unrecognized shapes alone
/// rather than crashing on malformed/unexpected input.
bool raiseCall(CallInst &CI, const RaisableOp &RaiseAs) {
  // Operand 0 is always the opcode; the remaining operands (if any) are the
  // op's actual arguments, in order.
  if (CI.arg_size() == 0)
    return false;
  SmallVector<Value *, 2> Args(llvm::drop_begin(CI.args()));

  // The overload key is the *first* operand's type, not necessarily the
  // call's result type: e.g. IsNan/IsInf take a float-family operand but
  // return i1, and it's the operand type that selects the intrinsic
  // overload (`llvm.dx.isnan.f32`, not `.i1`). For multi-operand ops
  // (Dot2..Dot4, FMax/FMin, ...) DXIL only ever overloads on a single shared
  // operand type, so the first operand's type is always the right key.
  Module &M = *CI.getModule();
  Function *IntrinFn = RaiseAs.Overloaded
                           ? Intrinsic::getOrInsertDeclaration(
                                 &M, RaiseAs.ID, {Args[0]->getType()})
                           : Intrinsic::getOrInsertDeclaration(&M, RaiseAs.ID);

  IRBuilder<> Builder(&CI);
  CallInst *NewCall = Builder.CreateCall(IntrinFn, Args, CI.getName());
  // Only floating-point operations carry fast-math flags; guard the copy so
  // this doesn't assert on the integer/predicate ops in RaisableOp (e.g.
  // ThreadId, IsNan's i1 result).
  if (isa<FPMathOperator>(NewCall) && isa<FPMathOperator>(CI))
    NewCall->copyFastMathFlags(&CI);
  Value *Result = NewCall;
  // `llvm.ctpop` returns its operand type, while DXIL `CountBits` on a
  // 64-bit (or 16-bit) operand always returns i32.
  if (Result->getType() != CI.getType() && Result->getType()->isIntegerTy() &&
      CI.getType()->isIntegerTy())
    Result = Builder.CreateZExtOrTrunc(Result, CI.getType());
  CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
  return true;
}

/// Returns the `target("dx.")` handle \p V was bridged back from, if \p V is
/// a `llvm.dx.resource.casthandle` call producing a legacy
/// `%dx.types.Handle` -- the bridge `raiseResourceHandleFromBinding`/
/// `raiseLegacyCreateHandle` leave behind so not-yet-raised consumers of the
/// handle stay valid IR. Returns nullptr otherwise.
Value *lookThroughCastHandle(Value *V) {
  auto *CI = dyn_cast<CallInst>(V);
  Function *F = CI ? CI->getCalledFunction() : nullptr;
  if (!F || F->getIntrinsicID() != Intrinsic::dx_resource_casthandle)
    return nullptr;
  return CI->getArgOperand(0);
}

/// Returns the number of leading components \p Mask selects, or 0 if it isn't
/// a contiguous low-order mask (DXIL's typed buffer stores always write a
/// contiguous run of components starting at 0, so anything else is a shape
/// this pass doesn't model).
unsigned getContiguousMaskWidth(uint64_t Mask) {
  unsigned Width = llvm::countr_one(Mask);
  return (Mask >> Width) == 0 ? Width : 0;
}

/// Infers the number of components in a typed buffer's or texture's element
/// type from the `dx.op.bufferStore`/`dx.op.bufferLoad` (or, for a texture,
/// `dx.op.textureStore`/`dx.op.textureLoad`) calls consuming \p HandleCI's
/// result. DXIL's metadata only records a typed buffer/texture's *component*
/// type (`float`), never its vector width (`<4 x float>`), so the width has
/// to be recovered from how the resource is actually accessed: a store's
/// write mask names it directly (always the *last* operand of both ops,
/// despite their differing arities -- `BufferStore` has no coordinate
/// `Coord2`, `TextureStore` does), and a load's `%dx.types.ResRet`
/// components are only extracted up to it. Defaults to 4 (DXIL's widest
/// typed buffer/texture element) when the handle has no accesses to learn
/// from.
unsigned inferTypedBufferWidth(const CallInst &HandleCI, bool IsTexture) {
  unsigned Width = 0;
  for (const User *U : HandleCI.users()) {
    const auto *CI = dyn_cast<CallInst>(U);
    const Function *Callee = CI ? CI->getCalledFunction() : nullptr;
    if (!Callee)
      continue;
    StringRef Name = Callee->getName();

    if (IsTexture &&
        (Name.starts_with("dx.op.atomicBinOp") ||
         Name.starts_with("dx.op.atomicCompareExchange")) &&
        CI->getType()->isIntegerTy(32)) {
      Width = std::max(Width, 1u);
      continue;
    }

    if (Name.starts_with("dx.op.bufferStore") ||
        Name.starts_with("dx.op.textureStore")) {
      if (std::optional<uint64_t> Mask =
              getConstInt(CI->getArgOperand(CI->arg_size() - 1)))
        Width = std::max(Width, getContiguousMaskWidth(*Mask));
      continue;
    }

    if (!Name.starts_with("dx.op.bufferLoad") &&
        !Name.starts_with("dx.op.textureLoad"))
      continue;
    for (const User *LoadUser : CI->users())
      if (const auto *EV = dyn_cast<ExtractValueInst>(LoadUser))
        if (EV->getNumIndices() == 1 && EV->getIndices()[0] < 4)
          Width = std::max(Width, EV->getIndices()[0] + 1);
  }
  return Width ? Width : 4;
}

/// Builds the `target("dx.")` handle type for \p Binding, or returns nullptr
/// for resource kinds this pass doesn't yet reconstruct (the norm/packed
/// typed buffer/texture
/// element formats -- see `getElementLLVMType`). \p VectorWidth is the typed
/// buffer/texture element vector width recovered by `inferTypedBufferWidth`
/// (legacy `!dx.resources` metadata records a texture's component *type* the
/// same way it does a typed buffer's, but never its component *count* --
/// see Design.md's "Decision: texture and sampler handle kinds" -- so both
/// need the same access-site recovery).
TargetExtType *buildHandleType(LLVMContext &Ctx, const ResourceBinding &Binding,
                               unsigned VectorWidth) {
  bool IsUAV = Binding.Class == dxil::ResourceClass::UAV;
  bool IsMS = Binding.Kind == dxil::ResourceKind::Texture2DMS ||
              Binding.Kind == dxil::ResourceKind::Texture2DMSArray;
  if (IsMS && Binding.Class != dxil::ResourceClass::SRV)
    return nullptr;
  if (Binding.Kind == dxil::ResourceKind::TypedBuffer ||
      isPlainTextureKind(Binding.Kind) || IsMS) {
    Type *ScalarTy = getElementLLVMType(Binding.ElementType, Ctx);
    if (!ScalarTy)
      return nullptr;
    Type *ElemTy = VectorWidth > 1
                       ? cast<Type>(FixedVectorType::get(ScalarTy, VectorWidth))
                       : ScalarTy;
    unsigned IsSigned = isSignedElementType(Binding.ElementType);
    if (IsMS)
      return TargetExtType::get(Ctx, "dx.MSTexture", {ElemTy},
                                {0, Binding.SampleCount, IsSigned,
                                 static_cast<unsigned>(Binding.Kind)});
    if (Binding.Kind == dxil::ResourceKind::TypedBuffer)
      return TargetExtType::get(
          Ctx, "dx.TypedBuffer", {ElemTy},
          {static_cast<unsigned>(IsUAV), static_cast<unsigned>(Binding.IsROV),
           IsSigned});
    return TargetExtType::get(
        Ctx, "dx.Texture", {ElemTy},
        {static_cast<unsigned>(IsUAV), static_cast<unsigned>(Binding.IsROV),
         IsSigned, static_cast<unsigned>(Binding.Kind)});
  }

  switch (Binding.Kind) {
  case dxil::ResourceKind::Sampler:
    if (Binding.Class != dxil::ResourceClass::Sampler)
      return nullptr;
    return TargetExtType::get(Ctx, "dx.Sampler", {},
                              {static_cast<unsigned>(Binding.SamplerMode)});
  case dxil::ResourceKind::RawBuffer:
    return TargetExtType::get(
        Ctx, "dx.RawBuffer", {Type::getInt8Ty(Ctx)},
        {static_cast<unsigned>(IsUAV), static_cast<unsigned>(Binding.IsROV)});
  case dxil::ResourceKind::StructuredBuffer:
    // `!dx.resources` records a structured buffer's element stride but not
    // its alignment, so there is nothing to recover beyond size here (see
    // `getOpaqueSizedType`).
    return TargetExtType::get(
        Ctx, "dx.RawBuffer", {getOpaqueSizedType(Ctx, Binding.StrideOrSize, 0)},
        {static_cast<unsigned>(IsUAV), static_cast<unsigned>(Binding.IsROV)});
  case dxil::ResourceKind::CBuffer:
    return TargetExtType::get(
        Ctx, "dx.CBuffer", {getOpaqueSizedType(Ctx, Binding.StrideOrSize, 0)});
  case dxil::ResourceKind::FeedbackTexture2D:
  case dxil::ResourceKind::FeedbackTexture2DArray:
    if (!IsUAV || Binding.FeedbackType > 1)
      return nullptr;
    return TargetExtType::get(
        Ctx, "dx.FeedbackTexture", {},
        {Binding.FeedbackType, static_cast<unsigned>(Binding.Kind)});
  case dxil::ResourceKind::RTAccelerationStructure:
    if (Binding.Class != dxil::ResourceClass::SRV)
      return nullptr;
    return getAccelerationStructureHandleType(Ctx);
  default:
    return nullptr;
  }
}

/// Replaces handle-producing \p CI with `llvm.dx.resource.handlefrombinding`
/// for \p Binding, at the range-relative index \p MakeIndex builds before
/// \p CI. The new handle is bridged back to `%dx.types.Handle` via
/// `llvm.dx.resource.casthandle` so that any consumer this pass does not
/// raise stays valid IR; `raiseTypedBufferAccess` looks back through that
/// bridge, and dead bridges are cleaned up afterwards.
template <typename IndexFn>
bool replaceWithBindingHandle(CallInst &CI, const ResourceBinding &Binding,
                              IndexFn MakeIndex) {
  LLVMContext &Ctx = CI.getContext();
  TargetExtType *HandleTy = buildHandleType(
      Ctx, Binding,
      inferTypedBufferWidth(CI, isPlainTextureKind(Binding.Kind)));
  if (!HandleTy)
    return false;

  IRBuilder<> Builder(&CI);
  Value *Index = MakeIndex(Builder);
  Function *HandleFromBindingFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_handlefrombinding, {HandleTy});
  Value *NewHandle = Builder.CreateCall(
      HandleFromBindingFn,
      {Builder.getInt32(Binding.Space), Builder.getInt32(Binding.LowerBound),
       Builder.getInt32(Binding.RangeSize), Index,
       ConstantPointerNull::get(PointerType::getUnqual(Ctx))});

  Function *CastFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_casthandle,
      {CI.getType(), HandleTy});
  Value *CastBack = Builder.CreateCall(CastFn, {NewHandle}, CI.getName());
  CI.replaceAllUsesWith(CastBack);
  CI.eraseFromParent();
  return true;
}

/// Raises a pre-SM6.6 `dx.op.createHandle` (opcode 57) call into a
/// `llvm.dx.resource.handlefrombinding` intrinsic call. Unlike the newer
/// `CreateHandleFromBinding`/`AnnotateHandle` pair (see
/// `raiseResourceHandleFromBinding`), this op carries no binding information
/// inline: it names its resource indirectly, by (resource class, range ID),
/// which is why \p MD -- the module's `!dx.resources` metadata -- is needed.
bool raiseLegacyCreateHandle(CallInst &CI, const ResourceMetadata &MD) {
  if (CI.arg_size() != 5)
    return false;
  std::optional<uint64_t> Class = getConstInt(CI.getArgOperand(1));
  std::optional<uint64_t> RangeID = getConstInt(CI.getArgOperand(2));
  if (!Class ||
      *Class > static_cast<uint64_t>(dxil::ResourceClass::LastEntry) ||
      !RangeID)
    return false;

  std::optional<ResourceBinding> Binding =
      MD.lookup(static_cast<dxil::ResourceClass>(*Class),
                static_cast<uint32_t>(*RangeID));
  if (!Binding)
    return false;

  // `CreateHandle`'s index operand is the resource's absolute register index,
  // while `llvm.dx.resource.handlefrombinding`'s is relative to the binding's
  // lower bound; rebase it rather than pattern-matching whatever computed it.
  return replaceWithBindingHandle(CI, *Binding, [&](IRBuilder<> &Builder) {
    Value *Index = CI.getArgOperand(3);
    if (Binding->LowerBound != 0)
      Index = Builder.CreateSub(Index, Builder.getInt32(Binding->LowerBound));
    return Index;
  });
}

/// Raises a library shader's `dx.op.createHandleForLib` (opcode 160), whose
/// operand is a load of the resource's global, or of one element of a
/// resource array global, through that global's `!dx.resources` entry.
bool raiseLibCreateHandle(CallInst &CI, const ResourceMetadata &MD) {
  if (CI.arg_size() != 2)
    return false;
  auto *Load = dyn_cast<LoadInst>(CI.getArgOperand(1));
  if (!Load)
    return false;
  Value *Ptr = Load->getPointerOperand();
  Value *ElementIndex = nullptr;
  if (auto *GEP = dyn_cast<GEPOperator>(Ptr)) {
    // `getelementptr [N x %T], ptr @G, i32 0, i32 %index`.
    auto *Zero = dyn_cast<ConstantInt>(GEP->getOperand(1));
    if (GEP->getNumIndices() != 2 || !Zero || !Zero->isZero())
      return false;
    ElementIndex = GEP->getOperand(2);
    Ptr = GEP->getPointerOperand();
  }
  auto *GV = dyn_cast<GlobalVariable>(Ptr->stripPointerCasts());
  std::optional<ResourceBinding> Binding = GV ? MD.lookup(GV) : std::nullopt;
  if (!Binding)
    return false;
  if (!replaceWithBindingHandle(CI, *Binding, [&](IRBuilder<> &Builder) {
        return ElementIndex ? Builder.CreateZExtOrTrunc(ElementIndex,
                                                        Builder.getInt32Ty())
                            : Builder.getInt32(0);
      }))
    return false;
  if (Load->use_empty())
    Load->eraseFromParent();
  return true;
}

/// Raises a `dx.op.bufferStore` (opcode 69) call on an already-raised typed
/// buffer handle into `llvm.dx.resource.store.typedbuffer`, reassembling the
/// four scalar component operands DXIL splits the stored value into back into
/// the handle's element type. Full-mask i32/FP32 writes through narrower
/// handles retain all four payload channels: the bound descriptor can expose
/// more channels than the shader's declared element type.
bool raiseTypedBufferStore(CallInst &CI) {
  if (CI.arg_size() != 9)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  if (!HandleTy || HandleTy->getName() != "dx.TypedBuffer")
    return false;

  std::optional<uint64_t> Mask = getConstInt(CI.getArgOperand(8));
  if (!Mask || *Mask > 15)
    return false;
  unsigned Width = getContiguousMaskWidth(*Mask);
  Type *ElemTy = HandleTy->getTypeParameter(0);
  auto *VecTy = dyn_cast<FixedVectorType>(ElemTy);
  unsigned ElemWidth = VecTy ? VecTy->getNumElements() : 1;
  Type *ScalarTy = ElemTy->getScalarType();
  bool FullMaskWiden = Width == 4 && ElemWidth < 4 &&
                       (ScalarTy->isIntegerTy(32) || ScalarTy->isFloatTy());
  if (Width != ElemWidth && !FullMaskWiden)
    return false;
  for (unsigned I = 0; I != Width; ++I)
    if (CI.getArgOperand(4 + I)->getType() != ScalarTy)
      return false;
  Type *StoredTy = FullMaskWiden ? FixedVectorType::get(ScalarTy, 4) : ElemTy;

  IRBuilder<> Builder(&CI);
  Value *Stored = CI.getArgOperand(4);
  if (auto *StoredVecTy = dyn_cast<FixedVectorType>(StoredTy)) {
    Stored = PoisonValue::get(StoredVecTy);
    for (unsigned I = 0; I != Width; ++I)
      Stored = Builder.CreateInsertElement(Stored, CI.getArgOperand(4 + I),
                                           Builder.getInt32(I));
  }
  Function *StoreFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_store_typedbuffer,
      {HandleTy, StoredTy});
  Builder.CreateCall(StoreFn, {Handle, CI.getArgOperand(2), Stored});
  CI.eraseFromParent();
  return true;
}

constexpr StringLiteral ResRetStatusMarker = "feme.dx.resret.status";
constexpr StringLiteral ResidencyStatusMarker = "feme.residency.status";

/// Returns whether \p U is a `feme.dx.resret.status` marker reading the
/// status field of a `ResRet` (see `raiseResidencyFeedback`).
bool isResRetStatusMarker(const User *U) {
  auto *CI = dyn_cast<CallInst>(U);
  return CI && CI->getCalledFunction() &&
         CI->getCalledFunction()->getName() == ResRetStatusMarker;
}

/// Returns a `call i32 (...) @Name(Args)` marker declaration that the
/// optimizer may freely move or delete.
FunctionCallee getStatusMarker(Module &M, StringRef Name) {
  LLVMContext &Ctx = M.getContext();
  FunctionCallee Callee = M.getOrInsertFunction(
      Name, FunctionType::get(Type::getInt32Ty(Ctx), /*isVarArg=*/true));
  if (auto *F = dyn_cast<Function>(Callee.getCallee())) {
    F->setDoesNotAccessMemory();
    F->setDoesNotThrow();
    F->setWillReturn();
  }
  return Callee;
}

/// Rewrites the status markers of the raised `ResRet` \p CI into
/// `feme.residency.status` markers on the raised access's result \p Loaded,
/// which CPU resource lowering resolves to the access's tile residency.
void replaceResRetStatus(CallInst &CI, Value *Loaded) {
  for (User *U : llvm::make_early_inc_range(CI.users())) {
    if (!isResRetStatusMarker(U))
      continue;
    auto *Marker = cast<CallInst>(U);
    IRBuilder<> Builder(Marker);
    Value *Status = Builder.CreateCall(
        getStatusMarker(*CI.getModule(), ResidencyStatusMarker), {Loaded});
    Marker->replaceAllUsesWith(Status);
    Marker->eraseFromParent();
  }
}

bool hasResRetStatusMarker(CallInst &CI) {
  return llvm::any_of(CI.users(), isResRetStatusMarker);
}

/// Raises a `dx.op.bufferLoad` (opcode 68) call on an already-raised typed
/// buffer handle into `llvm.dx.resource.load.typedbuffer`, rewriting the
/// `extractvalue`s of DXIL's `%dx.types.ResRet` return struct into
/// `extractelement`s of the loaded vector. Loads whose result is consumed in
/// any other way -- notably ones reading `ResRet`'s trailing status field,
/// which has no equivalent in the raised intrinsic's `i1` "checkbit" -- are
/// left unraised.
bool raiseTypedBufferLoad(CallInst &CI) {
  if (CI.arg_size() != 4)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  if (!HandleTy || HandleTy->getName() != "dx.TypedBuffer")
    return false;

  Type *ElemTy = HandleTy->getTypeParameter(0);
  auto *VecTy = dyn_cast<FixedVectorType>(ElemTy);
  unsigned Width = VecTy ? VecTy->getNumElements() : 1;

  SmallVector<ExtractValueInst *, 4> Extracts;
  for (User *U : CI.users()) {
    if (isResRetStatusMarker(U))
      continue;
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] >= Width)
      return false;
    Extracts.push_back(EV);
  }

  IRBuilder<> Builder(&CI);
  Function *LoadFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_load_typedbuffer,
      {ElemTy, HandleTy});
  Value *Loaded = Builder.CreateCall(LoadFn, {Handle, CI.getArgOperand(2)});
  Value *Value0 = Builder.CreateExtractValue(Loaded, 0);

  for (ExtractValueInst *EV : Extracts) {
    Builder.SetInsertPoint(EV);
    Value *Component =
        VecTy ? Builder.CreateExtractElement(Value0, EV->getIndices()[0])
              : Value0;
    EV->replaceAllUsesWith(Component);
    EV->eraseFromParent();
  }
  replaceResRetStatus(CI, Value0);
  CI.eraseFromParent();
  return true;
}

//===----------------------------------------------------------------------===//
// Texture sampling and loading (roadmap R30)
//
// Scope: only the DXIL ops LLVM's own DirectX backend already lowers a
// canonical intrinsic to (cross-checked against `-dxil-op-lower`, the same
// standard every other raiser in this file holds itself to -- see the file
// header comment): `Sample` (60), FP32 `SampleBias` (61), `SampleLevel` (62),
// FP32 `SampleGrad` (63),
// scalar FP32 `SampleCmp`
// (64)/`SampleCmpLevelZero` (65), `TextureLoad` (66) and
// `GetDimensions`' width/height fields (72, via
// `int_dx_resource_getdimensions_x`/`_xy`), plus sampled 1D/array, 2D or cube
// explicit mips/counts via `_levels_x`/`_levels_xy`. `TextureGather` (73)
// and `TextureGatherCmp` (74) raise to `int_dx_resource_gather`/
// `_gather_cmp`, whose forward lowering LLVM's DirectX backend does not yet
// implement; FeMe defines the inverse mapping itself. Gradient sampling
// preserves spatial/direction derivatives/clamp; heap-backed FP32 1D/2D/3D/cube
// (including arrays) executes on CPU. Biased sampling preserves bias/clamp; CPU
// lowering is stage/shape-limited. Implicit comparison preserves the wire clamp
// but requires derivative-aware CPU lowering. Heap-backed scalar FP32
// 1D/2D/cube (and array) comparison executes in fragment stages; level zero
// also supports compute.
//===----------------------------------------------------------------------===//

/// The number of texture coordinate components DXIL's sample/load ops
/// expect for \p Dim, i.e. the width of the vector `int_dx_resource_sample*`
/// /`load_level`'s `coord` operand packs (see Design.md's "Decision: texture
/// and sampler handle kinds" -- `Dim` is exactly `TextureExtType::
/// getDimension()`). An array dimension adds one component (the array
/// slice) beyond its non-array counterpart. Returns 0 for multisampled and
/// feedback textures; multisampled loads handle their dimensions separately.
unsigned getTextureCoordComponents(dxil::ResourceKind Dim) {
  switch (Dim) {
  case dxil::ResourceKind::Texture1D:
    return 1;
  case dxil::ResourceKind::Texture1DArray:
    return 2;
  case dxil::ResourceKind::Texture2D:
    return 2;
  case dxil::ResourceKind::Texture2DArray:
    return 3;
  case dxil::ResourceKind::Texture3D:
    return 3;
  case dxil::ResourceKind::TextureCube:
    return 3;
  case dxil::ResourceKind::TextureCubeArray:
    return 4;
  default:
    return 0;
  }
}

/// The number of texel-offset components DXIL's `Sample`/`SampleLevel` ops
/// accept for \p Dim, or 0 if \p Dim allows none at all (DXIL disallows an
/// offset when sampling a cube map, since there is no well-defined adjacent
/// face direction -- see the `Sample`/`SampleLevel` intrinsic reference).
unsigned getTextureOffsetComponents(dxil::ResourceKind Dim) {
  switch (Dim) {
  case dxil::ResourceKind::Texture1D:
  case dxil::ResourceKind::Texture1DArray:
    return 1;
  case dxil::ResourceKind::Texture2D:
  case dxil::ResourceKind::Texture2DArray:
    return 2;
  case dxil::ResourceKind::Texture3D:
    return 3;
  default:
    return 0; // Cube, CubeArray: no offset operand.
  }
}

/// Packs \p Components (already-extracted scalar operands) into the fixed
/// vector `int_dx_resource_sample*`/`load_level`'s coord/offset operand
/// expects, or returns the lone scalar unwrapped for a single-component
/// dimension (`Texture1D`'s coordinate, matching how `TypedBufferExtType`'s
/// scalar-vs-vector element type distinction already works). Returns
/// nullptr for an empty \p Components (a dimension with no offset operand
/// at all, e.g. `TextureCube`). Also packs raw-buffer store components.
Value *packTextureVector(IRBuilder<> &Builder, ArrayRef<Value *> Components) {
  if (Components.empty())
    return nullptr;
  if (Components.size() == 1)
    return Components[0];
  Value *Vec = PoisonValue::get(
      FixedVectorType::get(Components[0]->getType(), Components.size()));
  for (unsigned I = 0; I != Components.size(); ++I)
    Vec = Builder.CreateInsertElement(Vec, Components[I], Builder.getInt32(I));
  return Vec;
}

/// Collects every `extractvalue` reading a raised sample/load's `%dx.types.
/// ResRet` result -- exactly `replaceLoadResultUses`'s DXIL-import-side
/// counterpart in `feme/lib/Transforms/CPU/ResourceLowering.cpp`, but for
/// the raising direction: DXIL's `ResRet` struct always carries 4 value
/// fields plus a trailing status field regardless of the texture's real
/// texel width, so only extracts up to \p Width (the handle's actual
/// component count) are recognized; anything else (including any read of
/// the status field, which the raised intrinsic has no equivalent for) is
/// left unraised, exactly as `raiseTypedBufferLoad` already does for
/// buffers. Returns std::nullopt without mutation if any use doesn't match.
std::optional<SmallVector<ExtractValueInst *, 4>>
getResRetExtracts(CallInst &CI, unsigned Width) {
  SmallVector<ExtractValueInst *, 4> Extracts;
  for (User *U : CI.users()) {
    if (isResRetStatusMarker(U))
      continue;
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] >= Width)
      return std::nullopt;
    Extracts.push_back(EV);
  }
  return Extracts;
}

bool replaceResRetExtracts(CallInst &CI, unsigned Width, Value *Loaded,
                           IRBuilder<> &Builder) {
  auto Extracts = getResRetExtracts(CI, Width);
  if (!Extracts)
    return false;
  auto *VecTy = dyn_cast<FixedVectorType>(Loaded->getType());
  for (ExtractValueInst *EV : *Extracts) {
    Builder.SetInsertPoint(EV);
    Value *Component =
        VecTy ? Builder.CreateExtractElement(Loaded, EV->getIndices()[0])
              : Loaded;
    EV->replaceAllUsesWith(Component);
    EV->eraseFromParent();
  }
  replaceResRetStatus(CI, Loaded);
  return true;
}

/// Raises a `dx.op.sample` (opcode 60, implicit-LOD sample) call on an
/// already-raised `dx.Texture` handle and `dx.Sampler` handle into
/// `llvm.dx.resource.sample`, reassembling the split `Coord0..3`/`Offset0..2`
/// scalar operands back into the fixed vectors the canonical intrinsic
/// expects (see `lowerSampleOp` in
/// `llvm/lib/Target/DirectX/DXILOpLowering.cpp`, the exact forward direction
/// this inverts), keyed by the handle's dimensionality for how many of each
/// are meaningful. A real `Clamp` (the trailing operand) raises to
/// `int_dx_resource_samplebias_clamp` with a zero bias, which is equivalent.
bool raiseSample(CallInst &CI) {
  if (CI.arg_size() !=
      11) // opcode, Handle, Sampler, Coord0-3, Offset0-2, Clamp
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(2));
  if (!HandleTy || !Sampler || !isa<dxil::SamplerExtType>(Sampler->getType()))
    return false;
  Value *Clamp = CI.getArgOperand(10);
  bool HasClamp = !isa<UndefValue>(Clamp);
  if (HasClamp && !Clamp->getType()->isFloatTy())
    return false;

  unsigned NumCoords = getTextureCoordComponents(HandleTy->getDimension());
  if (NumCoords == 0)
    return false;
  unsigned NumOffsets = getTextureOffsetComponents(HandleTy->getDimension());

  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 4> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  SmallVector<Value *, 3> Offsets;
  for (unsigned I = 0; I != NumOffsets; ++I)
    Offsets.push_back(CI.getArgOperand(7 + I));

  Value *Coord = packTextureVector(Builder, Coords);
  Value *Offset = packTextureVector(Builder, Offsets);
  if (!Offset)
    Offset = PoisonValue::get(Type::getInt32Ty(CI.getContext()));

  Type *ElemTy = HandleTy->getResourceType();
  unsigned Width = isa<FixedVectorType>(ElemTy)
                       ? cast<FixedVectorType>(ElemTy)->getNumElements()
                       : 1;
  Value *Loaded;
  if (HasClamp) {
    // An implicit-LOD sample with a MinLOD clamp is a zero-bias clamped
    // biased sample.
    Function *SampleFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_samplebias_clamp,
        {ElemTy, HandleTy, Sampler->getType(), Coord->getType(),
         Offset->getType()});
    Loaded = Builder.CreateCall(
        SampleFn, {Handle, Sampler, Coord,
                   ConstantFP::get(Builder.getFloatTy(), 0.0), Offset, Clamp});
  } else {
    Function *SampleFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_sample,
        {ElemTy, HandleTy, Sampler->getType(), Coord->getType(),
         Offset->getType()});
    Loaded = Builder.CreateCall(SampleFn, {Handle, Sampler, Coord, Offset});
  }
  if (!replaceResRetExtracts(CI, Width, Loaded, Builder))
    return false;
  CI.eraseFromParent();
  return true;
}

/// Raises `dx.op.calculateLOD` (opcode 81: handle, sampler, Coord0-2,
/// Clamped) into `llvm.dx.resource.calculate.lod` or its `.unclamped` twin.
/// The coordinate carries only the axes the LOD depends on: none of the
/// array layers, so 2D arrays take two components and cube arrays three.
bool raiseCalculateLOD(CallInst &CI) {
  if (CI.arg_size() != 7 || !CI.getType()->isFloatTy())
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(2));
  auto *Clamped = dyn_cast<ConstantInt>(CI.getArgOperand(6));
  if (!HandleTy || !Sampler || !isa<dxil::SamplerExtType>(Sampler->getType()) ||
      !Clamped)
    return false;
  unsigned NumCoords;
  switch (HandleTy->getDimension()) {
  case dxil::ResourceKind::Texture1D:
  case dxil::ResourceKind::Texture1DArray:
    NumCoords = 1;
    break;
  case dxil::ResourceKind::Texture2D:
  case dxil::ResourceKind::Texture2DArray:
    NumCoords = 2;
    break;
  case dxil::ResourceKind::Texture3D:
  case dxil::ResourceKind::TextureCube:
  case dxil::ResourceKind::TextureCubeArray:
    NumCoords = 3;
    break;
  default:
    return false;
  }
  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 3> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  Value *Coord = packTextureVector(Builder, Coords);
  Function *LodFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(),
      Clamped->isOne() ? Intrinsic::dx_resource_calculate_lod
                       : Intrinsic::dx_resource_calculate_lod_unclamped,
      {HandleTy, Sampler->getType(), Coord->getType()});
  Value *Lod = Builder.CreateCall(LodFn, {Handle, Sampler, Coord});
  Lod->takeName(&CI);
  CI.replaceAllUsesWith(Lod);
  CI.eraseFromParent();
  return true;
}

/// Raises FP32 or i32 `SampleBias` (61) or `SampleGrad` (63), preserving real
/// MinLod clamps and either bias or spatial derivatives (never array-layer
/// gradients).
/// Validate the complete result and operand shapes before adding a sample.
bool raiseSampleBiasOrGrad(CallInst &CI, bool IsGrad) {
  if (CI.arg_size() != (IsGrad ? 17u : 12u))
    return false;
  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!RetTy || RetTy->getNumElements() != 5 ||
      !RetTy->getElementType(4)->isIntegerTy(32))
    return false;
  Type *ValueTy = RetTy->getElementType(0);
  if (!ValueTy->isFloatTy() && !ValueTy->isIntegerTy(32))
    return false;
  for (unsigned I = 0; I < 4; ++I)
    if (RetTy->getElementType(I) != ValueTy ||
        !CI.getArgOperand(3 + I)->getType()->isFloatTy())
      return false;
  for (unsigned I = 7; I < 10; ++I)
    if (!CI.getArgOperand(I)->getType()->isIntegerTy(32))
      return false;
  for (unsigned I = 10; I < CI.arg_size(); ++I)
    if (!CI.getArgOperand(I)->getType()->isFloatTy())
      return false;

  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(2));
  auto *SamplerTy =
      Sampler ? dyn_cast<dxil::SamplerExtType>(Sampler->getType()) : nullptr;
  if (!HandleTy || HandleTy->getNumTypeParameters() != 1 ||
      HandleTy->getNumIntParameters() < 4 || !SamplerTy ||
      !SamplerTy->getNumIntParameters() ||
      SamplerTy->getIntParameter(0) !=
          static_cast<unsigned>(dxil::SamplerType::Default))
    return false;
  unsigned NumCoords = getTextureCoordComponents(HandleTy->getDimension());
  if (!NumCoords)
    return false;
  unsigned NumOffsets = getTextureOffsetComponents(HandleTy->getDimension());
  for (unsigned I = NumOffsets; I < 3; ++I) {
    auto *Offset = dyn_cast<Constant>(CI.getArgOperand(7 + I));
    if (!Offset || (!isa<UndefValue>(Offset) && !Offset->isNullValue()))
      return false;
  }
  unsigned NumGrad = NumOffsets ? NumOffsets : 3;
  if (IsGrad)
    for (unsigned Start : {10u, 13u})
      for (unsigned I = NumGrad; I < 3; ++I) {
        auto *Grad = dyn_cast<Constant>(CI.getArgOperand(Start + I));
        if (!Grad || (!isa<UndefValue>(Grad) && !Grad->isNullValue()))
          return false;
      }
  Type *ElemTy = HandleTy->getResourceType();
  auto *VecTy = dyn_cast<FixedVectorType>(ElemTy);
  unsigned Width = VecTy ? VecTy->getNumElements() : 1;
  if (ElemTy->getScalarType() != ValueTy || Width > 4 ||
      !getResRetExtracts(CI, Width))
    return false;

  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 4> Coords;
  for (unsigned I = 0; I < NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  SmallVector<Value *, 3> Offsets;
  for (unsigned I = 0; I < NumOffsets; ++I)
    Offsets.push_back(CI.getArgOperand(7 + I));
  Value *Coord = packTextureVector(Builder, Coords);
  Value *Offset = packTextureVector(Builder, Offsets);
  if (!Offset)
    Offset = PoisonValue::get(Builder.getInt32Ty());
  Value *Clamp = CI.getArgOperand(IsGrad ? 16 : 11);
  bool HasClamp = !isa<UndefValue>(Clamp);
  Intrinsic::ID ID = IsGrad
                         ? (HasClamp ? Intrinsic::dx_resource_samplegrad_clamp
                                     : Intrinsic::dx_resource_samplegrad)
                         : (HasClamp ? Intrinsic::dx_resource_samplebias_clamp
                                     : Intrinsic::dx_resource_samplebias);
  SmallVector<Type *, 7> Overloads = {ElemTy, HandleTy, SamplerTy,
                                      Coord->getType()};
  SmallVector<Value *, 7> Args = {Handle, Sampler, Coord};
  if (IsGrad) {
    for (unsigned Start : {10u, 13u}) {
      SmallVector<Value *, 3> Components;
      for (unsigned I = 0; I < NumGrad; ++I)
        Components.push_back(CI.getArgOperand(Start + I));
      Value *Grad = packTextureVector(Builder, Components);
      Overloads.push_back(Grad->getType());
      Args.push_back(Grad);
    }
  } else {
    Args.push_back(CI.getArgOperand(10));
  }
  Overloads.push_back(Offset->getType());
  Args.push_back(Offset);
  auto *SampleFn =
      Intrinsic::getOrInsertDeclaration(CI.getModule(), ID, Overloads);
  if (HasClamp)
    Args.push_back(Clamp);
  Value *Loaded = Builder.CreateCall(SampleFn, Args);
  if (!replaceResRetExtracts(CI, Width, Loaded, Builder))
    llvm_unreachable("sample uses were validated before mutation");
  CI.eraseFromParent();
  return true;
}

/// Raises a `dx.op.sampleLevel` (opcode 62, explicit-LOD sample) call into
/// `llvm.dx.resource.samplelevel`, the same coordinate/offset reassembly as
/// `raiseSample` plus the explicit LOD operand (`SampleLevel` has no
/// `Clamp` operand at all -- see DXIL.td).
bool raiseSampleLevel(CallInst &CI) {
  if (CI.arg_size() != 11) // opcode, Handle, Sampler, Coord0-3, Offset0-2, LOD
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(2));
  if (!HandleTy || !Sampler || !isa<dxil::SamplerExtType>(Sampler->getType()))
    return false;

  unsigned NumCoords = getTextureCoordComponents(HandleTy->getDimension());
  if (NumCoords == 0)
    return false;
  unsigned NumOffsets = getTextureOffsetComponents(HandleTy->getDimension());

  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 4> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  SmallVector<Value *, 3> Offsets;
  for (unsigned I = 0; I != NumOffsets; ++I)
    Offsets.push_back(CI.getArgOperand(7 + I));

  Value *Coord = packTextureVector(Builder, Coords);
  Value *Offset = packTextureVector(Builder, Offsets);
  if (!Offset)
    Offset = PoisonValue::get(Type::getInt32Ty(CI.getContext()));
  Value *Lod = CI.getArgOperand(10);

  Type *ElemTy = HandleTy->getResourceType();
  unsigned Width = isa<FixedVectorType>(ElemTy)
                       ? cast<FixedVectorType>(ElemTy)->getNumElements()
                       : 1;
  Function *SampleLevelFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_samplelevel,
      {ElemTy, HandleTy, Sampler->getType(), Coord->getType(),
       Offset->getType()});
  Value *Loaded =
      Builder.CreateCall(SampleLevelFn, {Handle, Sampler, Coord, Lod, Offset});
  if (!replaceResRetExtracts(CI, Width, Loaded, Builder))
    return false;
  CI.eraseFromParent();
  return true;
}

/// Raises FP32 `SampleCmp` (64)/`SampleCmpLevelZero` (65), preserving the
/// comparison reference and any real implicit-LOD clamp, or SM 6.7
/// `SampleCmpLevel` (224, \p IsLevel) into `feme.dx.resource.samplecmplevel`
/// (handle, sampler, coordinate, reference, offset, LOD), which has no LLVM
/// intrinsic and which ResourceLowering lowers like `samplecmplevelzero` with
/// the real LOD.
/// Only result field zero is defined; status/aggregate uses remain unraised.
bool raiseSampleCmp(CallInst &CI, bool IsLevelZero, bool IsLevel = false) {
  if (CI.arg_size() != (IsLevelZero ? 11u : 12u))
    return false;
  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!RetTy || RetTy->getNumElements() != 5 ||
      !RetTy->getElementType(0)->isFloatTy() || !getResRetExtracts(CI, 1))
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(2));
  auto *SamplerTy =
      Sampler ? dyn_cast<dxil::SamplerExtType>(Sampler->getType()) : nullptr;
  if (!HandleTy || HandleTy->getNumTypeParameters() != 1 ||
      HandleTy->getNumIntParameters() < 4 || !SamplerTy ||
      !SamplerTy->getNumIntParameters() ||
      SamplerTy->getIntParameter(0) !=
          static_cast<unsigned>(dxil::SamplerType::Comparison) ||
      HandleTy->getDimension() == dxil::ResourceKind::Texture3D)
    return false;
  unsigned NumCoords = getTextureCoordComponents(HandleTy->getDimension());
  if (!NumCoords)
    return false;
  unsigned NumOffsets = getTextureOffsetComponents(HandleTy->getDimension());
  if (!CI.getArgOperand(10)->getType()->isFloatTy())
    return false;
  if (!IsLevelZero && !CI.getArgOperand(11)->getType()->isFloatTy())
    return false;
  for (unsigned I = 0; I != NumCoords; ++I)
    if (!CI.getArgOperand(3 + I)->getType()->isFloatTy())
      return false;
  for (unsigned I = 0; I != NumOffsets; ++I)
    if (!CI.getArgOperand(7 + I)->getType()->isIntegerTy(32))
      return false;
  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 4> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  SmallVector<Value *, 3> Offsets;
  for (unsigned I = 0; I != NumOffsets; ++I)
    Offsets.push_back(CI.getArgOperand(7 + I));
  Value *Coord = packTextureVector(Builder, Coords);
  Value *Offset = packTextureVector(Builder, Offsets);
  if (!Offset)
    Offset = PoisonValue::get(Builder.getInt32Ty());
  if (IsLevel) {
    Value *Lod = CI.getArgOperand(11);
    if (isa<UndefValue>(Lod))
      Lod = ConstantFP::get(Builder.getFloatTy(), 0.0);
    SmallVector<Value *, 6> Args = {
        Handle, Sampler, Coord, CI.getArgOperand(10), Offset, Lod};
    SmallVector<Type *, 6> Types;
    std::string Name = "feme.dx.resource.samplecmplevel";
    raw_string_ostream OS(Name);
    for (Value *Arg : Args) {
      Types.push_back(Arg->getType());
      OS << "." << *Arg->getType();
    }
    FunctionCallee SampleFn = CI.getModule()->getOrInsertFunction(
        Name, FunctionType::get(Builder.getFloatTy(), Types, false));
    Value *Loaded = Builder.CreateCall(SampleFn, Args);
    if (!replaceResRetExtracts(CI, 1, Loaded, Builder))
      llvm_unreachable("comparison result uses were validated before mutation");
    CI.eraseFromParent();
    return true;
  }
  bool HasClamp = !IsLevelZero && !isa<UndefValue>(CI.getArgOperand(11));
  Intrinsic::ID ID = IsLevelZero ? Intrinsic::dx_resource_samplecmplevelzero
                     : HasClamp  ? Intrinsic::dx_resource_samplecmp_clamp
                                 : Intrinsic::dx_resource_samplecmp;
  auto *SampleFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), ID,
      {Builder.getFloatTy(), HandleTy, SamplerTy, Coord->getType(),
       Offset->getType()});
  SmallVector<Value *, 6> Args = {Handle, Sampler, Coord, CI.getArgOperand(10),
                                  Offset};
  if (HasClamp)
    Args.push_back(CI.getArgOperand(11));
  Value *Loaded = Builder.CreateCall(SampleFn, Args);
  if (!replaceResRetExtracts(CI, 1, Loaded, Builder))
    llvm_unreachable("comparison result uses were validated before mutation");
  CI.eraseFromParent();
  return true;
}

/// Raises SM 6.8 FP32 `SampleCmpBias` (255) or `SampleCmpGrad` (254, \p
/// IsGrad) into `feme.dx.resource.samplecmpbias` (handle, sampler,
/// coordinate, reference, offset, bias, clamp) or
/// `feme.dx.resource.samplecmpgrad` (handle, sampler, coordinate, reference,
/// offset, ddx, ddy, clamp). Neither has an LLVM intrinsic; ResourceLowering
/// lowers both like `samplecmp`, with the bias or the explicit derivatives.
/// An undef clamp means "no clamp" and is kept undef. Gradient components
/// beyond the texture's spatial dimensions must be undef or zero.
bool raiseSampleCmpBiasOrGrad(CallInst &CI, bool IsGrad) {
  if (CI.arg_size() != (IsGrad ? 18u : 13u))
    return false;
  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!RetTy || RetTy->getNumElements() != 5 ||
      !RetTy->getElementType(0)->isFloatTy() || !getResRetExtracts(CI, 1))
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(2));
  auto *SamplerTy =
      Sampler ? dyn_cast<dxil::SamplerExtType>(Sampler->getType()) : nullptr;
  if (!HandleTy || HandleTy->getNumTypeParameters() != 1 ||
      HandleTy->getNumIntParameters() < 4 || !SamplerTy ||
      !SamplerTy->getNumIntParameters() ||
      SamplerTy->getIntParameter(0) !=
          static_cast<unsigned>(dxil::SamplerType::Comparison) ||
      HandleTy->getDimension() == dxil::ResourceKind::Texture3D)
    return false;
  unsigned NumCoords = getTextureCoordComponents(HandleTy->getDimension());
  if (!NumCoords)
    return false;
  unsigned NumOffsets = getTextureOffsetComponents(HandleTy->getDimension());
  for (unsigned I = 0; I != NumCoords; ++I)
    if (!CI.getArgOperand(3 + I)->getType()->isFloatTy())
      return false;
  for (unsigned I = 0; I != NumOffsets; ++I)
    if (!CI.getArgOperand(7 + I)->getType()->isIntegerTy(32))
      return false;
  for (unsigned I = 10; I < CI.arg_size(); ++I)
    if (!CI.getArgOperand(I)->getType()->isFloatTy())
      return false;
  unsigned NumGrad = NumOffsets ? NumOffsets : 3;
  if (IsGrad)
    for (unsigned Start : {11u, 14u})
      for (unsigned I = NumGrad; I < 3; ++I) {
        auto *Grad = dyn_cast<Constant>(CI.getArgOperand(Start + I));
        if (!Grad || (!isa<UndefValue>(Grad) && !Grad->isNullValue()))
          return false;
      }

  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 4> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  SmallVector<Value *, 3> Offsets;
  for (unsigned I = 0; I != NumOffsets; ++I)
    Offsets.push_back(CI.getArgOperand(7 + I));
  Value *Coord = packTextureVector(Builder, Coords);
  Value *Offset = packTextureVector(Builder, Offsets);
  if (!Offset)
    Offset = PoisonValue::get(Builder.getInt32Ty());
  SmallVector<Value *, 8> Args = {Handle, Sampler, Coord, CI.getArgOperand(10),
                                  Offset};
  if (IsGrad) {
    for (unsigned Start : {11u, 14u}) {
      SmallVector<Value *, 3> Components;
      for (unsigned I = 0; I < NumGrad; ++I)
        Components.push_back(CI.getArgOperand(Start + I));
      Args.push_back(packTextureVector(Builder, Components));
    }
    Args.push_back(CI.getArgOperand(17));
  } else {
    Args.push_back(CI.getArgOperand(11));
    Args.push_back(CI.getArgOperand(12));
  }
  SmallVector<Type *, 8> Types;
  std::string Name = IsGrad ? "feme.dx.resource.samplecmpgrad"
                            : "feme.dx.resource.samplecmpbias";
  raw_string_ostream OS(Name);
  for (Value *Arg : Args) {
    Types.push_back(Arg->getType());
    OS << "." << *Arg->getType();
  }
  FunctionCallee SampleFn = CI.getModule()->getOrInsertFunction(
      Name, FunctionType::get(Builder.getFloatTy(), Types, false));
  Value *Loaded = Builder.CreateCall(SampleFn, Args);
  if (!replaceResRetExtracts(CI, 1, Loaded, Builder))
    llvm_unreachable("comparison result uses were validated before mutation");
  CI.eraseFromParent();
  return true;
}

/// Raises `TextureGather` (73) or `TextureGatherCmp` (74) into
/// `llvm.dx.resource.gather`/`gather_cmp`. A gather always returns four
/// values -- one per footprint texel -- whatever the texture's own width, so
/// every value field is accepted; a status read leaves the call unraised.
/// Offsets are kept as-is, including non-constant (programmable) ones.
/// SM 6.7 `TextureGatherRaw` (223, \p IsRaw) has no channel operand: it
/// gathers the raw bits of channel zero of a 16- or 32-bit texture, or of
/// channels zero and one, combined low-word first, for a 64-bit result.
bool raiseTextureGather(CallInst &CI, bool IsCmp, bool IsRaw = false) {
  // opcode, Handle, Sampler, Coord0-3, Offset0-1, Channel[, CompareValue]
  if (CI.arg_size() != (IsRaw ? 9u : IsCmp ? 11u : 10u))
    return false;
  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!RetTy || RetTy->getNumElements() != 5 ||
      !RetTy->getElementType(4)->isIntegerTy(32))
    return false;
  Type *ScalarTy = RetTy->getElementType(0);
  if (IsRaw ? !ScalarTy->isIntegerTy(16) && !ScalarTy->isIntegerTy(32) &&
                  !ScalarTy->isIntegerTy(64)
            : !ScalarTy->isFloatTy() && !ScalarTy->isIntegerTy(32))
    return false;
  for (unsigned I = 1; I < 4; ++I)
    if (RetTy->getElementType(I) != ScalarTy)
      return false;
  if (IsCmp && !ScalarTy->isFloatTy())
    return false;
  // DXC types a 64-bit raw gather's texture as 32-bit.
  Type *TextureScalarTy = IsRaw && ScalarTy->isIntegerTy(64)
                              ? Type::getInt32Ty(CI.getContext())
                              : ScalarTy;

  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(2));
  auto *SamplerTy =
      Sampler ? dyn_cast<dxil::SamplerExtType>(Sampler->getType()) : nullptr;
  if (!HandleTy || HandleTy->getNumTypeParameters() != 1 ||
      HandleTy->getNumIntParameters() < 4 || !SamplerTy ||
      !SamplerTy->getNumIntParameters() ||
      (IsCmp && SamplerTy->getIntParameter(0) !=
                    static_cast<unsigned>(dxil::SamplerType::Comparison)) ||
      HandleTy->getResourceType()->getScalarType() != TextureScalarTy)
    return false;
  auto Dim = HandleTy->getDimension();
  if (Dim != dxil::ResourceKind::Texture2D &&
      Dim != dxil::ResourceKind::Texture2DArray &&
      Dim != dxil::ResourceKind::TextureCube &&
      Dim != dxil::ResourceKind::TextureCubeArray)
    return false;
  unsigned NumCoords = getTextureCoordComponents(Dim);
  unsigned NumOffsets = getTextureOffsetComponents(Dim);
  for (unsigned I = 0; I != NumCoords; ++I)
    if (!CI.getArgOperand(3 + I)->getType()->isFloatTy())
      return false;
  for (unsigned I = 0; I != NumOffsets; ++I)
    if (!CI.getArgOperand(7 + I)->getType()->isIntegerTy(32))
      return false;
  auto *Channel = IsRaw ? ConstantInt::get(Type::getInt32Ty(CI.getContext()), 0)
                        : dyn_cast<ConstantInt>(CI.getArgOperand(9));
  if (!Channel || Channel->getZExtValue() > 3 ||
      (IsCmp && !CI.getArgOperand(10)->getType()->isFloatTy()) ||
      !getResRetExtracts(CI, 4))
    return false;

  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 4> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  SmallVector<Value *, 2> Offsets;
  for (unsigned I = 0; I != NumOffsets; ++I)
    Offsets.push_back(CI.getArgOperand(7 + I));
  Value *Coord = packTextureVector(Builder, Coords);
  Value *Offset = packTextureVector(Builder, Offsets);
  if (!Offset)
    Offset = PoisonValue::get(Builder.getInt32Ty());
  // Raw gathers fetch 32-bit words and narrow or widen them afterwards.
  Type *ResultTy =
      FixedVectorType::get(IsRaw ? Builder.getInt32Ty() : ScalarTy, 4);
  auto *GatherFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(),
      IsCmp ? Intrinsic::dx_resource_gather_cmp : Intrinsic::dx_resource_gather,
      {ResultTy, HandleTy, SamplerTy, Coord->getType(), Offset->getType()});
  auto Gather = [&](ConstantInt *Component) -> Value * {
    SmallVector<Value *, 6> Args = {Handle, Sampler, Coord};
    if (IsCmp)
      Args.push_back(CI.getArgOperand(10));
    Args.push_back(Component);
    Args.push_back(Offset);
    return Builder.CreateCall(GatherFn, Args);
  };
  Value *Gathered = Gather(Channel);
  if (IsRaw && ScalarTy->isIntegerTy(16)) {
    Gathered = Builder.CreateTrunc(Gathered, FixedVectorType::get(ScalarTy, 4));
  } else if (IsRaw && ScalarTy->isIntegerTy(64)) {
    auto *WideTy = FixedVectorType::get(ScalarTy, 4);
    Value *High = Builder.CreateZExt(Gather(Builder.getInt32(1)), WideTy);
    Gathered = Builder.CreateOr(Builder.CreateZExt(Gathered, WideTy),
                                Builder.CreateShl(High, 32));
  }
  if (!replaceResRetExtracts(CI, 4, Gathered, Builder))
    llvm_unreachable("gather result uses were validated before mutation");
  CI.eraseFromParent();
  return true;
}

/// Raises a `dx.op.textureLoad` (opcode 66) call on an already-raised
/// texture handle into `llvm.dx.resource.load.level` or `load.ms`: a
/// no-sampler texel fetch. Opcode 66's mip slot carries the sample index
/// for `dx.MSTexture`; `load.ms` models that distinction explicitly.
/// Coordinates are integer, unlike
/// `Sample`'s floating-point ones, so no separate offset-component helper is
/// needed -- `TextureLoad`'s own 3-wide `Coord0..2`/`Offset0..2` operand
/// pairs are simply truncated to \p Dim's component count.
bool raiseTextureLoad(CallInst &CI) {
  if (CI.arg_size() != 9) // opcode, Handle, MipLevel, Coord0-2, Offset0-2
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  if (!HandleTy || !isa<dxil::TextureExtType, dxil::MSTextureExtType>(HandleTy))
    return false;
  bool IsMS = isa<dxil::MSTextureExtType>(HandleTy);
  auto Dim = IsMS ? cast<dxil::MSTextureExtType>(HandleTy)->getDimension()
                  : cast<dxil::TextureExtType>(HandleTy)->getDimension();
  if (IsMS && Dim != dxil::ResourceKind::Texture2DMS &&
      Dim != dxil::ResourceKind::Texture2DMSArray)
    return false;
  unsigned NumCoords = IsMS ? (Dim == dxil::ResourceKind::Texture2DMS ? 2 : 3)
                            : getTextureCoordComponents(Dim);
  if (NumCoords == 0 || NumCoords > 3)
    return false;
  unsigned NumOffsets = IsMS ? 2 : getTextureOffsetComponents(Dim);
  Type *ElemTy = HandleTy->getTypeParameter(0);
  unsigned Width = isa<FixedVectorType>(ElemTy)
                       ? cast<FixedVectorType>(ElemTy)->getNumElements()
                       : 1;
  if (!getResRetExtracts(CI, Width))
    return false;

  IRBuilder<> Builder(&CI);
  Value *MipLevel = CI.getArgOperand(2);
  // UAV loads address the view's sole mip; DXIL leaves this operand undefined.
  if (!IsMS && cast<dxil::TextureExtType>(HandleTy)->isWriteable())
    MipLevel = Builder.getInt32(0);
  SmallVector<Value *, 3> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(3 + I));
  SmallVector<Value *, 3> Offsets;
  for (unsigned I = 0; I != NumOffsets; ++I)
    Offsets.push_back(CI.getArgOperand(6 + I));

  Value *Coord = packTextureVector(Builder, Coords);
  Value *Offset = packTextureVector(Builder, Offsets);
  // DXIL omits an all-zero offset by leaving every spatial operand undefined.
  if ((Dim == dxil::ResourceKind::Texture3D ||
       Dim == dxil::ResourceKind::Texture1D ||
       Dim == dxil::ResourceKind::Texture1DArray ||
       Dim == dxil::ResourceKind::Texture2D ||
       Dim == dxil::ResourceKind::Texture2DArray ||
       Dim == dxil::ResourceKind::Texture2DMS ||
       Dim == dxil::ResourceKind::Texture2DMSArray) &&
      llvm::all_of(Offsets, [](Value *V) { return isa<UndefValue>(V); }))
    Offset = Constant::getNullValue(Offset->getType());
  if (!Offset)
    Offset = PoisonValue::get(Type::getInt32Ty(CI.getContext()));

  SmallVector<Type *, 5> Overloads{ElemTy, HandleTy, Coord->getType()};
  if (!IsMS)
    Overloads.push_back(MipLevel->getType());
  Overloads.push_back(Offset->getType());
  Function *LoadLevelFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(),
      IsMS ? Intrinsic::dx_resource_load_ms : Intrinsic::dx_resource_load_level,
      Overloads);
  Value *Loaded =
      Builder.CreateCall(LoadLevelFn, {Handle, Coord, MipLevel, Offset});
  if (!replaceResRetExtracts(CI, Width, Loaded, Builder))
    return false;
  CI.eraseFromParent();
  return true;
}

/// Raises a `dx.op.textureStore` (opcode 67) call on an already-raised
/// `dx.Texture` handle into `llvm.dx.resource.store.texture`, the write
/// counterpart `raiseTextureLoad` inverts the read side of. `TextureStore`'s
/// `Coord0..2` operands are simply truncated to \p Dim's component count
/// (as `raiseTextureLoad` does for its own `Coord0..2`); its four scalar
/// `Val0..3` operands are reassembled into the handle's element (vector)
/// type the same way `raiseTypedBufferStore` reassembles `BufferStore`'s.
/// Only a full-width write (a write mask selecting every one of the
/// element's components, e.g. `0b1111` for a `<4 x T>`) is raised, matching
/// `raiseTypedBufferStore`'s identical narrowing -- a partial-component
/// texture write is left unraised for now.
bool raiseTextureStore(CallInst &CI) {
  if (CI.arg_size() != 10) // opcode, Handle, Coord0-2, Val0-3, Mask
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::TextureExtType>(Handle->getType()) : nullptr;
  if (!HandleTy)
    return false;

  unsigned NumCoords = getTextureCoordComponents(HandleTy->getDimension());
  if (NumCoords == 0 || NumCoords > 3)
    return false;

  std::optional<uint64_t> Mask = getConstInt(CI.getArgOperand(9));
  if (!Mask)
    return false;
  unsigned Width = getContiguousMaskWidth(*Mask);
  Type *ElemTy = HandleTy->getResourceType();
  auto *VecTy = dyn_cast<FixedVectorType>(ElemTy);
  unsigned ElemWidth = VecTy ? VecTy->getNumElements() : 1;
  // SM 6.6 DXC emits a full 0b1111 mask even for narrower elements (e.g.
  // `RWTexture2D<uint2>`); the extra payload channels are ignored.
  if (Width != ElemWidth && Width != 4)
    return false;

  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 3> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(2 + I));
  Value *Coord = packTextureVector(Builder, Coords);

  Value *Stored = CI.getArgOperand(5);
  if (VecTy) {
    Stored = PoisonValue::get(VecTy);
    for (unsigned I = 0; I != ElemWidth; ++I)
      Stored = Builder.CreateInsertElement(Stored, CI.getArgOperand(5 + I),
                                           Builder.getInt32(I));
  }
  if (Stored->getType() != ElemTy)
    return false;

  Function *StoreFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_store_texture,
      {HandleTy, Coord->getType(), ElemTy});
  Builder.CreateCall(StoreFn, {Handle, Coord, Stored});
  CI.eraseFromParent();
  return true;
}

/// Raises an SM 6.7 `dx.op.textureStoreSample` (opcode 225: handle,
/// Coord0-2, Val0-3, mask, sample index) to a writeable multisampled texture
/// into `feme.dx.resource.storesample` (handle, coordinate, texel, sample),
/// which has no LLVM intrinsic and which ResourceLowering lowers to the
/// multisampled image stores. The mask rules match `raiseTextureStore`.
bool raiseTextureStoreSample(CallInst &CI) {
  if (CI.arg_size() != 11)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::MSTextureExtType>(Handle->getType()) : nullptr;
  if (!HandleTy || !HandleTy->isWriteable() ||
      (HandleTy->getDimension() != dxil::ResourceKind::Texture2DMS &&
       HandleTy->getDimension() != dxil::ResourceKind::Texture2DMSArray) ||
      !CI.getArgOperand(10)->getType()->isIntegerTy(32))
    return false;
  unsigned NumCoords =
      HandleTy->getDimension() == dxil::ResourceKind::Texture2DMS ? 2 : 3;
  std::optional<uint64_t> Mask = getConstInt(CI.getArgOperand(9));
  if (!Mask)
    return false;
  unsigned Width = getContiguousMaskWidth(*Mask);
  Type *ElemTy = HandleTy->getResourceType();
  auto *VecTy = dyn_cast<FixedVectorType>(ElemTy);
  unsigned ElemWidth = VecTy ? VecTy->getNumElements() : 1;
  if ((Width != ElemWidth && Width != 4) ||
      CI.getArgOperand(5)->getType() != ElemTy->getScalarType())
    return false;

  IRBuilder<> Builder(&CI);
  SmallVector<Value *, 3> Coords;
  for (unsigned I = 0; I != NumCoords; ++I)
    Coords.push_back(CI.getArgOperand(2 + I));
  Value *Coord = packTextureVector(Builder, Coords);
  Value *Stored = CI.getArgOperand(5);
  if (VecTy) {
    Stored = PoisonValue::get(VecTy);
    for (unsigned I = 0; I != ElemWidth; ++I)
      Stored = Builder.CreateInsertElement(Stored, CI.getArgOperand(5 + I),
                                           Builder.getInt32(I));
  }
  std::string Name = "feme.dx.resource.storesample.";
  raw_string_ostream(Name) << *HandleTy;
  FunctionCallee StoreFn = CI.getModule()->getOrInsertFunction(
      Name,
      FunctionType::get(
          Builder.getVoidTy(),
          {HandleTy, Coord->getType(), ElemTy, Builder.getInt32Ty()}, false));
  Builder.CreateCall(StoreFn, {Handle, Coord, Stored, CI.getArgOperand(10)});
  CI.eraseFromParent();
  return true;
}

/// Raises dimension extracts to scalar/pair/triple queries; field 2 is
/// supported for 2D-array layers, 3D depth and cube-array elements.
/// Sampled 1D/array, 2D/array, 3D and cube/array queries with a meaningful
/// mip or field-3 count use
/// `getdimensions.levels.x/xy/xyz`,
/// mapping field 3 after the dimensions. Aggregate uses remain unsupported.
/// 2DMS/array queries use samples.xy/xyz for field-3 sample counts, without
/// a mip operand; field 2 is supported only for array layers.
/// Other shapes require an unused/zero mip; buffers accept only field 0 (DXC
/// supplies a structured buffer's HLSL stride as a constant).
bool raiseGetDimensions(CallInst &CI) {
  if (CI.arg_size() != 3) // opcode, Handle, MipLevel
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  if (!Handle)
    return false;
  auto *RawType = dyn_cast<dxil::RawBufferExtType>(Handle->getType());
  bool IsBuffer = RawType || isa<dxil::TypedBufferExtType>(Handle->getType());
  if (!IsBuffer &&
      !isa<dxil::TextureExtType, dxil::MSTextureExtType>(Handle->getType()))
    return false;
  Value *Mip = CI.getArgOperand(2);
  auto *ConstantMip = dyn_cast<ConstantInt>(Mip);
  bool NeedsLevels =
      !isa<UndefValue>(Mip) && (!ConstantMip || !ConstantMip->isZero());
  auto *TextureTy = dyn_cast<dxil::TextureExtType>(Handle->getType());
  auto *MSTy = dyn_cast<dxil::MSTextureExtType>(Handle->getType());
  bool IsMS =
      MSTy && (MSTy->getDimension() == dxil::ResourceKind::Texture2DMS ||
               MSTy->getDimension() == dxil::ResourceKind::Texture2DMSArray);
  bool Is1D =
      TextureTy && TextureTy->getDimension() == dxil::ResourceKind::Texture1D;
  bool Is2DArray = TextureTy && TextureTy->getDimension() ==
                                    dxil::ResourceKind::Texture2DArray;
  bool HasThirdDimension =
      Is2DArray ||
      (IsMS && MSTy->getDimension() == dxil::ResourceKind::Texture2DMSArray) ||
      (TextureTy &&
       (TextureTy->getDimension() == dxil::ResourceKind::Texture3D ||
        TextureTy->getDimension() == dxil::ResourceKind::TextureCubeArray));
  bool CanQueryLevels =
      TextureTy && !TextureTy->isWriteable() &&
      (TextureTy->getDimension() == dxil::ResourceKind::Texture2D ||
       TextureTy->getDimension() == dxil::ResourceKind::Texture1DArray ||
       TextureTy->getDimension() == dxil::ResourceKind::TextureCube || Is1D ||
       HasThirdDimension);
  if (NeedsLevels && !CanQueryLevels)
    return false;

  SmallVector<ExtractValueInst *, 2> Extracts;
  bool NeedsHeight = false;
  bool NeedsThirdDimension = false;
  bool NeedsSamples = false;
  for (User *U : CI.users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1)
      return false;
    uint64_t Field = EV->getIndices()[0];
    if (Field > 3 || (Field == 2 && !HasThirdDimension) ||
        (Field == 3 && !CanQueryLevels && !IsMS) || (IsBuffer && Field != 0) ||
        (Is1D && Field == 1))
      return false;
    NeedsHeight |= (Field == 1);
    NeedsThirdDimension |= (Field == 2);
    NeedsLevels |= (Field == 3 && !IsMS);
    NeedsSamples |= (Field == 3 && IsMS);
    Extracts.push_back(EV);
  }
  if (Extracts.empty())
    return false;
  // `CI.users()`'s order is the def-use list's, not program order; sort by
  // field index so the emitted `extractelement`s (and this raiser's own
  // behavior) do not depend on that incidental order.
  llvm::sort(Extracts, [](const ExtractValueInst *A,
                          const ExtractValueInst *B) {
    return A->getIndices()[0] < B->getIndices()[0];
  });

  IRBuilder<> Builder(&CI);
  Value *Dimensions;
  if (NeedsSamples) {
    Function *GetDimensionsSamplesFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(),
        HasThirdDimension ? Intrinsic::dx_resource_getdimensions_samples_xyz
                          : Intrinsic::dx_resource_getdimensions_samples_xy,
        {Handle->getType()});
    Dimensions = Builder.CreateCall(GetDimensionsSamplesFn, {Handle});
  } else if (NeedsLevels) {
    Function *GetDimensionsLevelsFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(),
        Is1D                ? Intrinsic::dx_resource_getdimensions_levels_x
        : HasThirdDimension ? Intrinsic::dx_resource_getdimensions_levels_xyz
                            : Intrinsic::dx_resource_getdimensions_levels_xy,
        {Handle->getType()});
    Value *Level = isa<UndefValue>(Mip) ? Builder.getInt32(0) : Mip;
    Dimensions = Builder.CreateCall(GetDimensionsLevelsFn, {Handle, Level});
  } else if (NeedsThirdDimension) {
    Function *GetDimensionsXYZFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_getdimensions_xyz,
        {Handle->getType()});
    Dimensions = Builder.CreateCall(GetDimensionsXYZFn, {Handle});
  } else if (NeedsHeight) {
    Function *GetDimensionsXYFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_getdimensions_xy,
        {Handle->getType()});
    Dimensions = Builder.CreateCall(GetDimensionsXYFn, {Handle});
  } else {
    Function *GetDimensionsXFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_getdimensions_x,
        {Handle->getType()});
    Dimensions = Builder.CreateCall(GetDimensionsXFn, {Handle});
  }

  for (ExtractValueInst *EV : Extracts) {
    Value *Replacement =
        NeedsHeight || NeedsThirdDimension || NeedsLevels || NeedsSamples
            ? Builder.CreateExtractElement(
                  Dimensions, Builder.getInt32(EV->getIndices()[0] == 3
                                                   ? (Is1D                ? 1
                                                      : HasThirdDimension ? 3
                                                                          : 2)
                                                   : EV->getIndices()[0]))
            : Dimensions;
    EV->replaceAllUsesWith(Replacement);
    EV->eraseFromParent();
  }
  CI.eraseFromParent();
  return true;
}

/// Raises a `dx.op.writeSamplerFeedback{,Bias,Level,Grad}` call (opcodes
/// 174-177) into `feme.dx.resource.writefeedback`, which ResourceLowering
/// lowers to `feme.cpu.image.writefeedback`. Its operands are the feedback,
/// texture and sampler handles, then U, V, the array slice, flags (bit 0
/// arrayed, bit 1 explicit level, bit 2 implicit derivatives), the level,
/// the bias and dU/dx, dU/dy, dV/dx, dV/dy. The clamp operand is dropped:
/// stock WARP ignores it.
bool raiseWriteSamplerFeedback(CallInst &CI, unsigned Opcode) {
  unsigned ExpectedArgs = Opcode == 177 ? 15 : Opcode == 175 ? 10 : 9;
  if (CI.arg_size() != ExpectedArgs)
    return false;
  Value *Feedback = lookThroughCastHandle(CI.getArgOperand(1));
  auto *FeedbackTy =
      Feedback ? dyn_cast<dxil::FeedbackTextureExtType>(Feedback->getType())
               : nullptr;
  Value *Texture = lookThroughCastHandle(CI.getArgOperand(2));
  auto *TextureTy =
      Texture ? dyn_cast<dxil::TextureExtType>(Texture->getType()) : nullptr;
  Value *Sampler = lookThroughCastHandle(CI.getArgOperand(3));
  if (!FeedbackTy || !TextureTy || !Sampler ||
      !isa<dxil::SamplerExtType>(Sampler->getType()))
    return false;
  bool IsArray =
      FeedbackTy->getDimension() == dxil::ResourceKind::FeedbackTexture2DArray;
  if (TextureTy->getDimension() != (IsArray ? dxil::ResourceKind::Texture2DArray
                                            : dxil::ResourceKind::Texture2D))
    return false;

  IRBuilder<> Builder(&CI);
  Value *Zero = ConstantFP::get(Builder.getFloatTy(), 0.0);
  auto Operand = [&](unsigned I) -> Value * {
    Value *V = CI.getArgOperand(I);
    return isa<UndefValue>(V) ? Zero : V;
  };
  unsigned Flags = IsArray ? 1 : 0;
  Value *Lod = Zero, *Bias = Zero;
  std::array<Value *, 4> Derivatives = {Zero, Zero, Zero, Zero};
  switch (Opcode) {
  case 174:
    Flags |= 4;
    break;
  case 175:
    Flags |= 4;
    Bias = Operand(8);
    break;
  case 176:
    Flags |= 2;
    Lod = Operand(8);
    break;
  case 177:
    Derivatives = {Operand(8), Operand(11), Operand(9), Operand(12)};
    break;
  }
  Value *Slice = IsArray ? Operand(6) : Zero;
  SmallVector<Value *, 13> Args = {Feedback,
                                   Texture,
                                   Sampler,
                                   Operand(4),
                                   Operand(5),
                                   Slice,
                                   Builder.getInt32(Flags),
                                   Lod,
                                   Bias};
  Args.append(Derivatives.begin(), Derivatives.end());
  SmallVector<Type *, 13> Types;
  for (Value *Arg : Args)
    Types.push_back(Arg->getType());
  std::string Name = "feme.dx.resource.writefeedback.";
  raw_string_ostream(Name) << *Feedback->getType() << "."
                           << *Texture->getType();
  FunctionCallee WriteFn = CI.getModule()->getOrInsertFunction(
      Name, FunctionType::get(Builder.getVoidTy(), Types, false));
  Builder.CreateCall(WriteFn, Args);
  CI.eraseFromParent();
  return true;
}

/// Raises a `dx.op.texture2DMSGetSamplePosition` (opcode 75) call: the
/// standard Direct3D position of sample \p S for the resource's sample count,
/// read through `getdimensions.samples`, or (0, 0) for an index past the
/// count, a count without a standard pattern, or a center-pattern resource
/// (`feme.dx.resource.samplepattern`, lowered by ResourceLowering).
bool raiseTexture2DMSGetSamplePosition(CallInst &CI) {
  if (CI.arg_size() != 3) // opcode, Handle, SampleIndex
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *MSTy =
      Handle ? dyn_cast<dxil::MSTextureExtType>(Handle->getType()) : nullptr;
  if (!MSTy || (MSTy->getDimension() != dxil::ResourceKind::Texture2DMS &&
                MSTy->getDimension() != dxil::ResourceKind::Texture2DMSArray))
    return false;
  SmallVector<ExtractValueInst *, 2> Extracts;
  for (User *U : CI.users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] > 1 ||
        !EV->getType()->isFloatTy())
      return false;
    Extracts.push_back(EV);
  }
  // The standard patterns for 1, 2, 4, 8 and 16 samples, in 1/16 pixels;
  // count N's pattern starts at entry N - 1.
  static constexpr std::array<std::array<int8_t, 2>, 31> Standard = {
      {{0, 0},  {4, 4},  {-4, -4}, {-2, -6}, {6, -2},  {-6, 2},  {2, 6},
       {1, -3}, {-1, 3}, {5, 1},   {-3, -5}, {-5, 5},  {-7, -1}, {3, 7},
       {7, -7}, {1, 1},  {-1, -3}, {-3, 2},  {4, -1},  {-5, -2}, {2, 5},
       {5, 3},  {3, -5}, {-2, 6},  {0, -7},  {-4, -6}, {-6, 4},  {-8, 0},
       {7, -4}, {6, 7},  {-7, -8}}};
  IRBuilder<> Builder(&CI);
  bool IsArray = MSTy->getDimension() == dxil::ResourceKind::Texture2DMSArray;
  Function *SamplesFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(),
      IsArray ? Intrinsic::dx_resource_getdimensions_samples_xyz
              : Intrinsic::dx_resource_getdimensions_samples_xy,
      {Handle->getType()});
  Value *Count =
      Builder.CreateExtractElement(Builder.CreateCall(SamplesFn, {Handle}),
                                   Builder.getInt32(IsArray ? 3 : 2));
  Value *Sample = CI.getArgOperand(2);
  Value *Base = Builder.CreateSub(Count, Builder.getInt32(1));
  Value *PowerOfTwo =
      Builder.CreateICmpEQ(Builder.CreateAnd(Count, Base), Builder.getInt32(0));
  std::string PatternName = "feme.dx.resource.samplepattern.";
  raw_string_ostream(PatternName) << *Handle->getType();
  FunctionCallee PatternFn = CI.getModule()->getOrInsertFunction(
      PatternName, Builder.getInt32Ty(), Handle->getType());
  Value *Standardized = Builder.CreateICmpEQ(
      Builder.CreateCall(PatternFn, {Handle}), Builder.getInt32(0));
  Value *Valid = Builder.CreateAnd(
      Builder.CreateAnd(Builder.CreateAnd(PowerOfTwo, Standardized),
                        Builder.CreateICmpULE(Count, Builder.getInt32(16))),
      Builder.CreateICmpULT(Sample, Count));
  Value *Index = Builder.CreateSelect(Valid, Builder.CreateAdd(Base, Sample),
                                      Builder.getInt32(0));
  for (ExtractValueInst *EV : Extracts) {
    unsigned Axis = EV->getIndices()[0];
    SmallVector<Constant *, 32> Values;
    for (const auto &Offset : Standard)
      Values.push_back(
          ConstantFP::get(Builder.getFloatTy(), Offset[Axis] / 16.0));
    Values.push_back(ConstantFP::get(Builder.getFloatTy(), 0.0)); // padding
    Value *Table = ConstantVector::get(Values);
    Value *Position =
        Builder.CreateSelect(Valid, Builder.CreateExtractElement(Table, Index),
                             ConstantFP::get(Builder.getFloatTy(), 0.0));
    EV->replaceAllUsesWith(Position);
    EV->eraseFromParent();
  }
  CI.eraseFromParent();
  return true;
}

/// Raises a `dx.op.cbufferLoadLegacy` (opcode 59) call on an already-raised///
/// constant-buffer handle into the `llvm.dx.resource.load.cbufferrow.*`
/// overload `getCBufferRowIntrinsic` selects for its return shape: the
/// 32-bit-per-component row (`.f32`/`.i32`, `cbufferrow.4`), the 16-bit one
/// HLSL's `half`/16-bit-int cbuffer members produce with
/// `-enable-16bit-types` (`.f16`/`.i16`, `cbufferrow.8`), or the 64-bit one
/// `double`/64-bit-int members produce (`.f64`/`.i64`, `cbufferrow.2`).
bool raiseCBufferLoadLegacy(CallInst &CI) {
  if (CI.arg_size() != 3)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  if (!HandleTy || HandleTy->getName() != "dx.CBuffer")
    return false;

  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!RetTy)
    return false;
  Intrinsic::ID LoadID = getCBufferRowIntrinsic(*RetTy);
  if (LoadID == Intrinsic::not_intrinsic)
    return false;
  Type *ElemTy = RetTy->getElementType(0);
  unsigned NumFields = RetTy->getNumElements();

  // `CI`'s result type (DXIL's named `%dx.types.CBufRet.*`) and the
  // intrinsic's (a literal struct) are layout- but never `llvm::Type`-
  // identical (see `raiseAggregateCall`'s comment for the same point about
  // `WaveActiveBallot` et al.), so each `extractvalue` of `CI` is rewritten
  // individually to read the new call instead of RAUWing the aggregate
  // value itself.
  SmallVector<ExtractValueInst *, 8> Extracts;
  for (User *U : CI.users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] >= NumFields)
      return false;
    Extracts.push_back(EV);
  }

  IRBuilder<> Builder(&CI);
  SmallVector<Type *, 9> Overloads(NumFields, ElemTy);
  Overloads.push_back(HandleTy);
  Function *LoadFn =
      Intrinsic::getOrInsertDeclaration(CI.getModule(), LoadID, Overloads);
  Value *Loaded = Builder.CreateCall(LoadFn, {Handle, CI.getArgOperand(2)});

  for (ExtractValueInst *EV : Extracts) {
    Builder.SetInsertPoint(EV);
    Value *Field = Builder.CreateExtractValue(Loaded, EV->getIndices()[0]);
    EV->replaceAllUsesWith(Field);
    EV->eraseFromParent();
  }
  CI.eraseFromParent();
  return true;
}

/// Normalizes an unused raw-buffer coordinate from DXIL's undef to the
/// poison required by LLVM's intrinsic. Structured-buffer coordinates stay
/// unchanged.
Value *normalizeRawBufferCoordinate(TargetExtType *HandleTy, Value *Coord) {
  if (!cast<dxil::RawBufferExtType>(HandleTy)->isStructured() &&
      isa<UndefValue>(Coord))
    return PoisonValue::get(Coord->getType());
  return Coord;
}

/// The raw-buffer coordinates of the element \p Bytes past (\p Coord0,
/// \p Coord1): a raw buffer's byte offset is `Coord0`, a structured
/// buffer's in-element byte offset is `Coord1`.
std::pair<Value *, Value *>
offsetRawBufferCoordinates(IRBuilder<> &Builder, TargetExtType *HandleTy,
                           Value *Coord0, Value *Coord1, unsigned Bytes) {
  if (cast<dxil::RawBufferExtType>(HandleTy)->isStructured())
    return {Coord0, Builder.CreateAdd(Coord1, Builder.getInt32(Bytes))};
  return {Builder.CreateAdd(Coord0, Builder.getInt32(Bytes)),
          PoisonValue::get(Coord1->getType())};
}

/// Raises a `dx.op.rawBufferStore` (opcode 140), or a legacy
/// `dx.op.bufferStore` (opcode 69), on an already-raised raw/structured
/// buffer handle into `llvm.dx.resource.store.rawbuffer`.
/// `RawBufferStore`'s `Coord0`/`Coord1` operands carry whichever of "byte
/// offset" (a `ByteAddressBuffer`) or "element index, byte offset within
/// element" (a `StructuredBuffer`) the handle's resource kind means -- both
/// forward straight through to the raised intrinsic's own `Coord0`/`Coord1`
/// operands, except that an unused raw-buffer coordinate becomes poison.
/// Contiguous low-order masks select one through four components. Packed
/// i32/FP32 stores use the existing vector raw/structured CPU helpers;
/// scalar stores retain their existing type support. Sparse/dynamic masks
/// and packed stores of other component types remain unraised.
bool raiseRawBufferStore(CallInst &CI, bool Legacy) {
  if (CI.arg_size() != (Legacy ? 9 : 10))
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  if (!HandleTy || HandleTy->getName() != "dx.RawBuffer")
    return false;

  std::optional<uint64_t> Mask = getConstInt(CI.getArgOperand(8));
  if (!Mask || *Mask > 15)
    return false;
  unsigned Width = getContiguousMaskWidth(*Mask);
  if (Width == 0)
    return false;

  Type *ElemTy = CI.getArgOperand(4)->getType();
  unsigned ElemBits = ElemTy->getScalarSizeInBits();
  bool SplitWide = false;
  if (Width > 1 && !ElemTy->isIntegerTy(32) && !ElemTy->isFloatTy()) {
    if (ElemBits == 64 && Width > 2)
      SplitWide = true;
    else if (ElemBits != 16 && ElemBits != 64)
      return false;
  }
  SmallVector<Value *, 4> Components;
  for (unsigned I = 0; I != Width; ++I) {
    Value *Component = CI.getArgOperand(4 + I);
    if (Component->getType() != ElemTy)
      return false;
    Components.push_back(Component);
  }

  Value *Coord0 = CI.getArgOperand(2);
  Value *Coord1 = normalizeRawBufferCoordinate(HandleTy, CI.getArgOperand(3));

  IRBuilder<> Builder(&CI);
  if (SplitWide) {
    Function *StoreFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_store_rawbuffer,
        {HandleTy, ElemTy});
    for (unsigned I = 0; I != Width; ++I) {
      auto [C0, C1] =
          offsetRawBufferCoordinates(Builder, HandleTy, CI.getArgOperand(2),
                                     CI.getArgOperand(3), I * (ElemBits / 8));
      Builder.CreateCall(StoreFn, {Handle, C0, C1, Components[I]});
    }
    CI.eraseFromParent();
    return true;
  }
  Value *Stored = packTextureVector(Builder, Components);
  Function *StoreFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_store_rawbuffer,
      {HandleTy, Stored->getType()});
  Builder.CreateCall(StoreFn, {Handle, Coord0, Coord1, Stored});
  CI.eraseFromParent();
  return true;
}

/// Maps a DXIL `AtomicBinOpCode` (the `dx.op.atomicBinOp` call's own
/// `Coord1`-preceding operand) to the `llvm::AtomicRMWInst::BinOp` an
/// `atomicrmw` on a raised `llvm.dx.resource.getpointer` result would use --
/// the exact inverse of `getAtomicBinOpCode` in
/// `llvm/lib/Target/DirectX/DXILResourceAccess.cpp`. `Sub` has no DXIL
/// opcode of its own (an `InterlockedAdd` with a negated operand is used
/// instead, so `AtomicBinOpCode::Add` is the only addition-family opcode
/// ever emitted), hence its absence here mirrors that file's own mapping.
std::optional<AtomicRMWInst::BinOp> getAtomicRMWOp(uint64_t BinOpCode) {
  switch (static_cast<llvm::dxil::AtomicBinOpCode>(BinOpCode)) {
  case llvm::dxil::AtomicBinOpCode::Add:
    return AtomicRMWInst::Add;
  case llvm::dxil::AtomicBinOpCode::And:
    return AtomicRMWInst::And;
  case llvm::dxil::AtomicBinOpCode::Or:
    return AtomicRMWInst::Or;
  case llvm::dxil::AtomicBinOpCode::Xor:
    return AtomicRMWInst::Xor;
  case llvm::dxil::AtomicBinOpCode::IMin:
    return AtomicRMWInst::Min;
  case llvm::dxil::AtomicBinOpCode::IMax:
    return AtomicRMWInst::Max;
  case llvm::dxil::AtomicBinOpCode::UMin:
    return AtomicRMWInst::UMin;
  case llvm::dxil::AtomicBinOpCode::UMax:
    return AtomicRMWInst::UMax;
  case llvm::dxil::AtomicBinOpCode::Exchange:
    return AtomicRMWInst::Xchg;
  }
  return std::nullopt;
}

bool raiseBufferUpdateCounter(CallInst &CI) {
  if (CI.arg_size() != 3 || !CI.getType()->isIntegerTy(32))
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<dxil::RawBufferExtType>(Handle->getType()) : nullptr;
  auto *Delta = dyn_cast<ConstantInt>(CI.getArgOperand(2));
  if (!HandleTy || !HandleTy->isWriteable() || !Delta ||
      !Delta->getType()->isIntegerTy(8) ||
      (!Delta->isOne() && !Delta->isMinusOne()))
    return false;
  IRBuilder<> Builder(&CI);
  Value *Result = Builder.CreateIntrinsic(Builder.getInt32Ty(),
                                          Intrinsic::dx_resource_updatecounter,
                                          {Handle, Delta});
  CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
  return true;
}

/// Recover a buffer pointer with its optional intra-element byte offset, or a
/// scalar uncompressed texture pointer with integer coordinates. Other image
/// shapes remain unraised until their atomic lowering is supported.
Value *getAtomicResourcePointer(IRBuilder<> &Builder, Value *Handle,
                                Value *Coord0, Value *Coord1, Value *Coord2) {
  auto *Ty = Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  if (!Ty)
    return nullptr;
  if (auto *Texture = dyn_cast<dxil::TextureExtType>(Ty)) {
    if (Texture->getNumTypeParameters() != 1 ||
        Texture->getNumIntParameters() != 4 || !Texture->isWriteable() ||
        !(Texture->getResourceType()->isIntegerTy(32) ||
          Texture->getResourceType()->isFloatTy()))
      return nullptr;
    auto Dimension = Texture->getDimension();
    unsigned Width = getTextureCoordComponents(Dimension);
    if (!Width || Dimension == dxil::ResourceKind::TextureCube ||
        Dimension == dxil::ResourceKind::TextureCubeArray)
      return nullptr;
    SmallVector<Value *, 3> Coords{Coord0, Coord1, Coord2};
    Coords.resize(Width);
    for (Value *Coord : Coords)
      if (!Coord->getType()->isIntegerTy(32) || isa<UndefValue>(Coord))
        return nullptr;
    Value *Coord = Width == 1 ? Coord0 : packTextureVector(Builder, Coords);
    return Builder.CreateIntrinsic(PointerType::get(Builder.getContext(), 0),
                                   Intrinsic::dx_resource_getpointer,
                                   {Handle, Coord});
  }
  if (Ty->getName() != "dx.RawBuffer" && Ty->getName() != "dx.TypedBuffer")
    return nullptr;
  Value *Ptr = Builder.CreateIntrinsic(
      PointerType::get(Builder.getContext(), 0),
      Intrinsic::dx_resource_getpointer, {Handle, Coord0});
  if (!isa<UndefValue>(Coord1))
    Ptr = Builder.CreateGEP(Builder.getInt8Ty(), Ptr, Coord1);
  return Ptr;
}

bool raiseAtomicBinOp(CallInst &CI) {
  if (CI.arg_size() != 7)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));

  std::optional<uint64_t> RawBinOpCode = getConstInt(CI.getArgOperand(2));
  std::optional<AtomicRMWInst::BinOp> RMWOp =
      RawBinOpCode ? getAtomicRMWOp(*RawBinOpCode) : std::nullopt;
  if (!RMWOp)
    return false;

  Value *Coord0 = CI.getArgOperand(3);
  Value *Coord1 = CI.getArgOperand(4);
  Value *NewValue = CI.getArgOperand(6);
  if (NewValue->getType() != CI.getType())
    return false;

  IRBuilder<> Builder(&CI);
  Value *Ptr = getAtomicResourcePointer(Builder, Handle, Coord0, Coord1,
                                        CI.getArgOperand(5));
  if (!Ptr)
    return false;

  AtomicRMWInst *RMW = Builder.CreateAtomicRMW(
      *RMWOp, Ptr, NewValue, MaybeAlign(),
      AtomicOrdering::Monotonic, SyncScope::System);
  CI.replaceAllUsesWith(RMW);
  CI.eraseFromParent();
  return true;
}

/// DXIL compare-exchange returns only the original value, unlike LLVM's
/// {original, success} result. Extracting field zero preserves the DXIL
/// contract and the downstream buffer/image atomic admission shape.
bool raiseAtomicCompareExchange(CallInst &CI) {
  if (CI.arg_size() != 7)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));

  Value *Coord0 = CI.getArgOperand(2);
  Value *Coord1 = CI.getArgOperand(3);
  Value *Compare = CI.getArgOperand(5);
  Value *NewValue = CI.getArgOperand(6);
  if (NewValue->getType() != CI.getType() ||
      Compare->getType() != CI.getType())
    return false;

  IRBuilder<> Builder(&CI);
  Value *Ptr = getAtomicResourcePointer(Builder, Handle, Coord0, Coord1,
                                        CI.getArgOperand(4));
  if (!Ptr)
    return false;

  AtomicCmpXchgInst *CmpXchg = Builder.CreateAtomicCmpXchg(
      Ptr, Compare, NewValue, MaybeAlign(), AtomicOrdering::Monotonic,
      AtomicOrdering::Monotonic, SyncScope::System);
  Value *Original = Builder.CreateExtractValue(CmpXchg, 0);
  CI.replaceAllUsesWith(Original);
  CI.eraseFromParent();
  return true;
}

/// Raises a `dx.op.rawBufferLoad` (opcode 139), or a legacy
/// `dx.op.bufferLoad` (opcode 68), on an already-raised raw/structured
/// buffer handle into `llvm.dx.resource.load.rawbuffer`,
/// mirroring `raiseTypedBufferLoad`. Modern contiguous masks determine the
/// width; legacy calls infer it from component extracts. Sparse legacy loads
/// use individually bounded scalar accesses, rather than widening a load to
/// include unused components.
/// Packed i32/FP32 loads retain one vector access through the existing CPU
/// helpers. Status/aggregate uses and unsupported masks/types remain unraised.
bool raiseRawBufferLoad(CallInst &CI, bool Legacy) {
  if (CI.arg_size() != (Legacy ? 4 : 6))
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  if (!HandleTy || HandleTy->getName() != "dx.RawBuffer")
    return false;

  auto Extracts = getResRetExtracts(CI, 4);
  bool StatusOnly = Extracts && Extracts->empty() && hasResRetStatusMarker(CI);
  if (!Extracts || (Extracts->empty() && !StatusOnly))
    return false;

  unsigned Width;
  bool SparseLegacy = false;
  if (Legacy) {
    unsigned Seen = 0;
    for (ExtractValueInst *EV : *Extracts)
      Seen |= 1u << EV->getIndices()[0];
    if (StatusOnly)
      Seen = 1;
    Width = getContiguousMaskWidth(Seen);
    if (!Width) {
      Width = llvm::bit_width(Seen);
      // A constant structured offset must not wrap past the last component.
      auto Offset = getConstInt(CI.getArgOperand(3));
      if (cast<dxil::RawBufferExtType>(HandleTy)->isStructured() && Offset &&
          *Offset > std::numeric_limits<uint32_t>::max() - 4 * (Width - 1))
        return false;
      SparseLegacy = true;
    }
  } else {
    std::optional<uint64_t> Mask = getConstInt(CI.getArgOperand(4));
    if (!Mask || *Mask > 15)
      return false;
    Width = getContiguousMaskWidth(*Mask);
    for (ExtractValueInst *EV : *Extracts)
      if (EV->getIndices()[0] >= Width)
        return false;
  }
  if (Width == 0)
    return false;

  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!RetTy || RetTy->getNumElements() < Width)
    return false;
  Type *ElemTy = RetTy->getElementType(0);
  // 16-bit elements load as one vector of up to four; 64-bit elements load
  // as one vector of up to two, or split into per-element loads beyond that.
  unsigned ElemBits = ElemTy->getScalarSizeInBits();
  bool SplitWide = false;
  if (Width > 1 && !ElemTy->isIntegerTy(32) && !ElemTy->isFloatTy()) {
    if (ElemBits == 64 && Width > 2)
      SplitWide = true;
    else if (ElemBits != 16 && ElemBits != 64)
      return false;
  }
  for (unsigned I = 1; I != Width; ++I)
    if (RetTy->getElementType(I) != ElemTy)
      return false;
  Type *LoadedTy = Width == 1 ? ElemTy : FixedVectorType::get(ElemTy, Width);

  IRBuilder<> Builder(&CI);
  if (SplitWide) {
    Function *LoadFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_load_rawbuffer,
        {ElemTy, HandleTy});
    Value *Data = PoisonValue::get(LoadedTy);
    for (unsigned I = 0; I != Width; ++I) {
      auto [Coord0, Coord1] =
          offsetRawBufferCoordinates(Builder, HandleTy, CI.getArgOperand(2),
                                     CI.getArgOperand(3), I * (ElemBits / 8));
      Value *Loaded = Builder.CreateCall(LoadFn, {Handle, Coord0, Coord1});
      Data = Builder.CreateInsertElement(
          Data, Builder.CreateExtractValue(Loaded, 0), Builder.getInt32(I));
    }
    if (!replaceResRetExtracts(CI, Width, Data, Builder))
      llvm_unreachable("raw load result uses were validated before mutation");
    CI.eraseFromParent();
    return true;
  }
  if (SparseLegacy) {
    Function *LoadFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_load_rawbuffer,
        {ElemTy, HandleTy});
    std::array<Value *, 4> Components{};
    for (ExtractValueInst *EV : *Extracts) {
      unsigned Component = EV->getIndices()[0];
      if (!Components[Component]) {
        // Saturate so a wrapping component address stays out of bounds.
        bool Structured =
            cast<dxil::RawBufferExtType>(HandleTy)->isStructured();
        Value *Coord0 = CI.getArgOperand(2);
        Value *Coord1 =
            normalizeRawBufferCoordinate(HandleTy, CI.getArgOperand(3));
        Value *&Offset = Structured ? Coord1 : Coord0;
        if (Component) {
          if (auto *C = dyn_cast<ConstantInt>(Offset))
            Offset = ConstantInt::get(
                C->getType(), C->getValue().uadd_sat(APInt(32, 4 * Component)));
          else
            Offset = Builder.CreateBinaryIntrinsic(
                Intrinsic::uadd_sat, Offset, Builder.getInt32(4 * Component));
        }
        Value *Loaded = Builder.CreateCall(LoadFn, {Handle, Coord0, Coord1});
        Components[Component] = Builder.CreateExtractValue(Loaded, 0);
      }
    }
    // Stock reports the residency of the access's first address.
    Value *StatusSource = nullptr;
    if (hasResRetStatusMarker(CI)) {
      Value *Loaded = Builder.CreateCall(
          LoadFn,
          {Handle, CI.getArgOperand(2),
           normalizeRawBufferCoordinate(HandleTy, CI.getArgOperand(3))});
      StatusSource = Builder.CreateExtractValue(Loaded, 0);
    }
    for (ExtractValueInst *EV : *Extracts) {
      EV->replaceAllUsesWith(Components[EV->getIndices()[0]]);
      EV->eraseFromParent();
    }
    if (StatusSource)
      replaceResRetStatus(CI, StatusSource);
    CI.eraseFromParent();
    return true;
  }
  Function *LoadFn = Intrinsic::getOrInsertDeclaration(
      CI.getModule(), Intrinsic::dx_resource_load_rawbuffer,
      {LoadedTy, HandleTy});
  Value *Loaded = Builder.CreateCall(
      LoadFn, {Handle, CI.getArgOperand(2),
               normalizeRawBufferCoordinate(HandleTy, CI.getArgOperand(3))});
  Value *Data = Builder.CreateExtractValue(Loaded, 0);
  if (!replaceResRetExtracts(CI, Width, Data, Builder))
    llvm_unreachable("raw load result uses were validated before mutation");
  CI.eraseFromParent();
  return true;
}

/// The status a raised access reports without residency tracking; any
/// nonzero value is fully mapped.
constexpr uint32_t FullyMappedStatus = 1;

/// Raises tiled-resource residency feedback: every read of a `ResRet`
/// status field becomes a constant fully-mapped status and
/// `CheckAccessFullyMapped` (71) becomes a nonzero test of its status. Raised
/// accesses always read storage that is present -- unmapped tiles read as zero
/// -- so the status reports every access as fully mapped (see "W4 tiled
/// resources" in feme/docs/WARPRoadmap.md).
///
/// With \p ResidencyStatus, a status read instead becomes a
/// `feme.dx.resret.status` marker on the `ResRet` call, which the access's
/// raiser rewrites into a `feme.residency.status` marker on its result.
bool raiseResidencyFeedback(Module &M, bool ResidencyStatus) {
  bool Changed = false;
  for (Function &F : M.functions()) {
    if (!F.isDeclaration() || !F.getName().starts_with("dx.op."))
      continue;
    auto *RetTy = dyn_cast<StructType>(F.getReturnType());
    bool IsResRet = RetTy && RetTy->hasName() &&
                    RetTy->getName().starts_with("dx.types.ResRet") &&
                    RetTy->getNumElements() == 5 &&
                    RetTy->getElementType(4)->isIntegerTy(32);
    for (User *U : llvm::make_early_inc_range(F.users())) {
      auto *CI = dyn_cast<CallInst>(U);
      if (!CI || CI->getCalledFunction() != &F || CI->arg_size() == 0)
        continue;
      if (getConstInt(CI->getArgOperand(0)) == 71 && CI->arg_size() == 2 &&
          CI->getType()->isIntegerTy(1) &&
          CI->getArgOperand(1)->getType()->isIntegerTy(32)) {
        IRBuilder<> Builder(CI);
        CI->replaceAllUsesWith(Builder.CreateICmpNE(
            CI->getArgOperand(1), Builder.getInt32(0), CI->getName()));
        CI->eraseFromParent();
        Changed = true;
        continue;
      }
      if (!IsResRet)
        continue;
      for (User *R : llvm::make_early_inc_range(CI->users())) {
        auto *EV = dyn_cast<ExtractValueInst>(R);
        if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] != 4)
          continue;
        if (ResidencyStatus) {
          IRBuilder<> Builder(EV);
          EV->replaceAllUsesWith(Builder.CreateCall(
              getStatusMarker(M, ResRetStatusMarker), {CI}, EV->getName()));
        } else {
          EV->replaceAllUsesWith(
              ConstantInt::get(EV->getType(), FullyMappedStatus));
        }
        EV->eraseFromParent();
        Changed = true;
      }
    }
  }
  return Changed;
}

/// The widest raw-buffer access the CPU helpers implement for a long-vector
/// element type: four 16- or 32-bit components, two 64-bit ones; zero for
/// element types raw buffers do not hold.
unsigned getRawVectorChunkWidth(Type *ElemTy) {
  if (ElemTy->isIntegerTy(16) || ElemTy->isHalfTy() ||
      ElemTy->isIntegerTy(32) || ElemTy->isFloatTy())
    return 4;
  if (ElemTy->isIntegerTy(64) || ElemTy->isDoubleTy())
    return 2;
  return 0;
}

/// Raises the SM 6.9 `RawBufferVectorLoad` (opcode 303), which returns a
/// `{<N x T>, i32 status}` `ResRet` for any N up to 1024, into consecutive
/// `llvm.dx.resource.load.rawbuffer` accesses of at most
/// `getRawVectorChunkWidth` components each. The status reads as fully
/// mapped, or with \p ResidencyStatus as the first chunk's residency.
bool raiseRawBufferVectorLoad(CallInst &CI, bool ResidencyStatus) {
  if (CI.arg_size() != 5)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  auto *RetTy = dyn_cast<StructType>(CI.getType());
  if (!HandleTy || HandleTy->getName() != "dx.RawBuffer" || !RetTy ||
      RetTy->getNumElements() != 2 ||
      !RetTy->getElementType(1)->isIntegerTy(32))
    return false;
  auto *VecTy = dyn_cast<FixedVectorType>(RetTy->getElementType(0));
  if (!VecTy)
    return false;
  Type *ElemTy = VecTy->getElementType();
  unsigned Chunk = getRawVectorChunkWidth(ElemTy);
  if (!Chunk)
    return false;
  for (User *U : CI.users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1)
      return false;
  }

  IRBuilder<> Builder(&CI);
  unsigned N = VecTy->getNumElements();
  unsigned ElemBytes = ElemTy->getScalarSizeInBits() / 8;
  Value *Data = PoisonValue::get(VecTy);
  Value *First = nullptr;
  for (unsigned Base = 0; Base < N; Base += Chunk) {
    unsigned Width = std::min(Chunk, N - Base);
    Type *LoadedTy = Width == 1 ? ElemTy : FixedVectorType::get(ElemTy, Width);
    auto [Coord0, Coord1] =
        Base == 0
            ? std::pair<Value *, Value *>(
                  CI.getArgOperand(2),
                  normalizeRawBufferCoordinate(HandleTy, CI.getArgOperand(3)))
            : offsetRawBufferCoordinates(Builder, HandleTy, CI.getArgOperand(2),
                                         CI.getArgOperand(3), Base * ElemBytes);
    Function *LoadFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_load_rawbuffer,
        {LoadedTy, HandleTy});
    Value *Loaded = Builder.CreateExtractValue(
        Builder.CreateCall(LoadFn, {Handle, Coord0, Coord1}), 0);
    if (!First)
      First = Loaded;
    for (unsigned I = 0; I != Width; ++I) {
      Value *Elem =
          Width == 1 ? Loaded : Builder.CreateExtractElement(Loaded, I);
      Data = Builder.CreateInsertElement(Data, Elem, Base + I);
    }
  }
  for (User *U : llvm::make_early_inc_range(CI.users())) {
    auto *EV = cast<ExtractValueInst>(U);
    Value *Replacement = Data;
    if (EV->getIndices()[0] == 1) {
      IRBuilder<> StatusBuilder(EV);
      Replacement =
          ResidencyStatus
              ? StatusBuilder.CreateCall(
                    getStatusMarker(*CI.getModule(), ResidencyStatusMarker),
                    {First})
              : static_cast<Value *>(StatusBuilder.getInt32(FullyMappedStatus));
    }
    EV->replaceAllUsesWith(Replacement);
    EV->eraseFromParent();
  }
  CI.eraseFromParent();
  return true;
}

/// Raises the SM 6.9 `RawBufferVectorStore` (opcode 304) into consecutive
/// `llvm.dx.resource.store.rawbuffer` accesses, chunked like
/// `raiseRawBufferVectorLoad`.
bool raiseRawBufferVectorStore(CallInst &CI) {
  if (CI.arg_size() != 6)
    return false;
  Value *Handle = lookThroughCastHandle(CI.getArgOperand(1));
  auto *HandleTy =
      Handle ? dyn_cast<TargetExtType>(Handle->getType()) : nullptr;
  Value *Stored = CI.getArgOperand(4);
  auto *VecTy = dyn_cast<FixedVectorType>(Stored->getType());
  if (!HandleTy || HandleTy->getName() != "dx.RawBuffer" || !VecTy)
    return false;
  Type *ElemTy = VecTy->getElementType();
  unsigned Chunk = getRawVectorChunkWidth(ElemTy);
  if (!Chunk)
    return false;

  IRBuilder<> Builder(&CI);
  unsigned N = VecTy->getNumElements();
  unsigned ElemBytes = ElemTy->getScalarSizeInBits() / 8;
  for (unsigned Base = 0; Base < N; Base += Chunk) {
    unsigned Width = std::min(Chunk, N - Base);
    Value *Part;
    if (Width == 1) {
      Part = Builder.CreateExtractElement(Stored, Base);
    } else {
      SmallVector<int, 4> Lanes;
      for (unsigned I = 0; I != Width; ++I)
        Lanes.push_back(Base + I);
      Part = Builder.CreateShuffleVector(Stored, Lanes);
    }
    auto [Coord0, Coord1] =
        Base == 0
            ? std::pair<Value *, Value *>(
                  CI.getArgOperand(2),
                  normalizeRawBufferCoordinate(HandleTy, CI.getArgOperand(3)))
            : offsetRawBufferCoordinates(Builder, HandleTy, CI.getArgOperand(2),
                                         CI.getArgOperand(3), Base * ElemBytes);
    Function *StoreFn = Intrinsic::getOrInsertDeclaration(
        CI.getModule(), Intrinsic::dx_resource_store_rawbuffer,
        {HandleTy, Part->getType()});
    Builder.CreateCall(StoreFn, {Handle, Coord0, Coord1, Part});
  }
  CI.eraseFromParent();
  return true;
}

/// Erases the llvm.dx.resource.casthandle bridges no raised consumer uses.
bool eraseDeadCastHandles(Module &M) {
  bool Changed = false;
  for (Function &F : llvm::make_early_inc_range(M.functions())) {
    if (F.getIntrinsicID() != Intrinsic::dx_resource_casthandle)
      continue;
    for (User *U : llvm::make_early_inc_range(F.users()))
      if (auto *CI = dyn_cast<CallInst>(U); CI && CI->use_empty()) {
        CI->eraseFromParent();
        Changed = true;
      }
    if (F.use_empty())
      F.eraseFromParent();
  }
  return Changed;
}

/// Runs the resource-op raising phases in dependency order over \p M: handle
/// creation first (so that the accesses below have a `target("dx.")` handle
/// to consume), then the buffer accesses that consume those handles, then
/// cleanup of the `llvm.dx.resource.casthandle` bridges left unused once
/// every consumer of a handle has been raised.
bool raiseResourceOps(Module &M, bool ResidencyStatus) {
  bool Changed = false;
  ResourceMetadata MD = ResourceMetadata::read(M);

  auto forEachDXOpCall = [&M](unsigned Opcode, auto Raise) {
    bool Changed = false;
    for (Function &F : llvm::make_early_inc_range(M.functions())) {
      if (!F.isDeclaration() || !F.getName().starts_with("dx.op."))
        continue;
      for (User *U : llvm::make_early_inc_range(F.users())) {
        auto *CI = dyn_cast<CallInst>(U);
        if (!CI || CI->getCalledFunction() != &F || CI->arg_size() == 0)
          continue;
        if (getConstInt(CI->getArgOperand(0)) != Opcode)
          continue;
        Changed |= Raise(*CI);
      }
    }
    return Changed;
  };

  Changed |= raiseResidencyFeedback(M, ResidencyStatus);
  Changed |= forEachDXOpCall(216, [](CallInst &CI) { // AnnotateHandle
    // A handle bridged from either CreateHandleFromBinding (register-bound)
    // or CreateHandleFromHeap (bindless); each raiser recognizes its own
    // handle operand's callee name and declines otherwise (see each
    // function's comment).
    if (raiseResourceHandleFromBinding(CI))
      return true;
    return raiseResourceHandleFromHeap(CI);
  });
  Changed |= forEachDXOpCall(57, [&MD](CallInst &CI) { // CreateHandle
    return raiseLegacyCreateHandle(CI, MD);
  });
  Changed |= forEachDXOpCall(160, [&MD](CallInst &CI) { // CreateHandleForLib
    return raiseLibCreateHandle(CI, MD);
  });
  Changed |= forEachDXOpCall(216, [](CallInst &CI) { // AnnotateHandle
    // SM 6.6+ libraries annotate CreateHandleForLib's handle, whose type the
    // library's resource metadata has already reconstructed.
    if (CI.arg_size() != 3 || !lookThroughCastHandle(CI.getArgOperand(1)))
      return false;
    CI.replaceAllUsesWith(CI.getArgOperand(1));
    CI.eraseFromParent();
    return true;
  });
  Changed |= forEachDXOpCall(69, [](CallInst &CI) { // BufferStore
    if (raiseTypedBufferStore(CI))
      return true;
    return raiseRawBufferStore(CI, /*Legacy=*/true);
  });
  Changed |= forEachDXOpCall(68, [](CallInst &CI) { // BufferLoad
    if (raiseTypedBufferLoad(CI))
      return true;
    return raiseRawBufferLoad(CI, /*Legacy=*/true);
  });
  Changed |= forEachDXOpCall(140, [](CallInst &CI) { // RawBufferStore
    return raiseRawBufferStore(CI, /*Legacy=*/false);
  });
  Changed |= forEachDXOpCall(139, [](CallInst &CI) { // RawBufferLoad
    return raiseRawBufferLoad(CI, /*Legacy=*/false);
  });
  Changed |= forEachDXOpCall(
      303, [ResidencyStatus](CallInst &CI) { // RawBufferVectorLoad
        return raiseRawBufferVectorLoad(CI, ResidencyStatus);
      });
  Changed |= forEachDXOpCall(304, [](CallInst &CI) { // RawBufferVectorStore
    return raiseRawBufferVectorStore(CI);
  });
  Changed |= forEachDXOpCall(59, [](CallInst &CI) { // CBufferLoadLegacy
    return raiseCBufferLoadLegacy(CI);
  });
  Changed |= forEachDXOpCall(60, [](CallInst &CI) { // Sample
    return raiseSample(CI);
  });
  Changed |= forEachDXOpCall(61, [](CallInst &CI) { // SampleBias
    return raiseSampleBiasOrGrad(CI, /*IsGrad=*/false);
  });
  Changed |= forEachDXOpCall(62, [](CallInst &CI) { // SampleLevel
    return raiseSampleLevel(CI);
  });
  Changed |= forEachDXOpCall(63, [](CallInst &CI) { // SampleGrad
    return raiseSampleBiasOrGrad(CI, /*IsGrad=*/true);
  });
  Changed |= forEachDXOpCall(64, [](CallInst &CI) { // SampleCmp
    return raiseSampleCmp(CI, /*IsLevelZero=*/false);
  });
  Changed |= forEachDXOpCall(65, [](CallInst &CI) { // SampleCmpLevelZero
    return raiseSampleCmp(CI, /*IsLevelZero=*/true);
  });
  Changed |= forEachDXOpCall(81, [](CallInst &CI) { // CalculateLOD
    return raiseCalculateLOD(CI);
  });
  Changed |= forEachDXOpCall(73, [](CallInst &CI) { // TextureGather
    return raiseTextureGather(CI, /*IsCmp=*/false);
  });
  Changed |= forEachDXOpCall(74, [](CallInst &CI) { // TextureGatherCmp
    return raiseTextureGather(CI, /*IsCmp=*/true);
  });
  Changed |= forEachDXOpCall(223, [](CallInst &CI) { // TextureGatherRaw
    return raiseTextureGather(CI, /*IsCmp=*/false, /*IsRaw=*/true);
  });
  Changed |= forEachDXOpCall(224, [](CallInst &CI) { // SampleCmpLevel
    return raiseSampleCmp(CI, /*IsLevelZero=*/false, /*IsLevel=*/true);
  });
  Changed |= forEachDXOpCall(254, [](CallInst &CI) { // SampleCmpGrad
    return raiseSampleCmpBiasOrGrad(CI, /*IsGrad=*/true);
  });
  Changed |= forEachDXOpCall(255, [](CallInst &CI) { // SampleCmpBias
    return raiseSampleCmpBiasOrGrad(CI, /*IsGrad=*/false);
  });
  Changed |= forEachDXOpCall(66, [](CallInst &CI) { // TextureLoad
    return raiseTextureLoad(CI);
  });
  Changed |= forEachDXOpCall(67, [](CallInst &CI) { // TextureStore
    return raiseTextureStore(CI);
  });
  Changed |= forEachDXOpCall(225, [](CallInst &CI) { // TextureStoreSample
    return raiseTextureStoreSample(CI);
  });
  Changed |= forEachDXOpCall(72, [](CallInst &CI) { // GetDimensions
    return raiseGetDimensions(CI);
  });
  Changed |=
      forEachDXOpCall(75, [](CallInst &CI) { // Texture2DMSGetSamplePosition
        return raiseTexture2DMSGetSamplePosition(CI);
      });
  Changed |= forEachDXOpCall(70, [](CallInst &CI) { // BufferUpdateCounter
    return raiseBufferUpdateCounter(CI);
  });
  Changed |= forEachDXOpCall(78, [](CallInst &CI) { // AtomicBinOp
    return raiseAtomicBinOp(CI);
  });
  Changed |= forEachDXOpCall(79, [](CallInst &CI) { // AtomicCompareExchange
    return raiseAtomicCompareExchange(CI);
  });
  for (unsigned Opcode = 174; Opcode <= 177; ++Opcode) // WriteSamplerFeedback*
    Changed |= forEachDXOpCall(Opcode, [Opcode](CallInst &CI) {
      return raiseWriteSamplerFeedback(CI, Opcode);
    });

  // A status read of an access no raiser handled reports fully mapped.
  if (Function *Marker = M.getFunction(ResRetStatusMarker)) {
    for (User *U : llvm::make_early_inc_range(Marker->users())) {
      auto *CI = cast<CallInst>(U);
      CI->replaceAllUsesWith(ConstantInt::getAllOnesValue(CI->getType()));
      CI->eraseFromParent();
    }
    Marker->eraseFromParent();
    Changed = true;
  }

  Changed |= eraseDeadCastHandles(M);
  return Changed;
}

/// `WaveMultiPrefixOp`'s `WaveMultiPrefixOpKind` operand values.
constexpr uint64_t MultiPrefixKind_Sum = 0;
constexpr uint64_t MultiPrefixKind_And = 1;
constexpr uint64_t MultiPrefixKind_Or = 2;
constexpr uint64_t MultiPrefixKind_Xor = 3;
constexpr uint64_t MultiPrefixKind_Product = 4;

/// Raises the SM 6.5 `WaveMatch` (165), `WaveMultiPrefixOp` (166) and
/// `WaveMultiPrefixBitCount` (167) ops. None has a direct LLVM intrinsic,
/// so each becomes a wave-uniform loop over the wave's lanes built from
/// `dx.wave.readlane`, `dx.wave.getlaneindex`, `dx.wave.get.lane.count` and
/// an active-lane `dx.wave.ballot`:
///
/// - Match: bit `j` of the result is set for each active lane `j` whose
///   value is bitwise equal to this lane's.
/// - MultiPrefixOp: folds the op over the active lanes `j < self` whose bit
///   is set in the partition mask (an exclusive scan within the partition).
/// - MultiPrefixBitCount: counts the same lanes whose operand is true.
bool raiseWaveMultiCall(CallInst &CI, uint64_t Opcode) {
  unsigned ExpectedArgs = Opcode == 165 ? 2 : Opcode == 166 ? 8 : 6;
  if (CI.arg_size() != ExpectedArgs)
    return false;
  // Signedness (operand 7) does not affect a two's-complement sum or product.
  uint64_t Kind = 0;
  if (Opcode == 166) {
    auto *KindConst = dyn_cast<ConstantInt>(CI.getArgOperand(6));
    auto *SignConst = dyn_cast<ConstantInt>(CI.getArgOperand(7));
    if (!KindConst || !SignConst || KindConst->getZExtValue() > 4)
      return false;
    Kind = KindConst->getZExtValue();
  }
  SmallVector<ExtractValueInst *, 4> Extracts;
  if (Opcode == 165) {
    for (User *U : CI.users()) {
      auto *EV = dyn_cast<ExtractValueInst>(U);
      if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] >= 4)
        return false;
      Extracts.push_back(EV);
    }
  }

  Module &M = *CI.getModule();
  LLVMContext &Ctx = CI.getContext();
  Type *I32Ty = Type::getInt32Ty(Ctx);
  Value *Operand = CI.getArgOperand(1);
  Type *OpTy = Operand->getType();
  bool IsFloat = OpTy->isFloatingPointTy();
  if (!OpTy->isIntegerTy() && !IsFloat)
    return false;

  IRBuilder<> B(&CI);
  if (Opcode == 167)
    Operand = B.CreateZExt(Operand, I32Ty);
  Type *ValTy = Operand->getType();
  Value *Self = B.CreateCall(
      Intrinsic::getOrInsertDeclaration(&M, Intrinsic::dx_wave_getlaneindex));
  Value *Count = B.CreateCall(
      Intrinsic::getOrInsertDeclaration(&M, Intrinsic::dx_wave_get_lane_count));
  Value *Ballot = B.CreateCall(
      Intrinsic::getOrInsertDeclaration(&M, Intrinsic::dx_wave_ballot, {I32Ty}),
      {B.getTrue()});
  auto *WordVecTy = FixedVectorType::get(I32Ty, 4);
  Value *ActiveWords = PoisonValue::get(WordVecTy);
  Value *MaskWords = PoisonValue::get(WordVecTy);
  for (unsigned W = 0; W != 4; ++W) {
    ActiveWords = B.CreateInsertElement(
        ActiveWords, B.CreateExtractValue(Ballot, W), B.getInt32(W));
    if (Opcode != 165)
      MaskWords = B.CreateInsertElement(MaskWords, CI.getArgOperand(2 + W),
                                        B.getInt32(W));
  }
  Value *Identity = nullptr;
  if (Opcode == 166) {
    switch (Kind) {
    case MultiPrefixKind_Sum:
    case MultiPrefixKind_Or:
    case MultiPrefixKind_Xor:
      Identity = Constant::getNullValue(ValTy);
      break;
    case MultiPrefixKind_And:
      Identity = Constant::getAllOnesValue(ValTy);
      break;
    case MultiPrefixKind_Product:
      Identity =
          IsFloat ? ConstantFP::get(ValTy, 1.0) : ConstantInt::get(ValTy, 1);
      break;
    }
    if (IsFloat && Kind != MultiPrefixKind_Sum &&
        Kind != MultiPrefixKind_Product)
      return false;
  } else if (Opcode == 167) {
    Identity = B.getInt32(0);
  }

  BasicBlock *Pre = CI.getParent();
  BasicBlock *Exit = Pre->splitBasicBlock(CI.getIterator(), "wave.multi.exit");
  BasicBlock *Loop =
      BasicBlock::Create(Ctx, "wave.multi.loop", Pre->getParent(), Exit);
  Pre->getTerminator()->eraseFromParent();
  B.SetInsertPoint(Pre);
  B.CreateBr(Loop);

  B.SetInsertPoint(Loop);
  PHINode *J = B.CreatePHI(I32Ty, 2, "wave.lane");
  J->addIncoming(B.getInt32(0), Pre);
  SmallVector<PHINode *, 4> Acc;
  if (Opcode == 165) {
    for (unsigned W = 0; W != 4; ++W) {
      Acc.push_back(B.CreatePHI(I32Ty, 2));
      Acc.back()->addIncoming(B.getInt32(0), Pre);
    }
  } else {
    Acc.push_back(B.CreatePHI(ValTy, 2));
    Acc.back()->addIncoming(Identity, Pre);
  }
  Value *Other = B.CreateCall(Intrinsic::getOrInsertDeclaration(
                                  &M, Intrinsic::dx_wave_readlane, {ValTy}),
                              {Operand, J});
  Value *WordIdx = B.CreateLShr(J, B.getInt32(5));
  Value *Bit = B.CreateShl(B.getInt32(1), B.CreateAnd(J, B.getInt32(31)));
  Value *InSet = B.CreateICmpNE(
      B.CreateAnd(B.CreateExtractElement(ActiveWords, WordIdx), Bit),
      B.getInt32(0));
  SmallVector<Value *, 4> Next;
  if (Opcode == 165) {
    Value *Eq;
    if (IsFloat) {
      Type *IntTy = B.getIntNTy(ValTy->getPrimitiveSizeInBits());
      Eq = B.CreateICmpEQ(B.CreateBitCast(Other, IntTy),
                          B.CreateBitCast(Operand, IntTy));
    } else {
      Eq = B.CreateICmpEQ(Other, Operand);
    }
    Value *Hit = B.CreateAnd(InSet, Eq);
    for (unsigned W = 0; W != 4; ++W) {
      Value *Here = B.CreateAnd(Hit, B.CreateICmpEQ(WordIdx, B.getInt32(W)));
      Next.push_back(B.CreateSelect(Here, B.CreateOr(Acc[W], Bit), Acc[W]));
    }
  } else {
    Value *InMask = B.CreateICmpNE(
        B.CreateAnd(B.CreateExtractElement(MaskWords, WordIdx), Bit),
        B.getInt32(0));
    Value *Use =
        B.CreateAnd(B.CreateAnd(InSet, InMask), B.CreateICmpULT(J, Self));
    Value *Folded = nullptr;
    if (Opcode == 167) {
      Folded = B.CreateAdd(Acc[0], Other);
    } else {
      switch (Kind) {
      case MultiPrefixKind_Sum:
        Folded =
            IsFloat ? B.CreateFAdd(Acc[0], Other) : B.CreateAdd(Acc[0], Other);
        break;
      case MultiPrefixKind_Product:
        Folded =
            IsFloat ? B.CreateFMul(Acc[0], Other) : B.CreateMul(Acc[0], Other);
        break;
      case MultiPrefixKind_And:
        Folded = B.CreateAnd(Acc[0], Other);
        break;
      case MultiPrefixKind_Or:
        Folded = B.CreateOr(Acc[0], Other);
        break;
      case MultiPrefixKind_Xor:
        Folded = B.CreateXor(Acc[0], Other);
        break;
      }
    }
    Next.push_back(B.CreateSelect(Use, Folded, Acc[0]));
  }
  Value *JNext = B.CreateAdd(J, B.getInt32(1));
  J->addIncoming(JNext, Loop);
  for (unsigned I = 0; I != Acc.size(); ++I)
    Acc[I]->addIncoming(Next[I], Loop);
  B.CreateCondBr(B.CreateICmpULT(JNext, Count), Loop, Exit);

  if (Opcode == 165) {
    for (ExtractValueInst *EV : Extracts) {
      EV->replaceAllUsesWith(Next[EV->getIndices()[0]]);
      EV->eraseFromParent();
    }
  } else {
    CI.replaceAllUsesWith(Next[0]);
  }
  CI.eraseFromParent();
  return true;
}

//===----------------------------------------------------------------------===//
// Ray tracing (see "Ray tracing" in feme/docs/FeMeCPUDesign.md for the
// canonical `feme.ray.*` contract and the DXIL mapping table).
//===----------------------------------------------------------------------===//

using feme::cpu::RayQueryField;
using feme::cpu::RaySystemValue;

/// The i64 GPU address an acceleration-structure handle names: the raised
/// handle's single 8-byte element (see `getAccelerationStructureHandleType`).
Value *loadAccelerationStructureAddress(IRBuilder<> &B, Value *Handle) {
  Value *Raised = lookThroughCastHandle(Handle);
  auto *Ty = Raised ? dyn_cast<TargetExtType>(Raised->getType()) : nullptr;
  if (!Ty || Ty != getAccelerationStructureHandleType(B.getContext()))
    return nullptr;
  Function *LoadFn = Intrinsic::getOrInsertDeclaration(
      B.GetInsertBlock()->getModule(), Intrinsic::dx_resource_load_rawbuffer,
      {B.getInt64Ty(), Ty});
  Value *Loaded =
      B.CreateCall(LoadFn, {Raised, B.getInt32(0), B.getInt32(0)}, "ray.as");
  return B.CreateExtractValue(Loaded, 0);
}

/// The byte size of the local variable \p Ptr points at, or null when \p Ptr
/// is not a local variable. Payload and attribute types hold only 32- and
/// 64-bit scalars, which every FeMe data layout sizes alike.
Constant *getPointeeSize(Value *Ptr) {
  auto *Alloca = dyn_cast<AllocaInst>(Ptr->stripPointerCasts());
  if (!Alloca || Alloca->isArrayAllocation())
    return nullptr;
  const DataLayout &DL = Alloca->getModule()->getDataLayout();
  uint64_t Size = DL.getTypeAllocSize(Alloca->getAllocatedType());
  if (Size > UINT32_MAX)
    return nullptr;
  return ConstantInt::get(Type::getInt32Ty(Ptr->getContext()), Size);
}

FunctionCallee getRayFunction(Module &M, StringRef Name, Type *Ret,
                              ArrayRef<Type *> Params) {
  return M.getOrInsertFunction(Name, FunctionType::get(Ret, Params, false));
}

/// How a `RayQuery_State*` getter's DXIL operands select an element.
enum class RayGetterShape { Scalar, Vector, Matrix };

struct RaisableRayQueryGetter {
  unsigned Opcode;
  uint32_t Field;
  RayGetterShape Shape;
};

constexpr uint32_t candidate(RayQueryField F) {
  return static_cast<uint32_t>(F) |
         static_cast<uint32_t>(RayQueryField::Candidate);
}
constexpr uint32_t committed(RayQueryField F) {
  return static_cast<uint32_t>(F);
}

// clang-format off
static const RaisableRayQueryGetter RayQueryGetters[] = {
    {184, committed(RayQueryField::CommittedStatus), RayGetterShape::Scalar},
    {185, committed(RayQueryField::CandidateType), RayGetterShape::Scalar},
    {186, candidate(RayQueryField::ObjectToWorld), RayGetterShape::Matrix},
    {187, candidate(RayQueryField::WorldToObject), RayGetterShape::Matrix},
    {188, committed(RayQueryField::ObjectToWorld), RayGetterShape::Matrix},
    {189, committed(RayQueryField::WorldToObject), RayGetterShape::Matrix},
    {190, candidate(RayQueryField::NonOpaque), RayGetterShape::Scalar},
    {191, candidate(RayQueryField::FrontFace), RayGetterShape::Scalar},
    {192, committed(RayQueryField::FrontFace), RayGetterShape::Scalar},
    {193, candidate(RayQueryField::Barycentrics), RayGetterShape::Vector},
    {194, committed(RayQueryField::Barycentrics), RayGetterShape::Vector},
    {195, committed(RayQueryField::RayFlags), RayGetterShape::Scalar},
    {196, committed(RayQueryField::WorldRayOrigin), RayGetterShape::Vector},
    {197, committed(RayQueryField::WorldRayDirection), RayGetterShape::Vector},
    {198, committed(RayQueryField::RayTMin), RayGetterShape::Scalar},
    {199, candidate(RayQueryField::T), RayGetterShape::Scalar},
    {200, committed(RayQueryField::T), RayGetterShape::Scalar},
    {201, candidate(RayQueryField::InstanceIndex), RayGetterShape::Scalar},
    {202, candidate(RayQueryField::InstanceId), RayGetterShape::Scalar},
    {203, candidate(RayQueryField::GeometryIndex), RayGetterShape::Scalar},
    {204, candidate(RayQueryField::PrimitiveIndex), RayGetterShape::Scalar},
    {205, candidate(RayQueryField::ObjectRayOrigin), RayGetterShape::Vector},
    {206, candidate(RayQueryField::ObjectRayDirection), RayGetterShape::Vector},
    {207, committed(RayQueryField::InstanceIndex), RayGetterShape::Scalar},
    {208, committed(RayQueryField::InstanceId), RayGetterShape::Scalar},
    {209, committed(RayQueryField::GeometryIndex), RayGetterShape::Scalar},
    {210, committed(RayQueryField::PrimitiveIndex), RayGetterShape::Scalar},
    {211, committed(RayQueryField::ObjectRayOrigin), RayGetterShape::Vector},
    {212, committed(RayQueryField::ObjectRayDirection), RayGetterShape::Vector},
    {214, candidate(RayQueryField::SbtRecordOffset), RayGetterShape::Scalar},
    {215, committed(RayQueryField::SbtRecordOffset), RayGetterShape::Scalar},
};

struct RaisableRaySystemValue {
  unsigned Opcode;
  RaySystemValue Value;
  RayGetterShape Shape;
};

static const RaisableRaySystemValue RaySystemValues[] = {
    {141, RaySystemValue::InstanceId, RayGetterShape::Scalar},
    {142, RaySystemValue::InstanceIndex, RayGetterShape::Scalar},
    {143, RaySystemValue::HitKind, RayGetterShape::Scalar},
    {144, RaySystemValue::IncomingRayFlags, RayGetterShape::Scalar},
    {145, RaySystemValue::LaunchIndex, RayGetterShape::Vector},
    {146, RaySystemValue::LaunchSize, RayGetterShape::Vector},
    {147, RaySystemValue::WorldRayOrigin, RayGetterShape::Vector},
    {148, RaySystemValue::WorldRayDirection, RayGetterShape::Vector},
    {149, RaySystemValue::ObjectRayOrigin, RayGetterShape::Vector},
    {150, RaySystemValue::ObjectRayDirection, RayGetterShape::Vector},
    {151, RaySystemValue::ObjectToWorld, RayGetterShape::Matrix},
    {152, RaySystemValue::WorldToObject, RayGetterShape::Matrix},
    {153, RaySystemValue::RayTMin, RayGetterShape::Scalar},
    {154, RaySystemValue::RayTCurrent, RayGetterShape::Scalar},
    {161, RaySystemValue::PrimitiveIndex, RayGetterShape::Scalar},
    {213, RaySystemValue::GeometryIndex, RayGetterShape::Scalar},
};
// clang-format on

/// The constant element index of a getter's DXIL operands starting at
/// \p First: none for a scalar, a component for a vector, and (row, column)
/// of the 3x4 form for a matrix (DXC already transposes 4x3 accesses).
std::optional<uint32_t> getRayElementIndex(CallInst &CI, unsigned First,
                                           RayGetterShape Shape) {
  switch (Shape) {
  case RayGetterShape::Scalar:
    return CI.arg_size() == First ? std::optional<uint32_t>(0) : std::nullopt;
  case RayGetterShape::Vector: {
    if (CI.arg_size() != First + 1)
      return std::nullopt;
    std::optional<uint64_t> Component = getConstInt(CI.getArgOperand(First));
    if (!Component || *Component > 2)
      return std::nullopt;
    return static_cast<uint32_t>(*Component);
  }
  case RayGetterShape::Matrix: {
    if (CI.arg_size() != First + 2)
      return std::nullopt;
    std::optional<uint64_t> Row = getConstInt(CI.getArgOperand(First));
    std::optional<uint64_t> Column = getConstInt(CI.getArgOperand(First + 1));
    if (!Row || !Column || *Row > 2 || *Column > 3)
      return std::nullopt;
    return static_cast<uint32_t>(*Row * 4 + *Column);
  }
  }
  return std::nullopt;
}

/// Replaces \p CI with a call to the `.i32`/`.f32` getter \p Base taking
/// \p Args; DXIL's `i1` getters read the `i32` form and compare.
void replaceWithRayGetter(CallInst &CI, StringRef Base,
                          ArrayRef<Value *> Args) {
  IRBuilder<> B(&CI);
  Type *RetTy = CI.getType();
  bool IsFloat = RetTy->isFloatTy();
  Type *CallTy = IsFloat ? B.getFloatTy() : B.getInt32Ty();
  SmallVector<Type *, 3> Params;
  for (Value *V : Args)
    Params.push_back(V->getType());
  FunctionCallee Fn = getRayFunction(*CI.getModule(),
                                     (Base + (IsFloat ? ".f32" : ".i32")).str(),
                                     CallTy, Params);
  Value *Result = B.CreateCall(Fn, Args);
  if (RetTy->isIntegerTy(1))
    Result = B.CreateICmpNE(Result, B.getInt32(0));
  CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
}

bool raiseRayQueryGetter(CallInst &CI, const RaisableRayQueryGetter &Getter) {
  Type *RetTy = CI.getType();
  if (CI.arg_size() < 2 || !CI.getArgOperand(1)->getType()->isIntegerTy(32) ||
      !(RetTy->isFloatTy() || RetTy->isIntegerTy(32) || RetTy->isIntegerTy(1)))
    return false;
  std::optional<uint32_t> Index = getRayElementIndex(CI, 2, Getter.Shape);
  if (!Index)
    return false;
  IRBuilder<> B(&CI);
  replaceWithRayGetter(
      CI, "feme.ray.query.get",
      {CI.getArgOperand(1), B.getInt32(Getter.Field), B.getInt32(*Index)});
  return true;
}

bool raiseRaySystemValue(CallInst &CI, const RaisableRaySystemValue &Value) {
  Type *RetTy = CI.getType();
  if (!(RetTy->isFloatTy() || RetTy->isIntegerTy(32)))
    return false;
  std::optional<uint32_t> Index = getRayElementIndex(CI, 1, Value.Shape);
  if (!Index)
    return false;
  IRBuilder<> B(&CI);
  replaceWithRayGetter(
      CI, "feme.ray.sysval",
      {B.getInt32(static_cast<uint32_t>(Value.Value)), B.getInt32(*Index)});
  return true;
}

/// Whether \p M is DXIL below shader model 6.9, from its `dx.shaderModel`
/// metadata (`!{!"cs", i32 6, i32 5}`).
bool isBelowShaderModel69(const Module &M) {
  const NamedMDNode *SMNode = M.getNamedMetadata("dx.shaderModel");
  if (!SMNode || SMNode->getNumOperands() != 1 ||
      SMNode->getOperand(0)->getNumOperands() != 3)
    return false;
  const MDNode *SM = SMNode->getOperand(0);
  auto *Major = mdconst::dyn_extract<ConstantInt>(SM->getOperand(1));
  auto *Minor = mdconst::dyn_extract<ConstantInt>(SM->getOperand(2));
  return Major && Minor &&
         std::pair(Major->getZExtValue(), Minor->getZExtValue()) <
             std::pair(uint64_t(6), uint64_t(9));
}

/// Raises the inline ray-query ops and the ray-pipeline ops and system values
/// to the canonical `feme.ray.*` calls.
bool raiseRayCall(CallInst &CI, uint64_t Opcode) {
  Module &M = *CI.getModule();
  IRBuilder<> B(&CI);
  Type *Void = B.getVoidTy();
  auto Replace = [&](StringRef Name, Type *Ret, ArrayRef<Value *> Args) {
    SmallVector<Type *, 16> Params;
    for (Value *V : Args)
      Params.push_back(V->getType());
    CallInst *New = B.CreateCall(getRayFunction(M, Name, Ret, Params), Args);
    if (!Ret->isVoidTy())
      CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  };
  auto IsI32 = [&](unsigned I) {
    return CI.getArgOperand(I)->getType()->isIntegerTy(32);
  };

  switch (Opcode) {
  case 178: { // AllocateRayQuery(constRayFlags)
    if (CI.arg_size() != 2 || !IsI32(1) || !CI.getType()->isIntegerTy(32))
      return false;
    // Like stock WARP, only a shader that could not declare the opt-in
    // itself may take it from the pipeline.
    Value *Flags = CI.getArgOperand(1);
    if (isBelowShaderModel69(M))
      Flags = B.CreateOr(Flags, feme::cpu::FemeRayQueryFlagPreSM69);
    return Replace("feme.ray.query.allocate", B.getInt32Ty(), {Flags});
  }
  case 258: { // AllocateRayQuery2(constRayFlags, constRayQueryFlags)
    // RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS (1) travels as a FeMe-private
    // ray flag bit. FeMe has no clustered geometry, so
    // ALLOW_CLUSTERED_GEOMETRY (2) changes nothing.
    if (CI.arg_size() != 3 || !IsI32(1) || !IsI32(2) ||
        !CI.getType()->isIntegerTy(32))
      return false;
    Value *Flags = CI.getArgOperand(1);
    auto *QueryFlags = dyn_cast<ConstantInt>(CI.getArgOperand(2));
    if (QueryFlags && (QueryFlags->getZExtValue() & 1))
      Flags =
          B.CreateOr(Flags, feme::cpu::FemeRayQueryFlagAllowOpacityMicromaps);
    return Replace("feme.ray.query.allocate", B.getInt32Ty(), {Flags});
  }
  case 314: // ClusterID()
  case 315: // RayQuery_CandidateClusterID(q)
  case 316: // RayQuery_CommittedClusterID(q)
    // Without clustered geometry every hit reports CLUSTER_ID_INVALID, as
    // stock WARP's hit objects do (RaytracingJIT.cpp initializes ClusterID
    // to UINT_MAX).
    if (CI.arg_size() != (Opcode == 314 ? 1u : 2u) ||
        !CI.getType()->isIntegerTy(32))
      return false;
    CI.replaceAllUsesWith(B.getInt32(UINT32_MAX));
    CI.eraseFromParent();
    return true;
  case 318:   // TriangleObjectPosition()
  case 319:   // RayQuery_CandidateTriangleObjectPosition(q)
  case 320: { // RayQuery_CommittedTriangleObjectPosition(q)
    auto *RetTy = dyn_cast<FixedVectorType>(CI.getType());
    if (CI.arg_size() != (Opcode == 318 ? 1u : 2u) || !RetTy ||
        RetTy->getNumElements() != 9 || !RetTy->getElementType()->isFloatTy() ||
        (Opcode != 318 && !IsI32(1)))
      return false;
    // `<9 x float>` is {p0.xyz, p1.xyz, p2.xyz}: the vertex * 3 + component
    // element order of the `TrianglePositions` getters.
    uint32_t Field = Opcode == 319
                         ? candidate(RayQueryField::TrianglePositions)
                         : committed(RayQueryField::TrianglePositions);
    FunctionCallee Getter =
        Opcode == 318
            ? getRayFunction(M, "feme.ray.sysval.f32", B.getFloatTy(),
                             {B.getInt32Ty(), B.getInt32Ty()})
            : getRayFunction(M, "feme.ray.query.get.f32", B.getFloatTy(),
                             {B.getInt32Ty(), B.getInt32Ty(), B.getInt32Ty()});
    Value *Positions = PoisonValue::get(RetTy);
    for (unsigned I = 0; I != 9; ++I) {
      Value *Elem =
          Opcode == 318
              ? B.CreateCall(Getter, {B.getInt32(static_cast<uint32_t>(
                                          RaySystemValue::TrianglePositions)),
                                      B.getInt32(I)})
              : B.CreateCall(Getter, {CI.getArgOperand(1), B.getInt32(Field),
                                      B.getInt32(I)});
      Positions = B.CreateInsertElement(Positions, Elem, I);
    }
    CI.replaceAllUsesWith(Positions);
    CI.eraseFromParent();
    return true;
  }
  case 179: { // RayQuery_TraceRayInline(q, AS, flags, mask, 8 floats)
    if (CI.arg_size() != 13 || !IsI32(1))
      return false;
    Value *AS = loadAccelerationStructureAddress(B, CI.getArgOperand(2));
    if (!AS)
      return false;
    SmallVector<Value *, 12> Args = {CI.getArgOperand(1), AS};
    for (unsigned I = 3; I != 13; ++I)
      Args.push_back(CI.getArgOperand(I));
    return Replace("feme.ray.query.trace_inline", Void, Args);
  }
  case 180: // RayQuery_Proceed(q)
    if (CI.arg_size() != 2 || !CI.getType()->isIntegerTy(1))
      return false;
    return Replace("feme.ray.query.proceed", B.getInt1Ty(),
                   {CI.getArgOperand(1)});
  case 181: // RayQuery_Abort(q)
    if (CI.arg_size() != 2)
      return false;
    return Replace("feme.ray.query.abort", Void, {CI.getArgOperand(1)});
  case 182: // RayQuery_CommitNonOpaqueTriangleHit(q)
    if (CI.arg_size() != 2)
      return false;
    return Replace("feme.ray.query.commit_triangle", Void,
                   {CI.getArgOperand(1)});
  case 183: // RayQuery_CommitProceduralPrimitiveHit(q, t)
    if (CI.arg_size() != 3)
      return false;
    return Replace("feme.ray.query.commit_procedural", Void,
                   {CI.getArgOperand(1), CI.getArgOperand(2)});
  case 155: // IgnoreHit
    if (CI.arg_size() != 1)
      return false;
    return Replace("feme.ray.ignore_hit", Void, {});
  case 156: // AcceptHitAndEndSearch
    if (CI.arg_size() != 1)
      return false;
    return Replace("feme.ray.accept_hit_and_end_search", Void, {});
  case 157: { // TraceRay(AS, flags, mask, sbtOffset, stride, miss,
              //          8 floats, payload)
    if (CI.arg_size() != 16)
      return false;
    Value *Payload = CI.getArgOperand(15);
    Constant *Size = getPointeeSize(Payload);
    Value *AS = Size ? loadAccelerationStructureAddress(B, CI.getArgOperand(1))
                     : nullptr;
    if (!AS)
      return false;
    SmallVector<Value *, 16> Args = {AS};
    for (unsigned I = 2; I != 15; ++I)
      Args.push_back(CI.getArgOperand(I));
    Args.append({Payload, Size});
    return Replace("feme.ray.trace", Void, Args);
  }
  case 158: { // ReportHit(t, hitKind, attributes)
    if (CI.arg_size() != 4)
      return false;
    Value *Attributes = CI.getArgOperand(3);
    Constant *Size = getPointeeSize(Attributes);
    if (!Size)
      return false;
    return Replace(
        "feme.ray.report_hit", B.getInt1Ty(),
        {CI.getArgOperand(1), CI.getArgOperand(2), Attributes, Size});
  }
  case 159: { // CallShader(index, parameter)
    if (CI.arg_size() != 3)
      return false;
    Value *Data = CI.getArgOperand(2);
    Constant *Size = getPointeeSize(Data);
    if (!Size)
      return false;
    return Replace("feme.ray.call_shader", Void,
                   {CI.getArgOperand(1), Data, Size});
  }
  default:
    break;
  }
  for (const RaisableRayQueryGetter &Getter : RayQueryGetters)
    if (Getter.Opcode == Opcode)
      return raiseRayQueryGetter(CI, Getter);
  for (const RaisableRaySystemValue &Value : RaySystemValues)
    if (Value.Opcode == Opcode)
      return raiseRaySystemValue(CI, Value);
  return false;
}

bool isRayOpcode(uint64_t Opcode) {
  // The HitObject ops (262-289, 317, 321) are raised by `raiseHitObjects`
  // before the per-call loop; any left over had a form it refused, and
  // `raiseRayCall` leaves them unraised too.
  return (Opcode >= 141 && Opcode <= 161 && Opcode != 160) ||
         (Opcode >= 178 && Opcode <= 215) || Opcode == 258 ||
         (Opcode >= 262 && Opcode <= 289) || (Opcode >= 314 && Opcode <= 321);
}

//===----------------------------------------------------------------------===//
// Shader execution reordering: `%dx.types.HitObject` values become
// `[FemeHitObjectWords x i32]` aggregates laid out as `FemeHitObject`.
//===----------------------------------------------------------------------===//

using feme::cpu::FemeHitObject;
using feme::cpu::FemeHitObjectWords;
using feme::cpu::HitObjectKind;

bool isHitObjectType(const Type *Ty) {
  const auto *ST = dyn_cast<StructType>(Ty);
  return ST && ST->hasName() && ST->getName().starts_with("dx.types.HitObject");
}

ArrayType *getHitObjectRecordType(LLVMContext &Ctx) {
  return ArrayType::get(Type::getInt32Ty(Ctx), FemeHitObjectWords);
}

/// A `HitObject_State*` getter: the `FemeHitObject` word its element 0 is
/// at, how its operands select an element, and its result type.
struct HitObjectGetter {
  unsigned Opcode;
  uint32_t Word;
  RayGetterShape Shape;
  bool IsFloat;
};

// clang-format off
static const HitObjectGetter HitObjectGetters[] = {
    {272, FEME_HIT_OBJECT_WORD(RayFlags), RayGetterShape::Scalar, false},
    {273, FEME_HIT_OBJECT_WORD(RayTMin), RayGetterShape::Scalar, true},
    {274, FEME_HIT_OBJECT_WORD(RayTCurrent), RayGetterShape::Scalar, true},
    {275, FEME_HIT_OBJECT_WORD(WorldRayOrigin), RayGetterShape::Vector, true},
    {276, FEME_HIT_OBJECT_WORD(WorldRayDirection), RayGetterShape::Vector, true},
    {277, FEME_HIT_OBJECT_WORD(ObjectRayOrigin), RayGetterShape::Vector, true},
    {278, FEME_HIT_OBJECT_WORD(ObjectRayDirection), RayGetterShape::Vector, true},
    {279, FEME_HIT_OBJECT_WORD(ObjectToWorld), RayGetterShape::Matrix, true},
    {280, FEME_HIT_OBJECT_WORD(WorldToObject), RayGetterShape::Matrix, true},
    {281, FEME_HIT_OBJECT_WORD(GeometryIndex), RayGetterShape::Scalar, false},
    {282, FEME_HIT_OBJECT_WORD(InstanceIndex), RayGetterShape::Scalar, false},
    {283, FEME_HIT_OBJECT_WORD(InstanceId), RayGetterShape::Scalar, false},
    {284, FEME_HIT_OBJECT_WORD(PrimitiveIndex), RayGetterShape::Scalar, false},
    {285, FEME_HIT_OBJECT_WORD(HitKind), RayGetterShape::Scalar, false},
    {286, FEME_HIT_OBJECT_WORD(ShaderTableIndex), RayGetterShape::Scalar, false},
};
// clang-format on

const HitObjectGetter *findHitObjectGetter(uint64_t Opcode) {
  for (const HitObjectGetter &G : HitObjectGetters)
    if (G.Opcode == Opcode)
      return &G;
  return nullptr;
}

std::optional<uint64_t> getDXILOpcode(const CallInst &CI) {
  const Function *Callee = CI.getCalledFunction();
  if (!Callee || !Callee->getName().starts_with("dx.op.") || CI.arg_size() == 0)
    return std::nullopt;
  return getConstInt(CI.getArgOperand(0));
}

bool isAccelerationStructureHandle(Value *Handle) {
  Value *Raised = lookThroughCastHandle(Handle);
  return Raised && Raised->getType() ==
                       getAccelerationStructureHandleType(Handle->getContext());
}

/// Whether \p CI, a `dx.op` call producing or reading a hit object, has the
/// operand form `raiseHitObjectCall` handles.
bool isRaisableHitObjectCall(CallInst &CI, uint64_t Opcode) {
  unsigned N = CI.arg_size();
  Type *RetTy = CI.getType();
  auto IsI32 = [&](unsigned I) {
    return I < N && CI.getArgOperand(I)->getType()->isIntegerTy(32);
  };
  auto IsF32 = [&](unsigned I) {
    return I < N && CI.getArgOperand(I)->getType()->isFloatTy();
  };
  auto IsHitObject = [&](unsigned I) {
    return I < N && isHitObjectType(CI.getArgOperand(I)->getType());
  };
  auto AllF32 = [&](unsigned First, unsigned Last) {
    for (unsigned I = First; I <= Last; ++I)
      if (!IsF32(I))
        return false;
    return true;
  };
  if (const HitObjectGetter *G = findHitObjectGetter(Opcode))
    return IsHitObject(1) &&
           (G->IsFloat ? RetTy->isFloatTy() : RetTy->isIntegerTy(32)) &&
           getRayElementIndex(CI, 2, G->Shape).has_value();
  switch (Opcode) {
  case 262: // HitObject_TraceRay(AS, flags, mask, contrib, mult, miss,
            //                    8 floats, payload)
    return N == 16 && isHitObjectType(RetTy) && IsI32(2) && IsI32(3) &&
           IsI32(4) && IsI32(5) && IsI32(6) && AllF32(7, 14) &&
           getPointeeSize(CI.getArgOperand(15)) &&
           isAccelerationStructureHandle(CI.getArgOperand(1));
  case 263: // HitObject_FromRayQuery(q)
    return N == 2 && isHitObjectType(RetTy) && IsI32(1);
  case 264: { // HitObject_FromRayQueryWithAttrs(q, hitKind, attributes)
    Constant *Size = N == 4 ? getPointeeSize(CI.getArgOperand(3)) : nullptr;
    return Size && isHitObjectType(RetTy) && IsI32(1) && IsI32(2);
  }
  case 265: // HitObject_MakeMiss(flags, missIndex, 8 floats)
    return N == 11 && isHitObjectType(RetTy) && IsI32(1) && IsI32(2) &&
           AllF32(3, 10);
  case 266: // HitObject_MakeNop()
    return N == 1 && isHitObjectType(RetTy);
  case 267: // HitObject_Invoke(hitObject, payload)
    return N == 3 && IsHitObject(1) && getPointeeSize(CI.getArgOperand(2));
  case 268: // MaybeReorderThread(hitObject, coherenceHint, hintBits)
    return N == 4 && IsHitObject(1) && IsI32(2) && IsI32(3);
  case 269: // HitObject_IsMiss
  case 270: // HitObject_IsHit
  case 271: // HitObject_IsNop
    return N == 2 && IsHitObject(1) && RetTy->isIntegerTy(1);
  case 287: // HitObject_SetShaderTableIndex(hitObject, index)
    return N == 3 && IsHitObject(1) && IsI32(2) && isHitObjectType(RetTy);
  case 288: // HitObject_LoadLocalRootTableConstant(hitObject, offset)
    return N == 3 && IsHitObject(1) && IsI32(2) && RetTy->isIntegerTy(32);
  case 289: { // HitObject_Attributes(hitObject, attributes)
    auto *Size =
        N == 3
            ? dyn_cast_or_null<ConstantInt>(getPointeeSize(CI.getArgOperand(2)))
            : nullptr;
    return IsHitObject(1) && Size &&
           Size->getZExtValue() <= feme::cpu::FemeHitObjectAttributeBytes;
  }
  case 317: // HitObject_ClusterID
    return N == 2 && IsHitObject(1) && RetTy->isIntegerTy(32);
  case 321: { // HitObject_TriangleObjectPosition
    auto *VecTy = dyn_cast<FixedVectorType>(RetTy);
    return N == 2 && IsHitObject(1) && VecTy && VecTy->getNumElements() == 9 &&
           VecTy->getElementType()->isFloatTy();
  }
  default:
    return false;
  }
}

/// Whether every hit object in \p F is a value `raiseHitObjects` can
/// rewrite: produced and consumed only by raisable `dx.op` calls, phis,
/// selects, freezes, and whole-value loads and stores of a local variable
/// of exactly the hit-object type.
bool canRaiseHitObjects(Function &F) {
  for (Argument &A : F.args())
    if (isHitObjectType(A.getType()))
      return false;
  if (isHitObjectType(F.getReturnType()))
    return false;
  auto IsHitObjectVariable = [](const Value *V) {
    const auto *AI = dyn_cast<AllocaInst>(V);
    return AI && !AI->isArrayAllocation() &&
           isHitObjectType(AI->getAllocatedType());
  };
  for (Instruction &I : instructions(F)) {
    if (auto *AI = dyn_cast<AllocaInst>(&I)) {
      if (IsHitObjectVariable(AI)) {
        for (User *U : AI->users()) {
          if (auto *LI = dyn_cast<LoadInst>(U);
              LI && isHitObjectType(LI->getType()))
            continue;
          if (auto *SI = dyn_cast<StoreInst>(U);
              SI && SI->getPointerOperand() == AI &&
              isHitObjectType(SI->getValueOperand()->getType()))
            continue;
          if (auto *II = dyn_cast<IntrinsicInst>(U);
              II && II->isLifetimeStartOrEnd())
            continue;
          return false;
        }
        continue;
      }
      // Aggregates of hit objects (arrays, structs) are not supported.
      if (isHitObjectType(AI->getAllocatedType()) ||
          AI->getAllocatedType()->isAggregateType()) {
        Type *Ty = AI->getAllocatedType();
        while (auto *ATy = dyn_cast<ArrayType>(Ty))
          Ty = ATy->getElementType();
        if (isHitObjectType(Ty))
          return false;
        if (auto *STy = dyn_cast<StructType>(Ty))
          if (any_of(STy->elements(), isHitObjectType))
            return false;
      }
    }
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      if (isHitObjectType(GEP->getSourceElementType()))
        return false;
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      bool Touches = isHitObjectType(CI->getType()) ||
                     any_of(CI->args(), [](const Use &U) {
                       return isHitObjectType(U->getType());
                     });
      if (!Touches)
        continue;
      std::optional<uint64_t> Opcode = getDXILOpcode(*CI);
      if (!Opcode || !isRaisableHitObjectCall(*CI, *Opcode))
        return false;
      continue;
    }
    if (!isHitObjectType(I.getType()) &&
        none_of(I.operands(),
                [](const Use &U) { return isHitObjectType(U->getType()); }))
      continue;
    if (isa<PHINode>(I) || isa<FreezeInst>(I))
      continue;
    if (auto *SI = dyn_cast<SelectInst>(&I);
        SI && !isHitObjectType(SI->getCondition()->getType()))
      continue;
    if (auto *LI = dyn_cast<LoadInst>(&I);
        LI && IsHitObjectVariable(LI->getPointerOperand()))
      continue;
    if (auto *SI = dyn_cast<StoreInst>(&I);
        SI && IsHitObjectVariable(SI->getPointerOperand()) &&
        isHitObjectType(SI->getValueOperand()->getType()))
      continue;
    return false;
  }
  return true;
}

Value *insertHitObjectWord(IRBuilder<> &B, Value *Rec, uint32_t Word,
                           Value *V) {
  if (V->getType()->isFloatTy())
    V = B.CreateBitCast(V, B.getInt32Ty());
  return B.CreateInsertValue(Rec, V, Word);
}

Value *extractHitObjectWord(IRBuilder<> &B, Value *Rec, uint32_t Word,
                            bool IsFloat) {
  Value *V = B.CreateExtractValue(Rec, Word);
  return IsFloat ? B.CreateBitCast(V, B.getFloatTy()) : V;
}

/// Rewrites one function's hit objects (see `raiseHitObjects`).
class HitObjectRaiser {
public:
  explicit HitObjectRaiser(Function &F)
      : F(F), M(*F.getParent()), RecTy(getHitObjectRecordType(F.getContext())) {
  }

  void run();

private:
  Value *map(Value *V);
  void raiseCall(CallInst &CI, uint64_t Opcode);
  Value *callRay(IRBuilder<> &B, StringRef Name, Type *Ret,
                 ArrayRef<Value *> Args) {
    SmallVector<Type *, 18> Params;
    for (Value *V : Args)
      Params.push_back(V->getType());
    return B.CreateCall(getRayFunction(M, Name, Ret, Params), Args);
  }

  Function &F;
  Module &M;
  ArrayType *RecTy;
  DenseMap<Value *, Value *> Map;
  SmallVector<Instruction *, 32> Dead;
  AllocaInst *AttributeTemp = nullptr;
};

Value *HitObjectRaiser::map(Value *V) {
  if (Value *New = Map.lookup(V))
    return New;
  // Constants (undef, poison, zeroinitializer) read as a NOP. An
  // instruction not yet mapped is only reachable from dead blocks.
  return isa<Constant>(V) ? Constant::getNullValue(RecTy)
                          : PoisonValue::get(RecTy);
}

void HitObjectRaiser::raiseCall(CallInst &CI, uint64_t Opcode) {
  IRBuilder<> B(&CI);
  Type *I32 = B.getInt32Ty();
  auto Arg = [&](unsigned I) { return CI.getArgOperand(I); };
  auto Kind = [&](Value *Rec) {
    return B.CreateAnd(B.CreateExtractValue(Rec, FEME_HIT_OBJECT_WORD(Kind)),
                       B.getInt32(feme::cpu::FEME_HIT_OBJECT_KIND_MASK),
                       "hitobject.kind");
  };
  Value *Result = nullptr;
  if (const HitObjectGetter *G = findHitObjectGetter(Opcode)) {
    uint32_t Index = *getRayElementIndex(CI, 2, G->Shape);
    Result = extractHitObjectWord(B, map(Arg(1)), G->Word + Index, G->IsFloat);
  } else {
    switch (Opcode) {
    case 262: {
      Value *Payload = Arg(15);
      SmallVector<Value *, 16> Args = {
          loadAccelerationStructureAddress(B, Arg(1))};
      for (unsigned I = 2; I != 15; ++I)
        Args.push_back(Arg(I));
      Args.append({Payload, getPointeeSize(Payload)});
      Result = callRay(B, "feme.ray.hitobject.trace", RecTy, Args);
      break;
    }
    case 263:
      Result = callRay(B, "feme.ray.hitobject.from_query", RecTy, {Arg(1)});
      break;
    case 264:
      Result = callRay(B, "feme.ray.hitobject.from_query_attrs", RecTy,
                       {Arg(1), Arg(2), Arg(3), getPointeeSize(Arg(3))});
      break;
    case 265: { // MakeMiss: TCurrent is TMax; the object ray is the world ray.
      Value *Rec = Constant::getNullValue(RecTy);
      Rec = insertHitObjectWord(
          B, Rec, FEME_HIT_OBJECT_WORD(Kind),
          B.getInt32(static_cast<uint32_t>(HitObjectKind::Miss)));
      Rec = insertHitObjectWord(B, Rec, FEME_HIT_OBJECT_WORD(RayFlags), Arg(1));
      Rec = insertHitObjectWord(B, Rec, FEME_HIT_OBJECT_WORD(ShaderTableIndex),
                                Arg(2));
      Rec = insertHitObjectWord(B, Rec, FEME_HIT_OBJECT_WORD(RayTMin), Arg(6));
      Rec = insertHitObjectWord(B, Rec, FEME_HIT_OBJECT_WORD(RayTCurrent),
                                Arg(10));
      for (uint32_t C = 0; C != 3; ++C) {
        Rec = insertHitObjectWord(
            B, Rec, FEME_HIT_OBJECT_WORD(WorldRayOrigin) + C, Arg(3 + C));
        Rec = insertHitObjectWord(
            B, Rec, FEME_HIT_OBJECT_WORD(WorldRayDirection) + C, Arg(7 + C));
        Rec = insertHitObjectWord(
            B, Rec, FEME_HIT_OBJECT_WORD(ObjectRayOrigin) + C, Arg(3 + C));
        Rec = insertHitObjectWord(
            B, Rec, FEME_HIT_OBJECT_WORD(ObjectRayDirection) + C, Arg(7 + C));
      }
      Result = Rec;
      break;
    }
    case 266:
      Result = Constant::getNullValue(RecTy);
      break;
    case 267: {
      Value *Payload = Arg(2);
      callRay(B, "feme.ray.hitobject.invoke", B.getVoidTy(),
              {map(Arg(1)), Payload, getPointeeSize(Payload)});
      break;
    }
    case 268: {
      // The hit-object-only overload passes an undefined hint with no hint
      // bits.
      Value *Hint = isa<UndefValue>(Arg(2)) ? B.getInt32(0) : Arg(2);
      callRay(B, "feme.ray.hitobject.reorder", B.getVoidTy(),
              {map(Arg(1)), Hint, Arg(3)});
      break;
    }
    case 269:
    case 270:
    case 271: {
      HitObjectKind Want = Opcode == 269   ? HitObjectKind::Miss
                           : Opcode == 270 ? HitObjectKind::Hit
                                           : HitObjectKind::Nop;
      Result = B.CreateICmpEQ(Kind(map(Arg(1))),
                              B.getInt32(static_cast<uint32_t>(Want)));
      break;
    }
    case 287: { // SetShaderTableIndex: a NOP keeps its (zero) index.
      Value *Rec = map(Arg(1));
      Value *KindWord = B.CreateExtractValue(Rec, FEME_HIT_OBJECT_WORD(Kind));
      Value *Set = B.CreateInsertValue(
          Rec,
          B.CreateAnd(KindWord,
                      B.getInt32(~uint32_t(
                          feme::cpu::FEME_HIT_OBJECT_NO_SHADER_TABLE_INDEX))),
          FEME_HIT_OBJECT_WORD(Kind));
      Set = B.CreateInsertValue(Set, Arg(2),
                                FEME_HIT_OBJECT_WORD(ShaderTableIndex));
      Result = B.CreateSelect(
          B.CreateICmpEQ(Kind(Rec),
                         B.getInt32(static_cast<uint32_t>(HitObjectKind::Nop))),
          Rec, Set);
      break;
    }
    case 288:
      Result = callRay(B, "feme.ray.hitobject.load_local_root", I32,
                       {map(Arg(1)), Arg(2)});
      break;
    case 289: {
      if (!AttributeTemp) {
        IRBuilder<> EB(&*F.getEntryBlock().getFirstInsertionPt());
        AttributeTemp = EB.CreateAlloca(
            ArrayType::get(I32, feme::cpu::FemeHitObjectAttributeBytes / 4),
            nullptr, "hitobject.attrs");
      }
      Value *Rec = map(Arg(1));
      for (uint32_t W = 0; W != feme::cpu::FemeHitObjectAttributeBytes / 4; ++W)
        B.CreateStore(
            B.CreateExtractValue(Rec, FEME_HIT_OBJECT_WORD(Attributes) + W),
            B.CreateConstInBoundsGEP2_32(AttributeTemp->getAllocatedType(),
                                         AttributeTemp, 0, W));
      B.CreateMemCpy(Arg(2), MaybeAlign(), AttributeTemp, Align(4),
                     getPointeeSize(Arg(2)));
      break;
    }
    case 317: // Without clustered geometry: CLUSTER_ID_INVALID.
      Result = B.getInt32(UINT32_MAX);
      break;
    case 321: {
      Value *Rec = map(Arg(1));
      Value *Positions = PoisonValue::get(CI.getType());
      for (uint32_t I = 0; I != 9; ++I)
        Positions = B.CreateInsertElement(
            Positions,
            extractHitObjectWord(
                B, Rec, FEME_HIT_OBJECT_WORD(TrianglePositions) + I, true),
            I);
      Result = Positions;
      break;
    }
    default:
      llvm_unreachable("not a raisable hit-object op");
    }
  }
  if (isHitObjectType(CI.getType()))
    Map[&CI] = Result;
  else if (Result)
    CI.replaceAllUsesWith(Result);
  Dead.push_back(&CI);
}

void HitObjectRaiser::run() {
  SmallVector<PHINode *, 8> Phis;
  // Whole-function rewrite in reverse post-order, so every non-phi operand
  // is mapped before its use; phis are created first and filled last.
  ReversePostOrderTraversal<Function *> RPOT(&F);
  for (BasicBlock *BB : RPOT)
    for (Instruction &I : *BB) {
      if (auto *Phi = dyn_cast<PHINode>(&I);
          Phi && isHitObjectType(Phi->getType())) {
        Map[Phi] = PHINode::Create(RecTy, Phi->getNumIncomingValues(),
                                   Phi->getName(), Phi->getIterator());
        Phis.push_back(Phi);
        Dead.push_back(Phi);
      } else if (auto *AI = dyn_cast<AllocaInst>(&I);
                 AI && isHitObjectType(AI->getAllocatedType())) {
        Map[AI] = new AllocaInst(RecTy, AI->getAddressSpace(), nullptr,
                                 AI->getName(), AI->getIterator());
        Dead.push_back(AI);
      }
    }
  for (BasicBlock *BB : RPOT)
    for (Instruction &I : *BB) {
      if (isa<PHINode>(I) || isa<AllocaInst>(I))
        continue;
      IRBuilder<> B(&I);
      if (auto *CI = dyn_cast<CallInst>(&I)) {
        if (auto *II = dyn_cast<IntrinsicInst>(CI);
            II && II->isLifetimeStartOrEnd()) {
          if (any_of(II->args(), [&](const Use &U) {
                return Map.count(U.get()) && isa<AllocaInst>(U.get());
              }))
            Dead.push_back(II);
          continue;
        }
        std::optional<uint64_t> Opcode = getDXILOpcode(*CI);
        if (Opcode && isRaisableHitObjectCall(*CI, *Opcode))
          raiseCall(*CI, *Opcode);
        continue;
      }
      if (auto *LI = dyn_cast<LoadInst>(&I);
          LI && isHitObjectType(LI->getType())) {
        Map[LI] = B.CreateLoad(RecTy, Map.lookup(LI->getPointerOperand()),
                               LI->getName());
        Dead.push_back(LI);
      } else if (auto *SI = dyn_cast<StoreInst>(&I);
                 SI && isHitObjectType(SI->getValueOperand()->getType())) {
        B.CreateStore(map(SI->getValueOperand()),
                      Map.lookup(SI->getPointerOperand()));
        Dead.push_back(SI);
      } else if (auto *Sel = dyn_cast<SelectInst>(&I);
                 Sel && isHitObjectType(Sel->getType())) {
        Map[Sel] = B.CreateSelect(Sel->getCondition(), map(Sel->getTrueValue()),
                                  map(Sel->getFalseValue()), Sel->getName());
        Dead.push_back(Sel);
      } else if (auto *Fr = dyn_cast<FreezeInst>(&I);
                 Fr && isHitObjectType(Fr->getType())) {
        Map[Fr] = B.CreateFreeze(map(Fr->getOperand(0)), Fr->getName());
        Dead.push_back(Fr);
      }
    }
  for (PHINode *Phi : Phis) {
    auto *New = cast<PHINode>(Map.lookup(Phi));
    for (unsigned I = 0, E = Phi->getNumIncomingValues(); I != E; ++I)
      New->addIncoming(map(Phi->getIncomingValue(I)), Phi->getIncomingBlock(I));
  }
  // Hit-object code in unreachable blocks was not visited; it goes too.
  SmallPtrSet<Instruction *, 32> Seen(Dead.begin(), Dead.end());
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (!Seen.contains(&I) && (isHitObjectType(I.getType()) ||
                                 any_of(I.operands(), [](const Use &U) {
                                   return isHitObjectType(U->getType());
                                 })))
        Dead.push_back(&I);
  for (Instruction *I : Dead)
    I->replaceAllUsesWith(PoisonValue::get(I->getType()));
  for (Instruction *I : Dead)
    I->dropAllReferences();
  for (Instruction *I : Dead)
    I->eraseFromParent();
}

/// Raises every `%dx.types.HitObject` value (HitObject_* ops 262-289, 317
/// and 321) to an `[FemeHitObjectWords x i32]` aggregate laid out as
/// `FemeHitObject`: producers that need traversal or the shader table
/// become `feme.ray.hitobject.*` calls, everything else (MakeMiss,
/// MakeNop, SetShaderTableIndex and the getters) inline aggregate code.
/// A function with any hit-object use it cannot rewrite is left as is, so
/// its HitObject ops stay unraised and the shader is refused.
bool raiseHitObjects(Module &M) {
  bool Any = any_of(M.getIdentifiedStructTypes(),
                    [](StructType *ST) { return isHitObjectType(ST); });
  if (!Any)
    return false;
  bool Changed = false;
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    bool Uses = any_of(instructions(F), [](Instruction &I) {
      return isHitObjectType(I.getType()) ||
             any_of(
                 I.operands(),
                 [](const Use &U) { return isHitObjectType(U->getType()); }) ||
             (isa<AllocaInst>(I) &&
              isHitObjectType(cast<AllocaInst>(I).getAllocatedType()));
    });
    if (!Uses || !canRaiseHitObjects(F))
      continue;
    HitObjectRaiser(F).run();
    Changed = true;
  }
  return Changed;
}

/// The {x, y, z} thread-group size of entry point \p F: its raised
/// `hlsl.numthreads` attribute, or the numthreads (tag 4), mesh-state (9)
/// or amplification-state (10) entry property `MetadataRaisingPass` raises
/// it from later.
std::optional<std::array<uint32_t, 3>> getEntryNumThreads(const Function &F) {
  auto FromMD =
      [](const Metadata *MD) -> std::optional<std::array<uint32_t, 3>> {
    const auto *Dims = dyn_cast_or_null<MDNode>(MD);
    if (!Dims || Dims->getNumOperands() != 3)
      return std::nullopt;
    std::array<uint32_t, 3> Result;
    for (unsigned D = 0; D != 3; ++D) {
      auto *C = mdconst::dyn_extract_or_null<ConstantInt>(Dims->getOperand(D));
      if (!C || C->getZExtValue() == 0 || C->getZExtValue() > 1024)
        return std::nullopt;
      Result[D] = C->getZExtValue();
    }
    return Result;
  };
  if (F.hasFnAttribute("hlsl.numthreads")) {
    SmallVector<StringRef, 3> Parts;
    F.getFnAttribute("hlsl.numthreads").getValueAsString().split(Parts, ',');
    std::array<uint32_t, 3> Result;
    if (Parts.size() != 3)
      return std::nullopt;
    for (unsigned D = 0; D != 3; ++D)
      if (Parts[D].getAsInteger(10, Result[D]) || !Result[D])
        return std::nullopt;
    return Result;
  }
  const NamedMDNode *Entries =
      F.getParent()->getNamedMetadata("dx.entryPoints");
  if (!Entries)
    return std::nullopt;
  for (const MDNode *Entry : Entries->operands()) {
    if (Entry->getNumOperands() != 5 ||
        mdconst::dyn_extract_or_null<Function>(Entry->getOperand(0)) != &F)
      continue;
    const auto *Props = dyn_cast_or_null<MDNode>(Entry->getOperand(4).get());
    if (!Props)
      return std::nullopt;
    for (unsigned I = 0; I + 1 < Props->getNumOperands(); I += 2) {
      auto *Tag =
          mdconst::dyn_extract_or_null<ConstantInt>(Props->getOperand(I));
      if (!Tag)
        continue;
      const Metadata *Value = Props->getOperand(I + 1).get();
      if (Tag->getZExtValue() == 4)
        return FromMD(Value);
      if (Tag->getZExtValue() == 9 || Tag->getZExtValue() == 10) {
        const auto *State = dyn_cast_or_null<MDNode>(Value);
        return State && State->getNumOperands() != 0
                   ? FromMD(State->getOperand(0).get())
                   : std::nullopt;
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

/// Raises the SM 6.10 `GetGroupWaveIndex` (312) and `GetGroupWaveCount`
/// (313). A group's waves hold consecutive flattened thread indices, so the
/// index is the flattened thread index divided by the wave's lane count and
/// the count is the group size divided by it, rounded up -- stock WARP's
/// definition. Calls outside an entry point with a known group size stay
/// unraised.
bool raiseGroupWaveCall(CallInst &CI, uint64_t Opcode) {
  if (CI.arg_size() != 1 || !CI.getType()->isIntegerTy(32))
    return false;
  IRBuilder<> B(&CI);
  Value *Lanes = B.CreateIntrinsic(Intrinsic::dx_wave_get_lane_count, {});
  Value *Result;
  if (Opcode == 312) {
    Value *Flat =
        B.CreateIntrinsic(Intrinsic::dx_flattened_thread_id_in_group, {});
    Result = B.CreateUDiv(Flat, Lanes);
  } else {
    std::optional<std::array<uint32_t, 3>> Threads =
        getEntryNumThreads(*CI.getFunction());
    if (!Threads)
      return false;
    uint32_t Total = (*Threads)[0] * (*Threads)[1] * (*Threads)[2];
    Result = B.CreateUDiv(
        B.CreateAdd(B.getInt32(Total), B.CreateSub(Lanes, B.getInt32(1))),
        Lanes);
  }
  CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
  return true;
}

/// Raises the SM 6.10 `VectorReduceAnd` (309) and `VectorReduceOr` (310) to
/// LLVM's vector reductions.
bool raiseVectorReduceCall(CallInst &CI, uint64_t Opcode) {
  if (CI.arg_size() != 2)
    return false;
  auto *VecTy = dyn_cast<FixedVectorType>(CI.getArgOperand(1)->getType());
  if (!VecTy || VecTy->getElementType() != CI.getType() ||
      !CI.getType()->isIntegerTy())
    return false;
  IRBuilder<> B(&CI);
  Value *Result = Opcode == 309 ? B.CreateAndReduce(CI.getArgOperand(1))
                                : B.CreateOrReduce(CI.getArgOperand(1));
  CI.replaceAllUsesWith(Result);
  CI.eraseFromParent();
  return true;
}

/// Raises linear-algebra op \p Opcode (322-342) to a `feme.linalg.*` call;
/// see LinAlgOps.h.
bool raiseLinAlgCall(CallInst &CI, unsigned Opcode) {
  if (CI.arg_size() != 1 + getLinAlgOperandCount(Opcode))
    return false;
  SmallVector<Value *, 6> Args(drop_begin(CI.args()));
  if (std::optional<unsigned> HandleIdx = getLinAlgHandleOperand(Opcode)) {
    Value *Handle = lookThroughCastHandle(Args[*HandleIdx]);
    if (!Handle)
      return false;
    Args[*HandleIdx] = Handle;
  }

  // Keep the DXIL overload suffix so each overload stays its own declaration.
  StringRef Suffix =
      CI.getCalledFunction()->getName().drop_front(StringRef("dx.op.").size());
  Suffix = Suffix.drop_until([](char C) { return C == '.'; });
  SmallVector<Type *, 6> ArgTys;
  for (Value *Arg : Args)
    ArgTys.push_back(Arg->getType());
  Module &M = *CI.getModule();
  FunctionCallee Callee = M.getOrInsertFunction(
      (RaisedLinAlgPrefix + getLinAlgOpName(Opcode) + Suffix).str(),
      FunctionType::get(CI.getType(), ArgTys, /*isVarArg=*/false));
  IRBuilder<> Builder(&CI);
  CallInst *New = Builder.CreateCall(Callee, Args);
  New->takeName(&CI);
  CI.replaceAllUsesWith(New);
  CI.eraseFromParent();
  return true;
}

/// Raises the SM 6.10 `DebugBreak` (343) and `IsDebuggingEnabled` (344).
/// Stock WARP's default (conditional) break mode breaks only when a debugger
/// is attached, and `IsDebuggingEnabled` reports whether one is. FeMe's
/// shaders run with no debugger attached to the shader, so `DebugBreak` is a
/// no-op and `IsDebuggingEnabled` is false.
bool raiseDebugCall(CallInst &CI, uint64_t Opcode) {
  if (CI.arg_size() != 1)
    return false;
  if (Opcode == 344) {
    if (!CI.getType()->isIntegerTy(1))
      return false;
    CI.replaceAllUsesWith(ConstantInt::getFalse(CI.getContext()));
  } else if (!CI.getType()->isVoidTy()) {
    return false;
  }
  CI.eraseFromParent();
  return true;
}

} // namespace

Intrinsic::ID feme::dxil::getCBufferRowIntrinsic(const StructType &RetTy) {
  if (RetTy.isOpaque() || RetTy.getNumElements() == 0)
    return Intrinsic::not_intrinsic;
  Type *ElemTy = RetTy.getElementType(0);
  for (Type *Field : RetTy.elements())
    if (Field != ElemTy)
      return Intrinsic::not_intrinsic;
  switch (RetTy.getNumElements()) {
  case 2:
    return ElemTy->isIntegerTy(64) || ElemTy->isDoubleTy()
               ? Intrinsic::dx_resource_load_cbufferrow_2
               : Intrinsic::not_intrinsic;
  case 4:
    return ElemTy->isIntegerTy(32) || ElemTy->isFloatTy()
               ? Intrinsic::dx_resource_load_cbufferrow_4
               : Intrinsic::not_intrinsic;
  case 8:
    return ElemTy->isIntegerTy(16) || ElemTy->isHalfTy()
               ? Intrinsic::dx_resource_load_cbufferrow_8
               : Intrinsic::not_intrinsic;
  default:
    return Intrinsic::not_intrinsic;
  }
}

PreservedAnalyses OpRaisingPass::run(Module &M, ModuleAnalysisManager &AM) {
  // Node operations raise onto raw-buffer accesses the loop below keeps.
  bool Changed = node::raiseNodeOps(M);
  Changed |= raiseResourceOps(M, ResidencyStatus);
  Changed |= raiseHitObjects(M);

  // Snapshot the function list: raising erases `dx.op.*` declarations once
  // they have no more callers, and inserts new intrinsic declarations, both
  // of which would invalidate an in-place iterator over `M.functions()`.
  for (Function &F : llvm::make_early_inc_range(M.functions())) {
    if (!F.isDeclaration() || !F.getName().starts_with("dx.op."))
      continue;

    for (User *U : llvm::make_early_inc_range(F.users())) {
      auto *CI = dyn_cast<CallInst>(U);
      if (!CI || CI->getCalledFunction() != &F)
        continue;

      auto *OpcodeConst = dyn_cast<ConstantInt>(CI->getArgOperand(0));
      if (!OpcodeConst)
        continue;
      uint64_t Opcode = OpcodeConst->getZExtValue();

      if (isRayOpcode(Opcode)) {
        Changed |= raiseRayCall(*CI, Opcode);
        continue;
      }

      if (Opcode == 309 || Opcode == 310) { // VectorReduceAnd, VectorReduceOr
        Changed |= raiseVectorReduceCall(*CI, Opcode);
        continue;
      }

      if (Opcode == 312 || Opcode == 313) { // GetGroupWaveIndex, ...Count
        Changed |= raiseGroupWaveCall(*CI, Opcode);
        continue;
      }

      if (isLinAlgOpcode(Opcode)) {
        Changed |= raiseLinAlgCall(*CI, Opcode);
        continue;
      }

      if (Opcode == 343 || Opcode == 344) { // DebugBreak, IsDebuggingEnabled
        Changed |= raiseDebugCall(*CI, Opcode);
        continue;
      }

      if (Opcode == 126 || Opcode == 127) {
        Changed |= raiseBitcastCall(*CI, Opcode);
        continue;
      }

      if (Opcode >= 51 && Opcode <= 53) { // Ibfe, Ubfe, Bfi
        Changed |= raiseBitFieldCall(*CI, Opcode);
        continue;
      }

      if (Opcode == 219) { // Unpack4x8
        Changed |= raiseUnpack4x8Call(*CI);
        continue;
      }

      if (Opcode == 220) { // Pack4x8
        Changed |= raisePack4x8Call(*CI);
        continue;
      }

      if (Opcode == 10 || Opcode == 11) { // IsFinite, IsNormal
        Changed |= raiseIsFPClassCall(*CI, Opcode);
        continue;
      }

      if (Opcode == 80) { // Barrier
        Changed |= raiseBarrierCall(*CI);
        continue;
      }

      if (Opcode == 244 || Opcode == 245) { // BarrierByMemory{Type,Handle}
        Changed |= raiseBarrierByMemoryCall(*CI, /*IsHandle=*/Opcode == 245);
        continue;
      }

      if (Opcode == 119 || Opcode == 121) { // WaveActiveOp, WavePrefixOp
        Changed |= raiseReduceOpCall(*CI, Opcode);
        continue;
      }

      if (Opcode >= 165 && Opcode <= 167) { // WaveMatch, WaveMultiPrefix*
        Changed |= raiseWaveMultiCall(*CI, Opcode);
        continue;
      }

      if (Opcode == 120) { // WaveActiveBit
        Changed |= raiseWaveActiveBitCall(*CI);
        continue;
      }

      if (Opcode == 123) { // QuadOp
        Changed |= raiseQuadOpCall(*CI);
        continue;
      }

      if (Opcode == 222) { // QuadVote
        Changed |= raiseQuadVoteCall(*CI);
        continue;
      }

      if (const RaisableAggregateOp *RaiseAsAggregate =
              lookupRaisableAggregateOp(Opcode)) {
        Changed |= raiseAggregateCall(*CI, *RaiseAsAggregate);
        continue;
      }

      if (Opcode == 43) { // UDiv
        Changed |= raiseUDivCall(*CI);
        continue;
      }

      const RaisableOp *RaiseAs = lookupRaisableOp(Opcode);
      if (!RaiseAs)
        continue;

      Changed |= raiseCall(*CI, *RaiseAs);
    }

    if (F.use_empty()) {
      F.eraseFromParent();
      Changed = true;
    }
  }

  // Ray operations consume their acceleration-structure handles after
  // raiseResourceOps' own cleanup.
  Changed |= eraseDeadCastHandles(M);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
