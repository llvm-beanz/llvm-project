//===- CooperativeMatrixOps.cpp - MLIR SPIR-V Cooperative Matrix Ops  -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Defines the Cooperative Matrix operations in the SPIR-V dialect.
//
//===----------------------------------------------------------------------===//

#include "SPIRVParsingUtils.h"
#include "mlir/Dialect/SPIRV/IR/SPIRVAttributes.h"
#include "mlir/Dialect/SPIRV/IR/SPIRVEnums.h"
#include "mlir/Dialect/SPIRV/IR/SPIRVOps.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"

using namespace mlir::spirv::AttrNames;

namespace mlir::spirv {

static LogicalResult
verifyCoopMatrixAccess(Operation *op, Type pointer, Type coopMatrix,
                       spirv::MemoryAccessAttr memoryOperand,
                       IntegerAttr alignment) {
  auto pointerType = cast<PointerType>(pointer);
  Type pointeeType = pointerType.getPointeeType();
  if (!isa<ScalarType, VectorType>(pointeeType)) {
    return op->emitOpError(
               "Pointer must point to a scalar or vector type but provided ")
           << pointeeType;
  }

  if (memoryOperand) {
    spirv::MemoryAccess operandSet = memoryOperand.getValue();

    if (isa<spirv::KHRCooperativeMatrixLoadOp>(op) &&
        spirv::bitEnumContainsAll(operandSet,
                                  spirv::MemoryAccess::MakePointerAvailable)) {
      return op->emitOpError(
          "not compatible with memory operand 'MakePointerAvailable'");
    }

    if (isa<spirv::KHRCooperativeMatrixStoreOp>(op) &&
        spirv::bitEnumContainsAll(operandSet,
                                  spirv::MemoryAccess::MakePointerVisible)) {
      return op->emitOpError(
          "not compatible with memory operand 'MakePointerVisible'");
    }

    // TODO: Need to check that NonPrivatePointer is set for MakePointer*. See
    // #145485.

    if (spirv::bitEnumContainsAll(operandSet, spirv::MemoryAccess::Aligned) &&
        !alignment) {
      return op->emitOpError("missing value for the 'Aligned' memory operand");
    }

    if (!spirv::bitEnumContainsAll(operandSet, spirv::MemoryAccess::Aligned) &&
        alignment) {
      return op->emitOpError(
          "found alignment attribute for non-'Aligned' memory operand");
    }
  }

  // TODO: Verify the memory object behind the pointer:
  // > If the Shader capability was declared, Pointer must point into an array
  // > and any ArrayStride decoration on Pointer is ignored.

  return success();
}

//===----------------------------------------------------------------------===//
// spirv.KHR.CooperativeMatrixLoad
//===----------------------------------------------------------------------===//

LogicalResult KHRCooperativeMatrixLoadOp::verify() {
  return verifyCoopMatrixAccess(*this, getPointer().getType(),
                                getResult().getType(), getMemoryOperandAttr(),
                                getAlignmentAttr());
}

//===----------------------------------------------------------------------===//
// spirv.KHR.CooperativeMatrixStore
//===----------------------------------------------------------------------===//

LogicalResult KHRCooperativeMatrixStoreOp::verify() {
  return verifyCoopMatrixAccess(*this, getPointer().getType(),
                                getObject().getType(), getMemoryOperandAttr(),
                                getAlignmentAttr());
}

//===----------------------------------------------------------------------===//
// spirv.KHR.CooperativeMatrixMulAdd
//===----------------------------------------------------------------------===//

LogicalResult KHRCooperativeMatrixMulAddOp::verify() {
  auto typeA = cast<spirv::CooperativeMatrixType>(getA().getType());
  auto typeB = cast<spirv::CooperativeMatrixType>(getB().getType());
  auto typeC = cast<spirv::CooperativeMatrixType>(getC().getType());

  // Check element types. ODS enforces that `type(c) == type(result)`, so no
  // need to check it here.

  // Check the 'use' part of the type against the operands and the result.
  if (typeA.getUse() != CooperativeMatrixUseKHR::MatrixA)
    return emitOpError("operand #0 must be of use 'MatrixA'");
  if (typeB.getUse() != CooperativeMatrixUseKHR::MatrixB)
    return emitOpError("operand #1 must be of use 'MatrixB'");
  if (typeC.getUse() != CooperativeMatrixUseKHR::MatrixAcc)
    return emitOpError("operand #2 must be of use 'MatrixAcc'");

  // Check the 'scope' part of the type.
  if (!llvm::all_equal({typeA.getScope(), typeB.getScope(), typeC.getScope()}))
    return emitOpError("matrix scope mismatch");

  // Check dimension sizes. We expect 'MxK * KxN + MxN -> MxN'.
  if (typeA.getRows() != typeC.getRows())
    return emitOpError("matrix size mismatch on dimension 'M'");
  if (typeB.getColumns() != typeC.getColumns())
    return emitOpError("matrix size mismatch on dimension 'N'");
  if (typeA.getColumns() != typeB.getRows())
    return emitOpError("matrix size mismatch on dimension 'K'");

  // The spec does not restrict the element types:
  //  > A, B, C, and Result Type need not necessarily have the same component
  //  > type, this is defined by the client API.

  // Check that if Cooperative Matrix Operands are provided, the element type
  // is integer.
  if (getMatrixOperands()) {
    Type elementTypes[] = {typeA.getElementType(), typeB.getElementType(),
                           typeC.getElementType()};
    if (!llvm::all_of(elementTypes, llvm::IsaPred<IntegerType>)) {
      return emitOpError("Matrix Operands require all matrix element types to "
                         "be Integer Types");
    }
  }

  // Any further requirements need to be checked against VCE.
  return success();
}

//===----------------------------------------------------------------------===//
// spirv.EXT.CooperativeMatrixConvertUse
//===----------------------------------------------------------------------===//

LogicalResult EXTCooperativeMatrixConvertUseOp::verify() {
  auto srcType = cast<spirv::CooperativeMatrixType>(getMatrix().getType());
  auto dstType = cast<spirv::CooperativeMatrixType>(getType());

  if (srcType.getScope() != dstType.getScope())
    return emitOpError("matrix scope mismatch");

  Type srcElem = srcType.getElementType();
  Type dstElem = dstType.getElementType();
  if (srcElem != dstElem) {
    auto srcInt = dyn_cast<IntegerType>(srcElem);
    auto dstInt = dyn_cast<IntegerType>(dstElem);
    if (!srcInt || !dstInt || srcInt.getWidth() != dstInt.getWidth())
      return emitOpError("component types must match or be integers that "
                         "differ only in signedness");
  }

  bool srcIsAcc = srcType.getUse() == CooperativeMatrixUseKHR::MatrixAcc;
  bool dstIsAcc = dstType.getUse() == CooperativeMatrixUseKHR::MatrixAcc;
  if (srcIsAcc == dstIsAcc)
    return emitOpError("must convert between 'MatrixAcc' and 'MatrixA' or "
                       "'MatrixB'");

  std::string transposeAttr = llvm::convertToSnakeFromCamelCase(
      stringifyDecoration(Decoration::CooperativeMatrixTransposeEXT));
  bool transpose = (*this)->hasAttr(transposeAttr);
  unsigned rows = transpose ? dstType.getColumns() : dstType.getRows();
  unsigned columns = transpose ? dstType.getRows() : dstType.getColumns();
  if (srcType.getRows() != rows || srcType.getColumns() != columns)
    return emitOpError("matrix size mismatch");
  return success();
}

//===----------------------------------------------------------------------===//
// spirv.EXT.CooperativeMatrixReduce
//===----------------------------------------------------------------------===//

LogicalResult EXTCooperativeMatrixReduceOp::verify() {
  auto srcType = cast<spirv::CooperativeMatrixType>(getMatrix().getType());
  auto dstType = cast<spirv::CooperativeMatrixType>(getType());

  if (srcType.getElementType() != dstType.getElementType())
    return emitOpError("component type mismatch");
  if (srcType.getUse() != CooperativeMatrixUseKHR::MatrixAcc ||
      dstType.getUse() != CooperativeMatrixUseKHR::MatrixAcc)
    return emitOpError("matrices must be of use 'MatrixAcc'");
  if (srcType.getScope() != dstType.getScope())
    return emitOpError("matrix scope mismatch");

  CooperativeMatrixReduceEXT reduce = getReduce();
  bool row = bitEnumContainsAll(reduce, CooperativeMatrixReduceEXT::Row);
  bool column = bitEnumContainsAll(reduce, CooperativeMatrixReduceEXT::Column);
  bool twoByTwo =
      bitEnumContainsAll(reduce, CooperativeMatrixReduceEXT::Reduce2x2);
  if (twoByTwo) {
    if (row || column)
      return emitOpError("'Reduce2x2' cannot be combined with 'Row' or "
                         "'Column'");
    if (srcType.getRows() != 2 * dstType.getRows() ||
        srcType.getColumns() != 2 * dstType.getColumns())
      return emitOpError("'Reduce2x2' result dimensions must be half of the "
                         "matrix dimensions");
    return success();
  }
  if (!row && !column)
    return emitOpError("reduce mode must include 'Row', 'Column' or "
                       "'Reduce2x2'");
  if (row && !column && srcType.getRows() != dstType.getRows())
    return emitOpError("'Row' reduction must preserve the number of rows");
  if (column && !row && srcType.getColumns() != dstType.getColumns())
    return emitOpError("'Column' reduction must preserve the number of "
                       "columns");
  return success();
}

LogicalResult EXTCooperativeMatrixReduceOp::verifySymbolUses(
    SymbolTableCollection &symbolTable) {
  auto funcOp = symbolTable.lookupNearestSymbolFrom<spirv::FuncOp>(
      *this, getCombineFuncAttr());
  if (!funcOp)
    return emitOpError("function '")
           << getCombineFunc() << "' not found in nearest symbol table";
  Type elemType = cast<spirv::CooperativeMatrixType>(getMatrix().getType())
                      .getElementType();
  FunctionType funcType = funcOp.getFunctionType();
  if (funcType.getNumInputs() != 2 || funcType.getNumResults() != 1 ||
      funcType.getInput(0) != elemType || funcType.getInput(1) != elemType ||
      funcType.getResult(0) != elemType)
    return emitOpError("combine function must take two parameters and "
                       "return a value of the matrix component type ")
           << elemType;
  return success();
}

//===----------------------------------------------------------------------===//
// spirv.EXT.CooperativeMatrixPerElementOp
//===----------------------------------------------------------------------===//

LogicalResult EXTCooperativeMatrixPerElementOpOp::verifySymbolUses(
    SymbolTableCollection &symbolTable) {
  auto funcOp =
      symbolTable.lookupNearestSymbolFrom<spirv::FuncOp>(*this, getFuncAttr());
  if (!funcOp)
    return emitOpError("function '")
           << getFunc() << "' not found in nearest symbol table";
  auto matrixType = cast<spirv::CooperativeMatrixType>(getMatrix().getType());
  Type elemType = matrixType.getElementType();
  FunctionType funcType = funcOp.getFunctionType();
  OperandRange operands = getArguments();
  if (funcType.getNumResults() != 1 || funcType.getResult(0) != elemType)
    return emitOpError("function must return the matrix component type ")
           << elemType;
  if (funcType.getNumInputs() != 3 + operands.size())
    return emitOpError("function must take ")
           << 3 + operands.size() << " parameters";
  auto isInt32 = [](Type type) { return type.isInteger(32); };
  if (!isInt32(funcType.getInput(0)) || !isInt32(funcType.getInput(1)))
    return emitOpError("function's first two parameters must be 32-bit "
                       "integers");
  if (funcType.getInput(2) != elemType)
    return emitOpError("function's third parameter must be the matrix "
                       "component type ")
           << elemType;
  for (auto [index, operand] : llvm::enumerate(operands)) {
    Type paramType = funcType.getInput(3 + index);
    Type operandType = operand.getType();
    if (operandType == matrixType)
      operandType = elemType;
    if (operandType != paramType)
      return emitOpError("operand #")
             << index << " does not match function parameter type "
             << paramType;
  }
  return success();
}
} // namespace mlir::spirv
