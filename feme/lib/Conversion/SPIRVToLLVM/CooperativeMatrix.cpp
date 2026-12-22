//===- CooperativeMatrix.cpp - Cooperative matrix / narrow float lowering -===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Lowers SPV_KHR_cooperative_matrix, SPV_KHR_bfloat16 and SPV_EXT_float8 to
// the `llvm` dialect. See "Cooperative matrices" in
// feme/docs/FeMeVulkanDesign.md for the execution model:
//
// - A Subgroup-scope `!spirv.coopmatrix<R x C x T>` is one wave-uniform
//   `vector<R*C x T>` holding the whole matrix in row-major order. Element
//   `i` of invocation `l` (the per-invocation view `OpCompositeExtract`,
//   `OpAccessChain` and `OpCooperativeMatrixLengthKHR` expose) is vector
//   index `i * SubgroupSize + l`. The subgroup size is only known once
//   `feme::cpu::SIMDizePass` picks the wave width, so the per-invocation
//   accesses are emitted as `feme.coopmat.*` calls SIMDize lowers.
// - `bf16` is carried as its `i16` bit pattern and the float8 types as their
//   `i8` bit pattern; arithmetic and conversions decode/encode explicitly,
//   rounding to nearest even, so no `bfloat` libcall is ever needed.
// - `OpCooperativeMatrixMulAddKHR` calls the `feme.cpu.rt.coopmat.muladd`
//   runtime helper (feme/runtime/CPU/FeMeRuntimeCPU.c).
// - SPV_EXT_cooperative_matrix_maintenance1's use conversions and
//   transposes are shuffles of the uniform vector, and its reductions are
//   unrolled calls of the combine function on uniform values. Its
//   per-element operations loop over the invocation's own elements, since
//   the function may take per-invocation operands.
//
//===----------------------------------------------------------------------===//

#include "feme/Conversion/SPIRVToLLVM/SPIRVToLLVM.h"

#include "mlir/Conversion/LLVMCommon/TypeConverter.h"
#include "mlir/Conversion/SPIRVToLLVM/SPIRVToLLVM.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/SPIRV/IR/SPIRVOps.h"
#include "mlir/Dialect/SPIRV/IR/SPIRVTypes.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/BuiltinTypes.h"
#include "mlir/Interfaces/FunctionInterfaces.h"
#include "mlir/Transforms/DialectConversion.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/raw_ostream.h"

#include <cmath>
#include <optional>

namespace {

/// Above every other FeMe pattern (the highest of which use benefit 3), so
/// these win wherever both match a narrow-float or cooperative-matrix op.
constexpr unsigned CoopMatBenefit = 10;

/// Describes one of the narrow floating-point encodings FeMe carries as its
/// integer bit pattern.
struct NarrowFormat {
  unsigned ExpBits;
  unsigned MantBits;
  int Bias;
  unsigned Bits;
  uint64_t MaxFinite;
  /// The encoding of +infinity, or of a NaN for a format without infinity.
  uint64_t Overflow;
  uint64_t NaN;
  bool IsBF16;
};

std::optional<NarrowFormat> getNarrowFormat(mlir::Type T) {
  if (mlir::isa<mlir::BFloat16Type>(T))
    return NarrowFormat{8, 7, 127, 16, 0x7F7F, 0x7F80, 0x7FC0, true};
  if (mlir::isa<mlir::Float8E4M3FNType>(T))
    return NarrowFormat{4, 3, 7, 8, 0x7E, 0x7F, 0x7F, false};
  if (mlir::isa<mlir::Float8E5M2Type>(T))
    return NarrowFormat{5, 2, 15, 8, 0x7B, 0x7C, 0x7E, false};
  return std::nullopt;
}

/// The scalar element type of \p T: itself for a scalar, the element type of
/// a vector or cooperative matrix otherwise.
mlir::Type getScalarType(mlir::Type T) {
  if (auto Vec = mlir::dyn_cast<mlir::VectorType>(T))
    return Vec.getElementType();
  if (auto Mat = mlir::dyn_cast<mlir::spirv::CooperativeMatrixType>(T))
    return Mat.getElementType();
  return T;
}

bool isNarrowFloat(mlir::Type T) {
  return getNarrowFormat(getScalarType(T)).has_value();
}

/// \p Like's shape (scalar or vector) with element type \p Elem.
mlir::Type withElement(mlir::Type Like, mlir::Type Elem) {
  if (auto Vec = mlir::dyn_cast<mlir::VectorType>(Like))
    return mlir::VectorType::get(Vec.getShape(), Elem);
  return Elem;
}

mlir::Value intConst(mlir::OpBuilder &B, mlir::Location Loc, mlir::Type Ty,
                     uint64_t V) {
  mlir::Type Elem = getScalarType(Ty);
  mlir::Attribute Attr = B.getIntegerAttr(
      Elem, llvm::APInt(Elem.getIntOrFloatBitWidth(), V, /*isSigned=*/false,
                        /*implicitTrunc=*/true));
  if (auto Vec = mlir::dyn_cast<mlir::VectorType>(Ty))
    Attr = mlir::DenseElementsAttr::get(Vec, Attr);
  return mlir::LLVM::ConstantOp::create(B, Loc, Ty, Attr);
}

mlir::Value fpConst(mlir::OpBuilder &B, mlir::Location Loc, mlir::Type Ty,
                    double V) {
  mlir::Type Elem = getScalarType(Ty);
  mlir::Attribute Attr = B.getFloatAttr(Elem, V);
  if (auto Vec = mlir::dyn_cast<mlir::VectorType>(Ty))
    Attr = mlir::DenseElementsAttr::get(Vec, Attr);
  return mlir::LLVM::ConstantOp::create(B, Loc, Ty, Attr);
}

/// Decodes the narrow-float bit pattern \p Bits (an integer scalar or
/// vector) to the exactly equal `f32` value.
mlir::Value decodeToF32(mlir::OpBuilder &B, mlir::Location Loc,
                        mlir::Value Bits, const NarrowFormat &F) {
  mlir::Type I32 = withElement(Bits.getType(), B.getI32Type());
  mlir::Type F32 = withElement(Bits.getType(), B.getF32Type());
  mlir::Value X = mlir::LLVM::ZExtOp::create(B, Loc, I32, Bits);
  if (F.IsBF16) {
    mlir::Value Shifted =
        mlir::LLVM::ShlOp::create(B, Loc, X, intConst(B, Loc, I32, 16));
    return mlir::LLVM::BitcastOp::create(B, Loc, F32, Shifted);
  }
  auto C = [&](uint64_t V) { return intConst(B, Loc, I32, V); };
  mlir::Value Sign = mlir::LLVM::ShlOp::create(
      B, Loc, mlir::LLVM::LShrOp::create(B, Loc, X, C(F.ExpBits + F.MantBits)),
      C(31));
  mlir::Value Exp = mlir::LLVM::AndOp::create(
      B, Loc, mlir::LLVM::LShrOp::create(B, Loc, X, C(F.MantBits)),
      C((1u << F.ExpBits) - 1));
  mlir::Value Mant =
      mlir::LLVM::AndOp::create(B, Loc, X, C((1u << F.MantBits) - 1));
  mlir::Value Normal = mlir::LLVM::OrOp::create(
      B, Loc, Sign,
      mlir::LLVM::OrOp::create(
          B, Loc,
          mlir::LLVM::ShlOp::create(
              B, Loc, mlir::LLVM::AddOp::create(B, Loc, Exp, C(127 - F.Bias)),
              C(23)),
          mlir::LLVM::ShlOp::create(B, Loc, Mant, C(23 - F.MantBits))));
  mlir::Value SubF = mlir::LLVM::FMulOp::create(
      B, Loc, mlir::LLVM::UIToFPOp::create(B, Loc, F32, Mant),
      fpConst(B, Loc, F32,
              std::ldexp(1.0, 1 - F.Bias - static_cast<int>(F.MantBits))));
  mlir::Value Sub = mlir::LLVM::OrOp::create(
      B, Loc, mlir::LLVM::BitcastOp::create(B, Loc, I32, SubF), Sign);
  mlir::Value Special, IsSpecial;
  if (F.Overflow == F.NaN) {
    // E4M3: only S.1111.111 is special (NaN); there is no infinity.
    Special = mlir::LLVM::OrOp::create(B, Loc, Sign, C(0x7FC00000));
    IsSpecial = mlir::LLVM::ICmpOp::create(
        B, Loc, mlir::LLVM::ICmpPredicate::eq,
        mlir::LLVM::AndOp::create(B, Loc, X, C(0x7F)), C(0x7F));
  } else {
    Special = mlir::LLVM::OrOp::create(
        B, Loc, Sign,
        mlir::LLVM::OrOp::create(
            B, Loc, C(0x7F800000),
            mlir::LLVM::ShlOp::create(B, Loc, Mant, C(23 - F.MantBits))));
    IsSpecial = mlir::LLVM::ICmpOp::create(
        B, Loc, mlir::LLVM::ICmpPredicate::eq, Exp, C((1u << F.ExpBits) - 1));
  }
  mlir::Value IsSub = mlir::LLVM::ICmpOp::create(
      B, Loc, mlir::LLVM::ICmpPredicate::eq, Exp, C(0));
  mlir::Value Result = mlir::LLVM::SelectOp::create(
      B, Loc, IsSub, Sub,
      mlir::LLVM::SelectOp::create(B, Loc, IsSpecial, Special, Normal));
  return mlir::LLVM::BitcastOp::create(B, Loc, F32, Result);
}

/// Encodes the `f16`/`f32`/`f64` scalar or vector \p Val as \p F, rounding
/// to nearest even. An out-of-range finite value or an infinity becomes
/// the format's own overflow encoding (infinity, or NaN for E4M3), or its
/// largest finite value when \p Saturate.
mlir::Value encodeFromFloat(mlir::OpBuilder &B, mlir::Location Loc,
                            mlir::Value Val, const NarrowFormat &F,
                            bool Saturate) {
  mlir::Type SrcElem = getScalarType(Val.getType());
  mlir::Type ResTy = withElement(Val.getType(), B.getIntegerType(F.Bits));
  mlir::Value IsNaN = mlir::LLVM::FCmpOp::create(
      B, Loc, mlir::LLVM::FCmpPredicate::uno, Val, Val);

  if (F.IsBF16 && SrcElem.isF32() && !Saturate) {
    mlir::Type I32 = withElement(Val.getType(), B.getI32Type());
    auto C = [&](uint64_t V) { return intConst(B, Loc, I32, V); };
    mlir::Value Bits = mlir::LLVM::BitcastOp::create(B, Loc, I32, Val);
    mlir::Value Hi = mlir::LLVM::LShrOp::create(B, Loc, Bits, C(16));
    mlir::Value Rounded = mlir::LLVM::LShrOp::create(
        B, Loc,
        mlir::LLVM::AddOp::create(
            B, Loc, Bits,
            mlir::LLVM::AddOp::create(
                B, Loc, C(0x7FFF),
                mlir::LLVM::AndOp::create(B, Loc, Hi, C(1)))),
        C(16));
    mlir::Value QNaN = mlir::LLVM::OrOp::create(B, Loc, Hi, C(0x40));
    return mlir::LLVM::TruncOp::create(
        B, Loc, ResTy,
        mlir::LLVM::SelectOp::create(B, Loc, IsNaN, QNaN, Rounded));
  }

  mlir::Type F64 = withElement(Val.getType(), B.getF64Type());
  mlir::Type I64 = withElement(Val.getType(), B.getI64Type());
  auto C = [&](uint64_t V) { return intConst(B, Loc, I64, V); };
  mlir::Value X =
      SrcElem.isF64()
          ? Val
          : mlir::LLVM::FPExtOp::create(B, Loc, F64, Val).getResult();
  mlir::Value Bits = mlir::LLVM::BitcastOp::create(B, Loc, I64, X);
  mlir::Value Abs =
      mlir::LLVM::AndOp::create(B, Loc, Bits, C(0x7FFFFFFFFFFFFFFFull));
  mlir::Value SignBit = mlir::LLVM::ShlOp::create(
      B, Loc,
      mlir::LLVM::TruncOp::create(
          B, Loc, ResTy, mlir::LLVM::LShrOp::create(B, Loc, Bits, C(63))),
      intConst(B, Loc, ResTy, F.Bits - 1));

  unsigned Shift = 52 - F.MantBits;
  mlir::Value Rounded = mlir::LLVM::LShrOp::create(
      B, Loc,
      mlir::LLVM::AddOp::create(
          B, Loc, Abs,
          mlir::LLVM::AddOp::create(
              B, Loc, C((1ull << (Shift - 1)) - 1),
              mlir::LLVM::AndOp::create(
                  B, Loc, mlir::LLVM::LShrOp::create(B, Loc, Abs, C(Shift)),
                  C(1)))),
      C(Shift));
  mlir::Value NormalEnc = mlir::LLVM::SubOp::create(
      B, Loc, Rounded, C(static_cast<uint64_t>(1023 - F.Bias) << F.MantBits));

  mlir::Value AbsX = mlir::LLVM::BitcastOp::create(B, Loc, F64, Abs);
  mlir::Value Scaled = mlir::LLVM::FMulOp::create(
      B, Loc, AbsX,
      fpConst(B, Loc, F64,
              std::ldexp(1.0, F.Bias - 1 + static_cast<int>(F.MantBits))));
  // Round to an integer, to nearest even, by adding and subtracting 2^52
  // (exact for the subnormal range's `Scaled < 2^MantBits`); unlike
  // `llvm.roundeven`, this never becomes a libcall.
  mlir::Value Magic = fpConst(B, Loc, F64, 0x1p52);
  mlir::Value SubEnc = mlir::LLVM::FPToUIOp::create(
      B, Loc, I64,
      mlir::LLVM::FSubOp::create(
          B, Loc, mlir::LLVM::FAddOp::create(B, Loc, Scaled, Magic), Magic));
  mlir::Value IsSub = mlir::LLVM::FCmpOp::create(
      B, Loc, mlir::LLVM::FCmpPredicate::olt, AbsX,
      fpConst(B, Loc, F64, std::ldexp(1.0, 1 - F.Bias)));
  mlir::Value Enc =
      mlir::LLVM::SelectOp::create(B, Loc, IsSub, SubEnc, NormalEnc);
  mlir::Value Overflowed = mlir::LLVM::ICmpOp::create(
      B, Loc, mlir::LLVM::ICmpPredicate::ugt, Enc, C(F.MaxFinite));
  Enc = mlir::LLVM::SelectOp::create(
      B, Loc, Overflowed, C(Saturate ? F.MaxFinite : F.Overflow), Enc);
  Enc = mlir::LLVM::SelectOp::create(B, Loc, IsNaN, C(F.NaN), Enc);
  return mlir::LLVM::OrOp::create(
      B, Loc, mlir::LLVM::TruncOp::create(B, Loc, ResTy, Enc), SignBit);
}

/// Whether \p Op carries SPV_EXT_float8's
/// `SaturatedToLargestFloat8NormalConversionEXT` decoration.
bool hasSaturatingConversionDecoration(mlir::Operation *Op) {
  return llvm::any_of(Op->getAttrs(), [](mlir::NamedAttribute A) {
    return A.getName().getValue().contains("saturated_to_largest");
  });
}

/// The byte size of the SPIR-V scalar or vector type \p T.
unsigned getByteSize(mlir::Type T) {
  if (auto Vec = mlir::dyn_cast<mlir::VectorType>(T))
    return Vec.getNumElements() * getByteSize(Vec.getElementType());
  return (T.getIntOrFloatBitWidth() + 7) / 8;
}

/// A mangling suffix for the LLVM-dialect type \p T, for naming the
/// type-overloaded `feme.coopmat.*` helper declarations.
void appendTypeSuffix(llvm::raw_ostream &OS, mlir::Type T) {
  if (auto Vec = mlir::dyn_cast<mlir::VectorType>(T)) {
    OS << 'v' << Vec.getNumElements();
    appendTypeSuffix(OS, Vec.getElementType());
  } else if (auto Ptr = mlir::dyn_cast<mlir::LLVM::LLVMPointerType>(T)) {
    OS << 'p' << Ptr.getAddressSpace();
  } else if (mlir::isa<mlir::IntegerType>(T)) {
    OS << 'i' << T.getIntOrFloatBitWidth();
  } else {
    OS << 'f' << T.getIntOrFloatBitWidth();
  }
}

mlir::LLVM::LLVMFuncOp
getOrInsertFunc(mlir::ConversionPatternRewriter &Rewriter, mlir::Operation *Op,
                llvm::StringRef Name, mlir::Type ResultTy,
                llvm::ArrayRef<mlir::Type> ArgTys, bool Pure) {
  auto Module = Op->getParentOfType<mlir::ModuleOp>();
  if (auto Existing = Module.lookupSymbol<mlir::LLVM::LLVMFuncOp>(Name))
    return Existing;
  mlir::OpBuilder::InsertionGuard Guard(Rewriter);
  Rewriter.setInsertionPointToStart(Module.getBody());
  auto FuncTy = mlir::LLVM::LLVMFunctionType::get(ResultTy, ArgTys);
  auto Func = mlir::LLVM::LLVMFuncOp::create(
      Rewriter, Module.getLoc(), Name, FuncTy, mlir::LLVM::Linkage::External);
  if (Pure) {
    auto None = mlir::LLVM::ModRefInfo::NoModRef;
    Func.setMemoryEffectsAttr(mlir::LLVM::MemoryEffectsAttr::get(
        Rewriter.getContext(), None, None, None, None, None, None));
    Func.setNoUnwind(true);
    Func.setWillReturn(true);
  }
  return Func;
}

/// Returns the subgroup size (an `i32`), as SIMDize will resolve it.
mlir::Value getSubgroupSize(mlir::ConversionPatternRewriter &Rewriter,
                            mlir::Location Loc) {
  return mlir::LLVM::CallIntrinsicOp::create(
             Rewriter, Loc, Rewriter.getI32Type(),
             Rewriter.getStringAttr("llvm.spv.subgroup.size"),
             mlir::ValueRange{})
      .getResults();
}

/// Returns this invocation's index within its subgroup (an `i32`).
mlir::Value getSubgroupLocalId(mlir::ConversionPatternRewriter &Rewriter,
                               mlir::Location Loc) {
  return mlir::LLVM::CallIntrinsicOp::create(
             Rewriter, Loc, Rewriter.getI32Type(),
             Rewriter.getStringAttr("llvm.spv.subgroup.local.invocation.id"),
             mlir::ValueRange{})
      .getResults();
}

mlir::Value toI32(mlir::OpBuilder &B, mlir::Location Loc, mlir::Value V) {
  unsigned Width = V.getType().getIntOrFloatBitWidth();
  if (Width == 32)
    return V;
  if (Width > 32)
    return mlir::LLVM::TruncOp::create(B, Loc, B.getI32Type(), V);
  return mlir::LLVM::ZExtOp::create(B, Loc, B.getI32Type(), V);
}

//===----------------------------------------------------------------------===//
// Narrow float (bf16/float8) patterns
//===----------------------------------------------------------------------===//

/// `spirv.Constant` of a narrow float scalar or vector (lowered to its bit
/// pattern), or of a cooperative matrix (lowered to a dense splat vector).
class NarrowConstantPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::ConstantOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::ConstantOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    bool IsCoopMat =
        mlir::isa<mlir::spirv::CooperativeMatrixType>(Op.getType());
    if (!isNarrowFloat(Op.getType()) && !IsCoopMat)
      return mlir::failure();
    mlir::Type ResTy = getTypeConverter()->convertType(Op.getType());
    if (!ResTy)
      return mlir::failure();
    mlir::Type IntElem = getScalarType(ResTy);
    mlir::Attribute Value;
    if (IsCoopMat) {
      // A cooperative-matrix constant is always a splat of its one
      // constituent.
      auto DA = mlir::dyn_cast<mlir::DenseElementsAttr>(Op.getValue());
      if (!DA || !DA.isSplat())
        return mlir::failure();
      mlir::Attribute Elem = DA.getSplatValue<mlir::Attribute>();
      if (auto FA = mlir::dyn_cast<mlir::FloatAttr>(Elem);
          FA && isNarrowFloat(Op.getType()))
        Elem = Rewriter.getIntegerAttr(IntElem, FA.getValue().bitcastToAPInt());
      else if (auto IA = mlir::dyn_cast<mlir::IntegerAttr>(Elem))
        // Signed/unsigned SPIR-V integers become signless LLVM integers.
        Elem = Rewriter.getIntegerAttr(IntElem, IA.getValue());
      Value = mlir::DenseElementsAttr::get(mlir::cast<mlir::ShapedType>(ResTy),
                                           Elem);
    } else if (auto FA = mlir::dyn_cast<mlir::FloatAttr>(Op.getValue()))
      Value = Rewriter.getIntegerAttr(IntElem, FA.getValue().bitcastToAPInt());
    else if (auto DA = mlir::dyn_cast<mlir::DenseFPElementsAttr>(Op.getValue()))
      Value = DA.bitcast(IntElem);
    else
      return mlir::failure();
    Rewriter.replaceOpWithNewOp<mlir::LLVM::ConstantOp>(Op, ResTy, Value);
    return mlir::success();
  }
};

/// `FAdd`/`FSub`/`FMul`/`FDiv` on narrow floats: decode, operate in `f64`
/// (exact enough that the final rounding is correct), encode.
template <typename SPIRVOp, typename LLVMOp>
class NarrowBinaryPattern : public mlir::SPIRVToLLVMConversion<SPIRVOp> {
public:
  using mlir::SPIRVToLLVMConversion<SPIRVOp>::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(SPIRVOp Op, typename SPIRVOp::Adaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    std::optional<NarrowFormat> F =
        getNarrowFormat(getScalarType(Op.getType()));
    if (!F)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    mlir::Value L = decodeToF32(Rewriter, Loc, Adaptor.getOperand1(), *F);
    mlir::Value R = decodeToF32(Rewriter, Loc, Adaptor.getOperand2(), *F);
    mlir::Type F64 = withElement(L.getType(), Rewriter.getF64Type());
    L = mlir::LLVM::FPExtOp::create(Rewriter, Loc, F64, L);
    R = mlir::LLVM::FPExtOp::create(Rewriter, Loc, F64, R);
    mlir::Value Res = LLVMOp::create(Rewriter, Loc, L, R);
    Rewriter.replaceOp(Op, encodeFromFloat(Rewriter, Loc, Res, *F, false));
    return mlir::success();
  }
};

class NarrowNegatePattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::FNegateOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::FNegateOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    std::optional<NarrowFormat> F =
        getNarrowFormat(getScalarType(Op.getType()));
    if (!F)
      return mlir::failure();
    mlir::Value V = Adaptor.getOperand();
    Rewriter.replaceOpWithNewOp<mlir::LLVM::XOrOp>(
        Op, V,
        intConst(Rewriter, Op.getLoc(), V.getType(), 1ull << (F->Bits - 1)));
    return mlir::success();
  }
};

/// Converts the float value \p V of SPIR-V type \p SrcTy (already
/// converted) to SPIR-V float type \p DstTy (converted type \p ResTy).
mlir::Value convertFloat(mlir::OpBuilder &B, mlir::Location Loc, mlir::Value V,
                         mlir::Type SrcTy, mlir::Type DstTy, mlir::Type ResTy,
                         bool Saturate) {
  mlir::Type SrcElem = getScalarType(SrcTy);
  mlir::Type DstElem = getScalarType(DstTy);
  if (std::optional<NarrowFormat> SF = getNarrowFormat(SrcElem)) {
    V = decodeToF32(B, Loc, V, *SF);
    SrcElem = B.getF32Type();
  }
  if (std::optional<NarrowFormat> DF = getNarrowFormat(DstElem))
    return encodeFromFloat(B, Loc, V, *DF, Saturate);
  unsigned SrcWidth = SrcElem.getIntOrFloatBitWidth();
  unsigned DstWidth = DstElem.getIntOrFloatBitWidth();
  if (SrcWidth < DstWidth)
    return mlir::LLVM::FPExtOp::create(B, Loc, ResTy, V);
  if (SrcWidth > DstWidth)
    return mlir::LLVM::FPTruncOp::create(B, Loc, ResTy, V);
  return V;
}

class NarrowFConvertPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::FConvertOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::FConvertOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    mlir::Type SrcTy = Op.getOperand().getType();
    if (!isNarrowFloat(SrcTy) && !isNarrowFloat(Op.getType()) &&
        !mlir::isa<mlir::spirv::CooperativeMatrixType>(SrcTy))
      return mlir::failure();
    mlir::Type ResTy = getTypeConverter()->convertType(Op.getType());
    if (!ResTy)
      return mlir::failure();
    Rewriter.replaceOp(Op,
                       convertFloat(Rewriter, Op.getLoc(), Adaptor.getOperand(),
                                    SrcTy, Op.getType(), ResTy,
                                    hasSaturatingConversionDecoration(Op)));
    return mlir::success();
  }
};

/// `SConvert`/`UConvert` of a cooperative matrix, which the upstream cast
/// patterns cannot size.
template <typename SPIRVOp, typename LLVMExtOp>
class CoopMatIntConvertPattern : public mlir::SPIRVToLLVMConversion<SPIRVOp> {
public:
  using mlir::SPIRVToLLVMConversion<SPIRVOp>::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(SPIRVOp Op, typename SPIRVOp::Adaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    mlir::Type SrcTy = Op.getOperand().getType();
    if (!mlir::isa<mlir::spirv::CooperativeMatrixType>(SrcTy))
      return mlir::failure();
    mlir::Type ResTy = this->getTypeConverter()->convertType(Op.getType());
    if (!ResTy)
      return mlir::failure();
    unsigned SrcWidth = getScalarType(SrcTy).getIntOrFloatBitWidth();
    unsigned DstWidth = getScalarType(Op.getType()).getIntOrFloatBitWidth();
    mlir::Value V = Adaptor.getOperand();
    if (SrcWidth < DstWidth)
      V = LLVMExtOp::create(Rewriter, Op.getLoc(), ResTy, V);
    else if (SrcWidth > DstWidth)
      V = mlir::LLVM::TruncOp::create(Rewriter, Op.getLoc(), ResTy, V);
    Rewriter.replaceOp(Op, V);
    return mlir::success();
  }
};

/// `ConvertFToS`/`ConvertFToU` from any float (a narrow float is decoded to
/// `f32` first). Lowers to the saturating `llvm.fpto[su]i.sat` rather than
/// `fpto[su]i`: SPIR-V leaves an out-of-range result undefined, but LLVM's
/// plain conversion makes it poison, and on x86 the scalar and vector forms
/// then disagree. Clamping (NaN to 0) is a valid undefined value and the one
/// CTS's precision_fconvert tests accept.
template <typename SPIRVOp>
class FToIPattern : public mlir::SPIRVToLLVMConversion<SPIRVOp> {
public:
  FToIPattern(mlir::MLIRContext *Context,
              const mlir::LLVMTypeConverter &TypeConverter,
              mlir::PatternBenefit Benefit, llvm::StringRef Intrinsic)
      : mlir::SPIRVToLLVMConversion<SPIRVOp>(Context, TypeConverter, Benefit),
        Intrinsic(Intrinsic) {}

  mlir::LogicalResult
  matchAndRewrite(SPIRVOp Op, typename SPIRVOp::Adaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    mlir::Type ResTy = this->getTypeConverter()->convertType(Op.getType());
    if (!ResTy)
      return mlir::failure();
    mlir::Value V = Adaptor.getOperand();
    if (std::optional<NarrowFormat> F =
            getNarrowFormat(getScalarType(Op.getOperand().getType())))
      V = decodeToF32(Rewriter, Op.getLoc(), V, *F);
    else if (!mlir::isa<mlir::FloatType>(getScalarType(V.getType())))
      return mlir::failure();
    Rewriter.replaceOpWithNewOp<mlir::LLVM::CallIntrinsicOp>(
        Op, ResTy, Rewriter.getStringAttr(Intrinsic), mlir::ValueRange{V});
    return mlir::success();
  }

private:
  llvm::StringRef Intrinsic;
};

/// `ConvertSToF`/`ConvertUToF` to a narrow float: convert to `f64`, encode.
template <typename SPIRVOp, typename LLVMOp>
class NarrowIToFPattern : public mlir::SPIRVToLLVMConversion<SPIRVOp> {
public:
  using mlir::SPIRVToLLVMConversion<SPIRVOp>::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(SPIRVOp Op, typename SPIRVOp::Adaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    std::optional<NarrowFormat> F =
        getNarrowFormat(getScalarType(Op.getType()));
    if (!F)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    mlir::Value In = Adaptor.getOperand();
    mlir::Value V = LLVMOp::create(
        Rewriter, Loc, withElement(In.getType(), Rewriter.getF64Type()), In);
    Rewriter.replaceOp(Op,
                       encodeFromFloat(Rewriter, Loc, V, *F,
                                       hasSaturatingConversionDecoration(Op)));
    return mlir::success();
  }
};

/// `spirv.Dot` of narrow-float vectors: decode, multiply and sum in `f32`
/// in component order, encode.
class NarrowDotPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::DotOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::DotOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    std::optional<NarrowFormat> F = getNarrowFormat(Op.getType());
    if (!F)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    mlir::Value L = decodeToF32(Rewriter, Loc, Adaptor.getVector1(), *F);
    mlir::Value R = decodeToF32(Rewriter, Loc, Adaptor.getVector2(), *F);
    mlir::Value Prod = mlir::LLVM::FMulOp::create(Rewriter, Loc, L, R);
    unsigned N = mlir::cast<mlir::VectorType>(Prod.getType()).getNumElements();
    mlir::Value Sum;
    for (unsigned I = 0; I != N; ++I) {
      mlir::Value E = mlir::LLVM::ExtractElementOp::create(
          Rewriter, Loc, Prod,
          intConst(Rewriter, Loc, Rewriter.getI32Type(), I));
      Sum = Sum ? mlir::LLVM::FAddOp::create(Rewriter, Loc, Sum, E).getResult()
                : E;
    }
    Rewriter.replaceOp(Op, encodeFromFloat(Rewriter, Loc, Sum, *F, false));
    return mlir::success();
  }
};

//===----------------------------------------------------------------------===//
// Cooperative matrix patterns
//===----------------------------------------------------------------------===//

class CoopMatLengthPattern : public mlir::SPIRVToLLVMConversion<
                                 mlir::spirv::KHRCooperativeMatrixLengthOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::KHRCooperativeMatrixLengthOp Op,
                  OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto Mat = mlir::cast<mlir::spirv::CooperativeMatrixType>(
        Op.getCooperativeMatrixType());
    mlir::Location Loc = Op.getLoc();
    mlir::Value Total = intConst(Rewriter, Loc, Rewriter.getI32Type(),
                                 Mat.getRows() * Mat.getColumns());
    Rewriter.replaceOpWithNewOp<mlir::LLVM::UDivOp>(
        Op, Total, getSubgroupSize(Rewriter, Loc));
    return mlir::success();
  }
};

/// The constant `i32` operands shared by `feme.coopmat.load.*` and
/// `feme.coopmat.store.*`: rows, columns and whether the layout is
/// column-major.
llvm::SmallVector<mlir::Value, 3>
getLayoutOperands(mlir::OpBuilder &B, mlir::Location Loc,
                  mlir::spirv::CooperativeMatrixType Mat,
                  mlir::spirv::CooperativeMatrixLayoutKHR Layout) {
  mlir::Type I32 = B.getI32Type();
  bool ColMajor =
      Layout == mlir::spirv::CooperativeMatrixLayoutKHR::ColumnMajor;
  return {intConst(B, Loc, I32, Mat.getRows()),
          intConst(B, Loc, I32, Mat.getColumns()),
          intConst(B, Loc, I32, ColMajor)};
}

/// The byte distance between consecutive rows (row-major) or columns
/// (column-major), as an `i64`: `Stride` counts elements of `Pointee`.
mlir::Value getStrideBytes(mlir::OpBuilder &B, mlir::Location Loc,
                           mlir::Value Stride, mlir::Type Pointee) {
  mlir::Type I64 = B.getI64Type();
  if (Stride.getType().getIntOrFloatBitWidth() < 64)
    Stride = mlir::LLVM::SExtOp::create(B, Loc, I64, Stride);
  return mlir::LLVM::MulOp::create(B, Loc, Stride,
                                   intConst(B, Loc, I64, getByteSize(Pointee)));
}

/// Whether a load/store through \p Ptr is one `feme.coopmat.load.*`/
/// `feme.coopmat.store.*` call rather than per-element accesses. Descriptor
/// buffers keep the per-element form, which
/// `feme::cpu::SPIRVResourceLoweringPass` turns into bounds-checked buffer
/// accesses.
bool usesWholeMatrixCall(mlir::Type Ptr) {
  auto SC = mlir::cast<mlir::spirv::PointerType>(Ptr).getStorageClass();
  return SC == mlir::spirv::StorageClass::Workgroup ||
         SC == mlir::spirv::StorageClass::PhysicalStorageBuffer;
}

/// One pointer per matrix element, in row-major element order.
llvm::SmallVector<mlir::Value>
getElementPointers(mlir::OpBuilder &B, mlir::Location Loc, mlir::Value Base,
                   mlir::spirv::CooperativeMatrixType Mat,
                   mlir::spirv::CooperativeMatrixLayoutKHR Layout,
                   mlir::Value StrideBytes) {
  mlir::Type I64 = B.getI64Type();
  unsigned ElemSize = getByteSize(Mat.getElementType());
  bool RowMajor = Layout == mlir::spirv::CooperativeMatrixLayoutKHR::RowMajor;
  llvm::SmallVector<mlir::Value> MajorOffsets;
  for (unsigned M = 0, E = RowMajor ? Mat.getRows() : Mat.getColumns(); M != E;
       ++M)
    MajorOffsets.push_back(mlir::LLVM::MulOp::create(B, Loc, StrideBytes,
                                                     intConst(B, Loc, I64, M)));
  llvm::SmallVector<mlir::Value> Ptrs;
  for (unsigned R = 0; R != Mat.getRows(); ++R)
    for (unsigned C = 0; C != Mat.getColumns(); ++C) {
      unsigned Major = RowMajor ? R : C;
      unsigned Minor = RowMajor ? C : R;
      mlir::Value Offset = mlir::LLVM::AddOp::create(
          B, Loc, MajorOffsets[Major],
          intConst(B, Loc, I64, uint64_t(Minor) * ElemSize));
      Ptrs.push_back(mlir::LLVM::GEPOp::create(B, Loc, Base.getType(),
                                               B.getI8Type(), Base,
                                               mlir::ValueRange{Offset}));
    }
  return Ptrs;
}

/// A whole-matrix load. From Workgroup or PhysicalStorageBuffer memory this
/// is `<N x T> feme.coopmat.load.<sfx>.p<AS>(ptr Base, i64 StrideBytes,
/// i32 Rows, i32 Cols, i32 ColMajor, i1 Mask)`: one call keeps the matrix
/// wave-uniform even under linearized control flow
/// (`feme::cpu::LinearizePass` narrows `Mask`; `feme::cpu::SIMDizePass`
/// expands the call into one gather run if any lane is active).
class CoopMatLoadPattern : public mlir::SPIRVToLLVMConversion<
                               mlir::spirv::KHRCooperativeMatrixLoadOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::KHRCooperativeMatrixLoadOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto Mat = mlir::cast<mlir::spirv::CooperativeMatrixType>(Op.getType());
    mlir::Type ResTy = getTypeConverter()->convertType(Mat);
    mlir::Value Ptr = Adaptor.getPointer();
    if (!ResTy || !mlir::isa<mlir::LLVM::LLVMPointerType>(Ptr.getType()))
      return Rewriter.notifyMatchFailure(Op, "unsupported pointer");
    mlir::Type Pointee =
        mlir::cast<mlir::spirv::PointerType>(Op.getPointer().getType())
            .getPointeeType();
    mlir::Location Loc = Op.getLoc();
    mlir::Type I32 = Rewriter.getI32Type();
    mlir::Value StrideBytes =
        getStrideBytes(Rewriter, Loc, Adaptor.getStride(), Pointee);
    if (!usesWholeMatrixCall(Op.getPointer().getType())) {
      mlir::Type ElemTy = mlir::cast<mlir::VectorType>(ResTy).getElementType();
      unsigned ElemSize = getByteSize(Mat.getElementType());
      mlir::Value Result = mlir::LLVM::PoisonOp::create(Rewriter, Loc, ResTy);
      for (auto [Idx, ElemPtr] : llvm::enumerate(getElementPointers(
               Rewriter, Loc, Ptr, Mat, Op.getMatrixLayout(), StrideBytes))) {
        mlir::Value Elem = mlir::LLVM::LoadOp::create(Rewriter, Loc, ElemTy,
                                                      ElemPtr, ElemSize);
        Result = mlir::LLVM::InsertElementOp::create(
            Rewriter, Loc, Result, Elem, intConst(Rewriter, Loc, I32, Idx));
      }
      Rewriter.replaceOp(Op, Result);
      return mlir::success();
    }
    llvm::SmallString<48> Name("feme.coopmat.load.");
    llvm::raw_svector_ostream OS(Name);
    appendTypeSuffix(OS, ResTy);
    OS << '.';
    appendTypeSuffix(OS, Ptr.getType());
    mlir::LLVM::LLVMFuncOp Func =
        getOrInsertFunc(Rewriter, Op, Name, ResTy,
                        {Ptr.getType(), Rewriter.getI64Type(), I32, I32, I32,
                         Rewriter.getI1Type()},
                        false);
    llvm::SmallVector<mlir::Value, 6> Args{Ptr, StrideBytes};
    llvm::append_range(
        Args, getLayoutOperands(Rewriter, Loc, Mat, Op.getMatrixLayout()));
    Args.push_back(intConst(Rewriter, Loc, Rewriter.getI1Type(), 1));
    Rewriter.replaceOpWithNewOp<mlir::LLVM::CallOp>(Op, Func, Args);
    return mlir::success();
  }
};

/// A whole-matrix store; the call form is `void
/// feme.coopmat.store.<sfx>.p<AS>(<N x T> Mat, ptr Base, i64 StrideBytes,
/// i32 Rows, i32 Cols, i32 ColMajor, i1 Mask)`. See `CoopMatLoadPattern`.
class CoopMatStorePattern : public mlir::SPIRVToLLVMConversion<
                                mlir::spirv::KHRCooperativeMatrixStoreOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::KHRCooperativeMatrixStoreOp Op,
                  OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto Mat = mlir::cast<mlir::spirv::CooperativeMatrixType>(
        Op.getObject().getType());
    mlir::Value Ptr = Adaptor.getPointer();
    if (!mlir::isa<mlir::LLVM::LLVMPointerType>(Ptr.getType()))
      return Rewriter.notifyMatchFailure(Op, "unsupported pointer");
    mlir::Type Pointee =
        mlir::cast<mlir::spirv::PointerType>(Op.getPointer().getType())
            .getPointeeType();
    mlir::Location Loc = Op.getLoc();
    mlir::Type I32 = Rewriter.getI32Type();
    mlir::Value StrideBytes =
        getStrideBytes(Rewriter, Loc, Adaptor.getStride(), Pointee);
    if (!usesWholeMatrixCall(Op.getPointer().getType())) {
      unsigned ElemSize = getByteSize(Mat.getElementType());
      for (auto [Idx, ElemPtr] : llvm::enumerate(getElementPointers(
               Rewriter, Loc, Ptr, Mat, Op.getMatrixLayout(), StrideBytes))) {
        mlir::Value Elem = mlir::LLVM::ExtractElementOp::create(
            Rewriter, Loc, Adaptor.getObject(),
            intConst(Rewriter, Loc, I32, Idx));
        mlir::LLVM::StoreOp::create(Rewriter, Loc, Elem, ElemPtr, ElemSize);
      }
      Rewriter.eraseOp(Op);
      return mlir::success();
    }
    mlir::Type VecTy = Adaptor.getObject().getType();
    llvm::SmallString<48> Name("feme.coopmat.store.");
    llvm::raw_svector_ostream OS(Name);
    appendTypeSuffix(OS, VecTy);
    OS << '.';
    appendTypeSuffix(OS, Ptr.getType());
    mlir::LLVM::LLVMFuncOp Func = getOrInsertFunc(
        Rewriter, Op, Name, mlir::LLVM::LLVMVoidType::get(getContext()),
        {VecTy, Ptr.getType(), Rewriter.getI64Type(), I32, I32, I32,
         Rewriter.getI1Type()},
        false);
    llvm::SmallVector<mlir::Value, 7> Args{Adaptor.getObject(), Ptr,
                                           StrideBytes};
    llvm::append_range(
        Args, getLayoutOperands(Rewriter, Loc, Mat, Op.getMatrixLayout()));
    Args.push_back(intConst(Rewriter, Loc, Rewriter.getI1Type(), 1));
    mlir::LLVM::CallOp::create(Rewriter, Loc, Func, Args);
    Rewriter.eraseOp(Op);
    return mlir::success();
  }
};

/// The `feme.cpu.rt.coopmat.muladd` component-type code for \p T.
std::optional<unsigned> getMulAddTypeCode(mlir::Type T) {
  if (T.isF16())
    return 0;
  if (T.isF32())
    return 1;
  if (T.isF64())
    return 2;
  if (mlir::isa<mlir::BFloat16Type>(T))
    return 3;
  if (mlir::isa<mlir::Float8E4M3FNType>(T))
    return 4;
  if (mlir::isa<mlir::Float8E5M2Type>(T))
    return 5;
  if (auto Int = mlir::dyn_cast<mlir::IntegerType>(T)) {
    switch (Int.getWidth()) {
    case 8:
      return 6;
    case 16:
      return 7;
    case 32:
      return 8;
    case 64:
      return 9;
    default:
      return std::nullopt;
    }
  }
  return std::nullopt;
}

class CoopMatMulAddPattern : public mlir::SPIRVToLLVMConversion<
                                 mlir::spirv::KHRCooperativeMatrixMulAddOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::KHRCooperativeMatrixMulAddOp Op,
                  OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto A =
        mlir::cast<mlir::spirv::CooperativeMatrixType>(Op.getA().getType());
    auto B =
        mlir::cast<mlir::spirv::CooperativeMatrixType>(Op.getB().getType());
    auto C =
        mlir::cast<mlir::spirv::CooperativeMatrixType>(Op.getC().getType());
    auto D = mlir::cast<mlir::spirv::CooperativeMatrixType>(Op.getType());
    unsigned TypeCodes = 0, Shift = 0;
    for (mlir::spirv::CooperativeMatrixType T : {A, B, C, D}) {
      std::optional<unsigned> Code = getMulAddTypeCode(T.getElementType());
      if (!Code)
        return Rewriter.notifyMatchFailure(Op, "unsupported component type");
      TypeCodes |= *Code << Shift;
      Shift += 4;
    }
    unsigned Flags = 0;
    if (std::optional<mlir::spirv::CooperativeMatrixOperandsKHR> Operands =
            Op.getMatrixOperands())
      Flags = static_cast<unsigned>(*Operands);
    mlir::Type ResTy = getTypeConverter()->convertType(D);
    if (!ResTy)
      return mlir::failure();

    mlir::Location Loc = Op.getLoc();
    mlir::MLIRContext *Ctx = Rewriter.getContext();
    auto PtrTy = mlir::LLVM::LLVMPointerType::get(Ctx);
    mlir::Type I32 = Rewriter.getI32Type();

    // Entry-block allocas, so a MulAdd in a loop does not grow the stack.
    auto Func = Op->getParentOfType<mlir::FunctionOpInterface>();
    llvm::SmallVector<mlir::Value, 4> Slots;
    {
      mlir::OpBuilder::InsertionGuard Guard(Rewriter);
      Rewriter.setInsertionPointToStart(&Func.getFunctionBody().front());
      mlir::Value One = intConst(Rewriter, Loc, I32, 1);
      for (mlir::Value V : {Adaptor.getA(), Adaptor.getB(), Adaptor.getC()})
        Slots.push_back(mlir::LLVM::AllocaOp::create(Rewriter, Loc, PtrTy,
                                                     V.getType(), One));
      Slots.push_back(
          mlir::LLVM::AllocaOp::create(Rewriter, Loc, PtrTy, ResTy, One));
      // Subgroup-shared scratch, like any other cooperative-matrix variable.
      mlir::LLVM::LLVMFuncOp Var = getOrInsertFunc(
          Rewriter, Op, "feme.coopmat.var", PtrTy, {PtrTy}, true);
      for (mlir::Value &Slot : Slots)
        Slot = mlir::LLVM::CallOp::create(Rewriter, Loc, Var, Slot).getResult();
    }
    mlir::LLVM::StoreOp::create(Rewriter, Loc, Adaptor.getA(), Slots[0]);
    mlir::LLVM::StoreOp::create(Rewriter, Loc, Adaptor.getB(), Slots[1]);
    mlir::LLVM::StoreOp::create(Rewriter, Loc, Adaptor.getC(), Slots[2]);
    mlir::LLVM::LLVMFuncOp Callee = getOrInsertFunc(
        Rewriter, Op, "feme.cpu.rt.coopmat.muladd",
        mlir::LLVM::LLVMVoidType::get(Ctx),
        {PtrTy, PtrTy, PtrTy, PtrTy, I32, I32, I32, I32, I32}, false);
    mlir::LLVM::CallOp::create(
        Rewriter, Loc, Callee,
        mlir::ValueRange{Slots[3], Slots[0], Slots[1], Slots[2],
                         intConst(Rewriter, Loc, I32, D.getRows()),
                         intConst(Rewriter, Loc, I32, D.getColumns()),
                         intConst(Rewriter, Loc, I32, A.getColumns()),
                         intConst(Rewriter, Loc, I32, TypeCodes),
                         intConst(Rewriter, Loc, I32, Flags)});
    Rewriter.replaceOpWithNewOp<mlir::LLVM::LoadOp>(Op, ResTy, Slots[3]);
    return mlir::success();
  }
};

/// A `spirv.CompositeConstruct` of a cooperative matrix from its one scalar
/// operand: every element of the matrix takes that value.
class CoopMatConstructPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::CompositeConstructOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::CompositeConstructOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    if (!mlir::isa<mlir::spirv::CooperativeMatrixType>(Op.getType()) ||
        Adaptor.getConstituents().size() != 1)
      return mlir::failure();
    mlir::Type ResTy = getTypeConverter()->convertType(Op.getType());
    if (!ResTy)
      return mlir::failure();
    Rewriter.replaceOp(
        Op, createSplat(Rewriter, Op, ResTy, Adaptor.getConstituents()[0]));
    return mlir::success();
  }

  /// `<N x T> feme.coopmat.splat.<sfx>(T Value)`: every element this
  /// invocation owns is its own \p Value.
  static mlir::Value createSplat(mlir::ConversionPatternRewriter &Rewriter,
                                 mlir::Operation *Op, mlir::Type ResTy,
                                 mlir::Value Value) {
    auto VecTy = mlir::cast<mlir::VectorType>(ResTy);
    llvm::SmallString<48> Name("feme.coopmat.splat.");
    llvm::raw_svector_ostream OS(Name);
    appendTypeSuffix(OS, VecTy);
    mlir::LLVM::LLVMFuncOp Func = getOrInsertFunc(
        Rewriter, Op, Name, VecTy, {VecTy.getElementType()}, true);
    return mlir::LLVM::CallOp::create(Rewriter, Op->getLoc(), Func,
                                      mlir::ValueRange{Value})
        .getResult();
  }
};

/// Splits \p Indices, a composite-extract/insert index path into \p Ty, at
/// the cooperative matrix it enters, if any: returns the number of indices
/// before the matrix's own element index, which must be the last.
std::optional<unsigned> findCoopMatIndex(mlir::Type Ty,
                                         llvm::ArrayRef<int64_t> Indices) {
  for (unsigned I = 0; I != Indices.size(); ++I) {
    if (mlir::isa<mlir::spirv::CooperativeMatrixType>(Ty))
      return I + 1 == Indices.size() ? std::optional<unsigned>(I)
                                     : std::nullopt;
    if (auto Arr = mlir::dyn_cast<mlir::spirv::ArrayType>(Ty))
      Ty = Arr.getElementType();
    else if (auto Struct = mlir::dyn_cast<mlir::spirv::StructType>(Ty))
      Ty = Struct.getElementType(Indices[I]);
    else
      return std::nullopt;
  }
  return std::nullopt;
}

llvm::SmallVector<int64_t> getIndices(mlir::ArrayAttr Attr) {
  llvm::SmallVector<int64_t> Indices;
  for (mlir::Attribute A : Attr)
    Indices.push_back(mlir::cast<mlir::IntegerAttr>(A).getInt());
  return Indices;
}

/// `T feme.coopmat.extract.<sfx>(<N x T> Mat, i32 Index)`: this
/// invocation's element \p Index.
mlir::Value createExtract(mlir::ConversionPatternRewriter &Rewriter,
                          mlir::Operation *Op, mlir::Value Mat,
                          mlir::Value Index) {
  auto VecTy = mlir::cast<mlir::VectorType>(Mat.getType());
  llvm::SmallString<48> Name("feme.coopmat.extract.");
  llvm::raw_svector_ostream OS(Name);
  appendTypeSuffix(OS, VecTy);
  mlir::LLVM::LLVMFuncOp Func =
      getOrInsertFunc(Rewriter, Op, Name, VecTy.getElementType(),
                      {VecTy, Rewriter.getI32Type()}, true);
  return mlir::LLVM::CallOp::create(Rewriter, Op->getLoc(), Func,
                                    mlir::ValueRange{Mat, Index})
      .getResult();
}

/// `<N x T> feme.coopmat.insert.<sfx>(<N x T> Mat, T Value, i32 Index)`.
mlir::Value createInsert(mlir::ConversionPatternRewriter &Rewriter,
                         mlir::Operation *Op, mlir::Value Mat,
                         mlir::Value Value, mlir::Value Index) {
  auto VecTy = mlir::cast<mlir::VectorType>(Mat.getType());
  llvm::SmallString<48> Name("feme.coopmat.insert.");
  llvm::raw_svector_ostream OS(Name);
  appendTypeSuffix(OS, VecTy);
  mlir::LLVM::LLVMFuncOp Func = getOrInsertFunc(
      Rewriter, Op, Name, VecTy,
      {VecTy, VecTy.getElementType(), Rewriter.getI32Type()}, true);
  return mlir::LLVM::CallOp::create(Rewriter, Op->getLoc(), Func,
                                    mlir::ValueRange{Mat, Value, Index})
      .getResult();
}

class CoopMatExtractPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::CompositeExtractOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::CompositeExtractOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    llvm::SmallVector<int64_t> Indices = getIndices(Op.getIndices());
    std::optional<unsigned> Split =
        findCoopMatIndex(Op.getComposite().getType(), Indices);
    if (!Split)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    mlir::Value Mat = Adaptor.getComposite();
    if (*Split)
      Mat = mlir::LLVM::ExtractValueOp::create(
          Rewriter, Loc, Mat, llvm::ArrayRef(Indices).take_front(*Split));
    mlir::Value Index =
        intConst(Rewriter, Loc, Rewriter.getI32Type(), Indices.back());
    Rewriter.replaceOp(Op, createExtract(Rewriter, Op, Mat, Index));
    return mlir::success();
  }
};

class CoopMatInsertPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::CompositeInsertOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::CompositeInsertOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    llvm::SmallVector<int64_t> Indices = getIndices(Op.getIndices());
    std::optional<unsigned> Split =
        findCoopMatIndex(Op.getComposite().getType(), Indices);
    if (!Split)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    llvm::ArrayRef<int64_t> Prefix = llvm::ArrayRef(Indices).take_front(*Split);
    mlir::Value Composite = Adaptor.getComposite();
    mlir::Value Mat = Prefix.empty() ? Composite
                                     : mlir::LLVM::ExtractValueOp::create(
                                           Rewriter, Loc, Composite, Prefix)
                                           .getResult();
    mlir::Value Index =
        intConst(Rewriter, Loc, Rewriter.getI32Type(), Indices.back());
    mlir::Value NewMat =
        createInsert(Rewriter, Op, Mat, Adaptor.getObject(), Index);
    if (Prefix.empty())
      Rewriter.replaceOp(Op, NewMat);
    else
      Rewriter.replaceOpWithNewOp<mlir::LLVM::InsertValueOp>(Op, Composite,
                                                             NewMat, Prefix);
    return mlir::success();
  }
};

/// A `spirv.AccessChain` whose last index selects an element of a
/// cooperative matrix: `ptr feme.coopmat.elemptr.p<AS>(ptr Mat, i32 Index,
/// i32 ElemSize)`, this invocation's own element's address.
class CoopMatAccessChainPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::AccessChainOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::AccessChainOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto BasePtrTy =
        mlir::cast<mlir::spirv::PointerType>(Op.getBasePtr().getType());
    mlir::Type Ty = BasePtrTy.getPointeeType();
    mlir::ValueRange Indices = Op.getIndices();
    std::optional<unsigned> Split;
    for (unsigned I = 0; I != Indices.size(); ++I) {
      if (auto Mat = mlir::dyn_cast<mlir::spirv::CooperativeMatrixType>(Ty)) {
        if (I + 1 != Indices.size())
          return mlir::failure();
        Split = I;
        break;
      }
      if (auto Arr = mlir::dyn_cast<mlir::spirv::ArrayType>(Ty)) {
        Ty = Arr.getElementType();
      } else if (auto Struct = mlir::dyn_cast<mlir::spirv::StructType>(Ty)) {
        auto Cst = Indices[I].getDefiningOp<mlir::spirv::ConstantOp>();
        if (!Cst)
          return mlir::failure();
        Ty = Struct.getElementType(mlir::cast<mlir::IntegerAttr>(Cst.getValue())
                                       .getValue()
                                       .getZExtValue());
      } else {
        return mlir::failure();
      }
    }
    if (!Split)
      return mlir::failure();
    auto Mat = mlir::cast<mlir::spirv::CooperativeMatrixType>(Ty);
    mlir::Value Base = Adaptor.getBasePtr();
    auto PtrTy = mlir::dyn_cast<mlir::LLVM::LLVMPointerType>(Base.getType());
    if (!PtrTy)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    if (*Split) {
      mlir::Type PointeeTy =
          getTypeConverter()->convertType(BasePtrTy.getPointeeType());
      if (!PointeeTy)
        return mlir::failure();
      llvm::SmallVector<mlir::LLVM::GEPArg> Args{0};
      for (unsigned I = 0; I != *Split; ++I) {
        if (auto Cst = Indices[I].getDefiningOp<mlir::spirv::ConstantOp>())
          Args.push_back(
              static_cast<int32_t>(mlir::cast<mlir::IntegerAttr>(Cst.getValue())
                                       .getValue()
                                       .getZExtValue()));
        else
          Args.push_back(Adaptor.getIndices()[I]);
      }
      Base = mlir::LLVM::GEPOp::create(Rewriter, Loc, PtrTy, PointeeTy, Base,
                                       Args);
    }
    mlir::Value Index = toI32(Rewriter, Loc, Adaptor.getIndices()[*Split]);
    llvm::SmallString<32> Name("feme.coopmat.elemptr.");
    llvm::raw_svector_ostream OS(Name);
    appendTypeSuffix(OS, PtrTy);
    mlir::Type I32 = Rewriter.getI32Type();
    mlir::LLVM::LLVMFuncOp Func =
        getOrInsertFunc(Rewriter, Op, Name, PtrTy, {PtrTy, I32, I32}, true);
    Rewriter.replaceOpWithNewOp<mlir::LLVM::CallOp>(
        Op, Func,
        mlir::ValueRange{
            Base, Index,
            intConst(Rewriter, Loc, I32, getByteSize(Mat.getElementType()))});
    return mlir::success();
  }
};

/// `spirv.MatrixTimesScalar` on a cooperative matrix: element-wise multiply
/// by the splatted scalar.
class CoopMatTimesScalarPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::MatrixTimesScalarOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::MatrixTimesScalarOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto Mat = mlir::dyn_cast<mlir::spirv::CooperativeMatrixType>(Op.getType());
    if (!Mat)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    mlir::Value M = Adaptor.getMatrix();
    mlir::Value S = CoopMatConstructPattern::createSplat(
        Rewriter, Op, M.getType(), Adaptor.getScalar());
    mlir::Type Elem = Mat.getElementType();
    if (std::optional<NarrowFormat> F = getNarrowFormat(Elem)) {
      mlir::Value L = decodeToF32(Rewriter, Loc, M, *F);
      mlir::Value R = decodeToF32(Rewriter, Loc, S, *F);
      mlir::Type F64 = withElement(L.getType(), Rewriter.getF64Type());
      mlir::Value Prod = mlir::LLVM::FMulOp::create(
          Rewriter, Loc, mlir::LLVM::FPExtOp::create(Rewriter, Loc, F64, L),
          mlir::LLVM::FPExtOp::create(Rewriter, Loc, F64, R));
      Rewriter.replaceOp(Op, encodeFromFloat(Rewriter, Loc, Prod, *F, false));
    } else if (mlir::isa<mlir::IntegerType>(Elem)) {
      Rewriter.replaceOpWithNewOp<mlir::LLVM::MulOp>(Op, M, S);
    } else {
      Rewriter.replaceOpWithNewOp<mlir::LLVM::FMulOp>(Op, M, S);
    }
    return mlir::success();
  }
};

bool containsCoopMat(mlir::Type Ty) {
  if (mlir::isa<mlir::spirv::CooperativeMatrixType>(Ty))
    return true;
  if (auto Arr = mlir::dyn_cast<mlir::spirv::ArrayType>(Ty))
    return containsCoopMat(Arr.getElementType());
  if (auto Struct = mlir::dyn_cast<mlir::spirv::StructType>(Ty))
    return llvm::any_of(Struct.getElementTypes(), containsCoopMat);
  return false;
}

/// A `Function`-storage `spirv.Variable` holding cooperative matrices: an
/// `alloca` wrapped in `ptr feme.coopmat.var(ptr)`. The variable holds
/// wave-uniform values, so it must be one allocation shared by the subgroup,
/// not the per-lane copy SIMDize gives an ordinary local that is written
/// under a mask; the marker lets WaveUniformity and SIMDize recognize it.
class CoopMatVariablePattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::VariableOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::VariableOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto PtrTy = mlir::cast<mlir::spirv::PointerType>(Op.getType());
    if (PtrTy.getStorageClass() != mlir::spirv::StorageClass::Function ||
        !containsCoopMat(PtrTy.getPointeeType()))
      return mlir::failure();
    mlir::Type DstType = getTypeConverter()->convertType(PtrTy);
    mlir::Type ElementType =
        getTypeConverter()->convertType(PtrTy.getPointeeType());
    if (!DstType || !ElementType)
      return Rewriter.notifyMatchFailure(Op, "type conversion failed");
    mlir::Location Loc = Op.getLoc();
    mlir::Value Size =
        mlir::LLVM::ConstantOp::create(Rewriter, Loc, Rewriter.getI32Type(), 1);
    mlir::Value Allocated =
        mlir::LLVM::AllocaOp::create(Rewriter, Loc, DstType, ElementType, Size);
    mlir::LLVM::LLVMFuncOp Func = getOrInsertFunc(
        Rewriter, Op, "feme.coopmat.var", DstType, {DstType}, true);
    mlir::Value Marked =
        mlir::LLVM::CallOp::create(Rewriter, Loc, Func, Allocated).getResult();
    if (mlir::Value Init = Adaptor.getInitializer())
      mlir::LLVM::StoreOp::create(Rewriter, Loc, Init, Marked);
    Rewriter.replaceOp(Op, Marked);
    return mlir::success();
  }
};

/// `spirv.mlir.addressof` of a `Private` variable holding cooperative
/// matrices: wrapped in `feme.coopmat.var` like `CoopMatVariablePattern`,
/// since LocalizePrivateGlobals later turns the global into an `alloca`.
class CoopMatAddressOfPattern
    : public mlir::SPIRVToLLVMConversion<mlir::spirv::AddressOfOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::AddressOfOp Op, OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto PtrTy =
        mlir::cast<mlir::spirv::PointerType>(Op.getPointer().getType());
    if (PtrTy.getStorageClass() != mlir::spirv::StorageClass::Private ||
        !containsCoopMat(PtrTy.getPointeeType()))
      return mlir::failure();
    mlir::Type DstType = getTypeConverter()->convertType(PtrTy);
    if (!DstType)
      return Rewriter.notifyMatchFailure(Op, "type conversion failed");
    mlir::Location Loc = Op.getLoc();
    mlir::Value Addr = mlir::LLVM::AddressOfOp::create(Rewriter, Loc, DstType,
                                                       Op.getVariable());
    mlir::LLVM::LLVMFuncOp Func = getOrInsertFunc(
        Rewriter, Op, "feme.coopmat.var", DstType, {DstType}, true);
    Rewriter.replaceOp(
        Op, mlir::LLVM::CallOp::create(Rewriter, Loc, Func, Addr).getResult());
    return mlir::success();
  }
};

} // namespace

//===----------------------------------------------------------------------===//
// SPV_EXT_cooperative_matrix_maintenance1 patterns
//===----------------------------------------------------------------------===//

namespace {

/// The name of the `CooperativeMatrixTransposeEXT` decoration's attribute.
constexpr llvm::StringLiteral TransposeAttrName =
    "cooperative_matrix_transpose_ext";

/// `OpCooperativeMatrixConvertUseEXT`: the identity on the row-major
/// vector, or a transposing shuffle with `CooperativeMatrixTransposeEXT`.
class CoopMatConvertUsePattern
    : public mlir::SPIRVToLLVMConversion<
          mlir::spirv::EXTCooperativeMatrixConvertUseOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::EXTCooperativeMatrixConvertUseOp Op,
                  OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    mlir::Value Mat = Adaptor.getMatrix();
    if (!Op->hasAttr(TransposeAttrName)) {
      Rewriter.replaceOp(Op, Mat);
      return mlir::success();
    }
    auto Src = mlir::cast<mlir::spirv::CooperativeMatrixType>(
        Op.getMatrix().getType());
    unsigned Rows = Src.getRows();
    unsigned Columns = Src.getColumns();
    // Result element (R, C) is source element (C, R); the result has `Rows`
    // columns.
    llvm::SmallVector<int32_t> Mask(Rows * Columns);
    for (unsigned R = 0; R != Columns; ++R)
      for (unsigned C = 0; C != Rows; ++C)
        Mask[R * Rows + C] = C * Columns + R;
    Rewriter.replaceOpWithNewOp<mlir::LLVM::ShuffleVectorOp>(Op, Mat, Mat,
                                                             Mask);
    return mlir::success();
  }
};

/// `OpCooperativeMatrixGetCoordinateEXT`: the (row, column) of this
/// invocation's element `Index`, i.e. of vector element
/// `Index * SubgroupSize + SubgroupLocalInvocationId`.
class CoopMatGetCoordinatePattern
    : public mlir::SPIRVToLLVMConversion<
          mlir::spirv::EXTCooperativeMatrixGetCoordinateOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::EXTCooperativeMatrixGetCoordinateOp Op,
                  OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto Mat = mlir::cast<mlir::spirv::CooperativeMatrixType>(
        Op.getMatrix().getType());
    mlir::Location Loc = Op.getLoc();
    mlir::Type I32 = Rewriter.getI32Type();
    mlir::Value Index = toI32(Rewriter, Loc, Adaptor.getIndex());
    mlir::Value Width = getSubgroupSize(Rewriter, Loc);
    mlir::Value Lane = getSubgroupLocalId(Rewriter, Loc);
    mlir::Value Flat = mlir::LLVM::AddOp::create(
        Rewriter, Loc, mlir::LLVM::MulOp::create(Rewriter, Loc, Index, Width),
        Lane);
    mlir::Value Columns = intConst(Rewriter, Loc, I32, Mat.getColumns());
    mlir::Value Row = mlir::LLVM::UDivOp::create(Rewriter, Loc, Flat, Columns);
    mlir::Value Column =
        mlir::LLVM::URemOp::create(Rewriter, Loc, Flat, Columns);
    mlir::Type ResTy = mlir::VectorType::get({2}, I32);
    mlir::Value Result = mlir::LLVM::PoisonOp::create(Rewriter, Loc, ResTy);
    Result = mlir::LLVM::InsertElementOp::create(
        Rewriter, Loc, Result, Row, intConst(Rewriter, Loc, I32, 0));
    Result = mlir::LLVM::InsertElementOp::create(
        Rewriter, Loc, Result, Column, intConst(Rewriter, Loc, I32, 1));
    Rewriter.replaceOp(Op, Result);
    return mlir::success();
  }
};

/// `OpCooperativeMatrixReduceEXT`: the whole matrix is a uniform value, so
/// the reduction runs uniformly over its elements, calling the combine
/// function (inlined later, like every non-entry function).
///
/// Every mode reduces G groups of K source elements, where member k of group
/// g is element Base(g) + Offset(k), with
///   Base(g) = (g / GroupDiv) * GroupRowStride + (g % GroupDiv) *
///   GroupColStride Offset(k) = (k / MemberDiv) * Columns + (k % MemberDiv)
/// (a row is 1 x Columns members; a column Rows x 1; 2x2 a 2 x 2 block; the
/// whole matrix Rows x Columns). Groups are combined pairwise, in place: level
/// s (1, 2, 4, ...) combines member k with member k + s for every k that is a
/// multiple of 2s. A tree keeps the rounding error of narrow float sums (bf16
/// over a 48x48 matrix) growing with log2 K instead of linearly, and the order
/// is implementation-defined. Each level is a loop rather than unrolled: a
/// 48x48 matrix has thousands of elements, and the optimizer turns unrolled
/// extracts into whole-vector shuffles that X86 instruction selection cannot
/// finish. The loops work on scalar elements of an entry-block copy of the
/// matrix and write the result to a second one, loaded whole at the end:
/// X86 lowers each dynamic extract or insert of a vector this wide through
/// its own stack temporary of the whole vector, which overflowed the stack.
class CoopMatReducePattern : public mlir::SPIRVToLLVMConversion<
                                 mlir::spirv::EXTCooperativeMatrixReduceOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::EXTCooperativeMatrixReduceOp Op,
                  OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto Src = mlir::cast<mlir::spirv::CooperativeMatrixType>(
        Op.getMatrix().getType());
    auto Dst = mlir::cast<mlir::spirv::CooperativeMatrixType>(Op.getType());
    auto ResTy = mlir::dyn_cast_or_null<mlir::VectorType>(
        getTypeConverter()->convertType(Dst));
    if (!ResTy)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    mlir::Type I32 = Rewriter.getI32Type();
    mlir::Type ElemTy = ResTy.getElementType();
    mlir::Value Mat = Adaptor.getMatrix();
    mlir::Type MatTy = Mat.getType();
    unsigned Rows = Src.getRows();
    unsigned Columns = Src.getColumns();
    unsigned DstRows = Dst.getRows();
    unsigned DstColumns = Dst.getColumns();

    mlir::spirv::CooperativeMatrixReduceEXT Mode = Op.getReduce();
    using Reduce = mlir::spirv::CooperativeMatrixReduceEXT;
    bool Row = mlir::spirv::bitEnumContainsAll(Mode, Reduce::Row);
    bool Column = mlir::spirv::bitEnumContainsAll(Mode, Reduce::Column);
    bool TwoByTwo = mlir::spirv::bitEnumContainsAll(Mode, Reduce::Reduce2x2);

    // Groups, members per group, the Base/Offset strides above, and which
    // group destination element (r, c) holds: r * DstGroupRow + c *
    // DstGroupCol.
    unsigned Groups, Members, GroupDiv, GroupRowStride, GroupColStride,
        MemberDiv, DstGroupRow, DstGroupCol;
    if (TwoByTwo) {
      Groups = DstRows * DstColumns;
      Members = 4;
      GroupDiv = DstColumns;
      GroupRowStride = 2 * Columns;
      GroupColStride = 2;
      MemberDiv = 2;
      DstGroupRow = DstColumns;
      DstGroupCol = 1;
    } else if (Row && Column) {
      Groups = 1;
      Members = Rows * Columns;
      GroupDiv = 1;
      GroupRowStride = GroupColStride = 0;
      MemberDiv = Columns;
      DstGroupRow = DstGroupCol = 0;
    } else if (Row) {
      Groups = Rows;
      Members = Columns;
      GroupDiv = 1;
      GroupRowStride = Columns;
      GroupColStride = 0;
      MemberDiv = Columns;
      DstGroupRow = 1;
      DstGroupCol = 0;
    } else {
      Groups = Columns;
      Members = Rows;
      GroupDiv = Columns;
      GroupRowStride = 0;
      GroupColStride = 1;
      MemberDiv = 1;
      DstGroupRow = 0;
      DstGroupCol = 1;
    }

    auto Const = [&](unsigned V) { return intConst(Rewriter, Loc, I32, V); };
    auto Add = [&](mlir::Value L, mlir::Value R) -> mlir::Value {
      return mlir::LLVM::AddOp::create(Rewriter, Loc, L, R);
    };
    auto MulC = [&](mlir::Value L, unsigned R) -> mlir::Value {
      return mlir::LLVM::MulOp::create(Rewriter, Loc, L, Const(R));
    };
    auto DivC = [&](mlir::Value L, unsigned R) -> mlir::Value {
      return mlir::LLVM::UDivOp::create(Rewriter, Loc, L, Const(R));
    };
    auto RemC = [&](mlir::Value L, unsigned R) -> mlir::Value {
      return mlir::LLVM::URemOp::create(Rewriter, Loc, L, Const(R));
    };
    auto Base = [&](mlir::Value G) {
      return Add(MulC(DivC(G, GroupDiv), GroupRowStride),
                 MulC(RemC(G, GroupDiv), GroupColStride));
    };
    auto Offset = [&](mlir::Value K) {
      return Add(MulC(DivC(K, MemberDiv), Columns), RemC(K, MemberDiv));
    };

    // Emits `for (I = 0; I < End; I += Step)` with the body built (possibly
    // with nested loops) by `Body`, and leaves the rewriter after the loop.
    auto Loop = [&](unsigned End, unsigned Step,
                    llvm::function_ref<void(mlir::Value)> Body) {
      mlir::Block *Entry = Rewriter.getInsertionBlock();
      mlir::Block *Exit =
          Rewriter.splitBlock(Entry, Rewriter.getInsertionPoint());
      mlir::Block *Header = Rewriter.createBlock(Exit, {I32}, {Loc});
      mlir::Block *BodyBlock = Rewriter.createBlock(Exit);
      Rewriter.setInsertionPointToEnd(Entry);
      mlir::LLVM::BrOp::create(Rewriter, Loc, mlir::ValueRange{Const(0)},
                               Header);
      Rewriter.setInsertionPointToEnd(Header);
      mlir::Value I = Header->getArgument(0);
      mlir::Value InRange = mlir::LLVM::ICmpOp::create(
          Rewriter, Loc, mlir::LLVM::ICmpPredicate::ult, I, Const(End));
      mlir::LLVM::CondBrOp::create(Rewriter, Loc, InRange, BodyBlock, Exit);
      Rewriter.setInsertionPointToEnd(BodyBlock);
      Body(I);
      mlir::LLVM::BrOp::create(Rewriter, Loc,
                               mlir::ValueRange{Add(I, Const(Step))}, Header);
      Rewriter.setInsertionPointToStart(Exit);
    };

    auto PtrTy = mlir::LLVM::LLVMPointerType::get(Rewriter.getContext());
    mlir::Value Work, Out;
    {
      mlir::OpBuilder::InsertionGuard Guard(Rewriter);
      auto Func = Op->getParentOfType<mlir::FunctionOpInterface>();
      Rewriter.setInsertionPointToStart(&Func.getFunctionBody().front());
      mlir::Value One = Const(1);
      Work = mlir::LLVM::AllocaOp::create(Rewriter, Loc, PtrTy, MatTy, One);
      Out = mlir::LLVM::AllocaOp::create(Rewriter, Loc, PtrTy, ResTy, One);
    }
    mlir::LLVM::StoreOp::create(Rewriter, Loc, Mat, Work);
    auto ElementPtr = [&](mlir::Value Base, mlir::Value Index) -> mlir::Value {
      return mlir::LLVM::GEPOp::create(Rewriter, Loc, PtrTy, ElemTy, Base,
                                       mlir::ValueRange{Index});
    };
    for (unsigned Stride = 1; Stride < Members; Stride *= 2) {
      Loop(Groups, 1, [&](mlir::Value G) {
        mlir::Value GroupBase = Base(G);
        Loop(Members - Stride, 2 * Stride, [&](mlir::Value K) {
          mlir::Value To = ElementPtr(Work, Add(GroupBase, Offset(K)));
          mlir::Value From =
              ElementPtr(Work, Add(GroupBase, Offset(Add(K, Const(Stride)))));
          mlir::Value L = mlir::LLVM::LoadOp::create(Rewriter, Loc, ElemTy, To);
          mlir::Value R =
              mlir::LLVM::LoadOp::create(Rewriter, Loc, ElemTy, From);
          mlir::Value Combined =
              mlir::LLVM::CallOp::create(Rewriter, Loc, mlir::TypeRange{ElemTy},
                                         Op.getCombineFuncAttr(),
                                         mlir::ValueRange{L, R})
                  .getResult();
          mlir::LLVM::StoreOp::create(Rewriter, Loc, Combined, To);
        });
      });
    }

    Loop(DstRows * DstColumns, 1, [&](mlir::Value J) {
      mlir::Value G = Add(MulC(DivC(J, DstColumns), DstGroupRow),
                          MulC(RemC(J, DstColumns), DstGroupCol));
      mlir::Value E = mlir::LLVM::LoadOp::create(Rewriter, Loc, ElemTy,
                                                 ElementPtr(Work, Base(G)));
      mlir::LLVM::StoreOp::create(Rewriter, Loc, E, ElementPtr(Out, J));
    });
    Rewriter.replaceOp(Op,
                       mlir::LLVM::LoadOp::create(Rewriter, Loc, ResTy, Out));
    return mlir::success();
  }
};

/// `OpCooperativeMatrixPerElementOpEXT`: a loop over this invocation's
/// `Length` elements, calling the function with each element's row, column
/// and value (and the matching element of every cooperative-matrix operand)
/// and inserting the result. The loop runs per invocation rather than over
/// the whole uniform matrix because the extra operands may differ between
/// invocations.
class CoopMatPerElementPattern
    : public mlir::SPIRVToLLVMConversion<
          mlir::spirv::EXTCooperativeMatrixPerElementOpOp> {
public:
  using SPIRVToLLVMConversion::SPIRVToLLVMConversion;

  mlir::LogicalResult
  matchAndRewrite(mlir::spirv::EXTCooperativeMatrixPerElementOpOp Op,
                  OpAdaptor Adaptor,
                  mlir::ConversionPatternRewriter &Rewriter) const override {
    auto Mat = mlir::cast<mlir::spirv::CooperativeMatrixType>(Op.getType());
    auto VecTy = mlir::dyn_cast_or_null<mlir::VectorType>(
        getTypeConverter()->convertType(Mat));
    if (!VecTy)
      return mlir::failure();
    mlir::Location Loc = Op.getLoc();
    mlir::Type I32 = Rewriter.getI32Type();
    mlir::Value Matrix = Adaptor.getMatrix();
    mlir::Value Width = getSubgroupSize(Rewriter, Loc);
    mlir::Value Lane = getSubgroupLocalId(Rewriter, Loc);
    mlir::Value Length = mlir::LLVM::UDivOp::create(
        Rewriter, Loc,
        intConst(Rewriter, Loc, I32, Mat.getRows() * Mat.getColumns()), Width);

    mlir::Block *Entry = Rewriter.getInsertionBlock();
    mlir::Block *Exit =
        Rewriter.splitBlock(Entry, Rewriter.getInsertionPoint());
    mlir::Block *Header = Rewriter.createBlock(Exit, {I32, VecTy}, {Loc, Loc});
    mlir::Block *Body = Rewriter.createBlock(Exit);

    Rewriter.setInsertionPointToEnd(Entry);
    mlir::LLVM::BrOp::create(
        Rewriter, Loc,
        mlir::ValueRange{intConst(Rewriter, Loc, I32, 0), Matrix}, Header);

    Rewriter.setInsertionPointToEnd(Header);
    mlir::Value I = Header->getArgument(0);
    mlir::Value Acc = Header->getArgument(1);
    mlir::Value InRange = mlir::LLVM::ICmpOp::create(
        Rewriter, Loc, mlir::LLVM::ICmpPredicate::ult, I, Length);
    mlir::LLVM::CondBrOp::create(Rewriter, Loc, InRange, Body, Exit);

    Rewriter.setInsertionPointToEnd(Body);
    mlir::Value Flat = mlir::LLVM::AddOp::create(
        Rewriter, Loc, mlir::LLVM::MulOp::create(Rewriter, Loc, I, Width),
        Lane);
    mlir::Value Columns = intConst(Rewriter, Loc, I32, Mat.getColumns());
    llvm::SmallVector<mlir::Value> Args{
        mlir::LLVM::UDivOp::create(Rewriter, Loc, Flat, Columns),
        mlir::LLVM::URemOp::create(Rewriter, Loc, Flat, Columns),
        createExtract(Rewriter, Op, Matrix, I)};
    for (auto [Original, Converted] :
         llvm::zip_equal(Op.getArguments(), Adaptor.getArguments())) {
      if (mlir::isa<mlir::spirv::CooperativeMatrixType>(Original.getType()))
        Args.push_back(createExtract(Rewriter, Op, Converted, I));
      else
        Args.push_back(Converted);
    }
    mlir::Value Value =
        mlir::LLVM::CallOp::create(Rewriter, Loc,
                                   mlir::TypeRange{VecTy.getElementType()},
                                   Op.getFuncAttr(), Args)
            .getResult();
    mlir::Value NewAcc = createInsert(Rewriter, Op, Acc, Value, I);
    mlir::Value Next = mlir::LLVM::AddOp::create(
        Rewriter, Loc, I, intConst(Rewriter, Loc, I32, 1));
    mlir::LLVM::BrOp::create(Rewriter, Loc, mlir::ValueRange{Next, NewAcc},
                             Header);

    Rewriter.replaceOp(Op, Acc);
    return mlir::success();
  }
};

} // namespace

void feme::spirv::splitCooperativeMatrixTransposes(
    mlir::spirv::ModuleOp Module) {
  llvm::SmallVector<mlir::Operation *> Transposes;
  Module.walk([&](mlir::Operation *Op) {
    if (Op->hasAttr(TransposeAttrName) &&
        !mlir::isa<mlir::spirv::EXTCooperativeMatrixConvertUseOp>(Op) &&
        Op->getNumOperands() == 1 && Op->getNumResults() == 1)
      Transposes.push_back(Op);
  });
  for (mlir::Operation *Op : Transposes) {
    auto Src = mlir::dyn_cast<mlir::spirv::CooperativeMatrixType>(
        Op->getOperand(0).getType());
    auto Dst = mlir::dyn_cast<mlir::spirv::CooperativeMatrixType>(
        Op->getResult(0).getType());
    if (!Src || !Dst)
      continue;
    // Convert without changing the use (or shape), then transpose into the
    // result's use.
    auto Mid = mlir::spirv::CooperativeMatrixType::get(
        Dst.getElementType(), Src.getRows(), Src.getColumns(), Src.getScope(),
        Src.getUse());
    mlir::OpBuilder B(Op->getContext());
    B.setInsertionPointAfter(Op);
    auto Transpose = mlir::spirv::EXTCooperativeMatrixConvertUseOp::create(
        B, Op->getLoc(), Dst, Op->getResult(0));
    Op->getResult(0).replaceAllUsesExcept(Transpose.getResult(), Transpose);
    Op->getResult(0).setType(Mid);
    Transpose->setAttr(TransposeAttrName, Op->getAttr(TransposeAttrName));
    Op->removeAttr(TransposeAttrName);
  }
}

void feme::spirv::populateCooperativeMatrixTypeConversions(
    mlir::LLVMTypeConverter &TypeConverter) {
  TypeConverter.addConversion([](mlir::BFloat16Type Type) -> mlir::Type {
    return mlir::IntegerType::get(Type.getContext(), 16);
  });
  // `vector<N x bf16>` is LLVM-compatible, so LLVMTypeConverter's pass-through
  // conversion would otherwise keep it rather than converting its elements.
  TypeConverter.addConversion(
      [](mlir::VectorType Type) -> std::optional<mlir::Type> {
        if (!mlir::isa<mlir::BFloat16Type>(Type.getElementType()))
          return std::nullopt;
        return mlir::VectorType::get(
            Type.getShape(), mlir::IntegerType::get(Type.getContext(), 16));
      });
  TypeConverter.addConversion(
      [&TypeConverter](mlir::spirv::CooperativeMatrixType Type)
          -> std::optional<mlir::Type> {
        mlir::Type Elem = TypeConverter.convertType(Type.getElementType());
        if (!Elem)
          return std::nullopt;
        return mlir::VectorType::get(
            {static_cast<int64_t>(Type.getRows()) * Type.getColumns()}, Elem);
      });
}

void feme::spirv::populateCooperativeMatrixPatterns(
    const mlir::LLVMTypeConverter &TypeConverter,
    mlir::RewritePatternSet &Patterns) {
  Patterns.add<
      NarrowConstantPattern,
      NarrowBinaryPattern<mlir::spirv::FAddOp, mlir::LLVM::FAddOp>,
      NarrowBinaryPattern<mlir::spirv::FSubOp, mlir::LLVM::FSubOp>,
      NarrowBinaryPattern<mlir::spirv::FMulOp, mlir::LLVM::FMulOp>,
      NarrowBinaryPattern<mlir::spirv::FDivOp, mlir::LLVM::FDivOp>,
      NarrowNegatePattern, NarrowFConvertPattern,
      CoopMatIntConvertPattern<mlir::spirv::SConvertOp, mlir::LLVM::SExtOp>,
      CoopMatIntConvertPattern<mlir::spirv::UConvertOp, mlir::LLVM::ZExtOp>,
      NarrowIToFPattern<mlir::spirv::ConvertSToFOp, mlir::LLVM::SIToFPOp>,
      NarrowIToFPattern<mlir::spirv::ConvertUToFOp, mlir::LLVM::UIToFPOp>,
      NarrowDotPattern, CoopMatLengthPattern, CoopMatLoadPattern,
      CoopMatStorePattern, CoopMatMulAddPattern, CoopMatConstructPattern,
      CoopMatExtractPattern, CoopMatInsertPattern, CoopMatAccessChainPattern,
      CoopMatTimesScalarPattern, CoopMatVariablePattern,
      CoopMatAddressOfPattern, CoopMatConvertUsePattern,
      CoopMatGetCoordinatePattern, CoopMatReducePattern,
      CoopMatPerElementPattern>(Patterns.getContext(), TypeConverter,
                                CoopMatBenefit);
  Patterns.add<FToIPattern<mlir::spirv::ConvertFToSOp>>(
      Patterns.getContext(), TypeConverter, CoopMatBenefit, "llvm.fptosi.sat");
  Patterns.add<FToIPattern<mlir::spirv::ConvertFToUOp>>(
      Patterns.getContext(), TypeConverter, CoopMatBenefit, "llvm.fptoui.sat");
}
