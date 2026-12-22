//===- LinAlgOps.h - Raised SM 6.10 linear-algebra calls --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `feme::dxil::OpRaisingPass` raises each SM 6.10 linear-algebra DXIL op
// (opcodes 322-342) to a `feme.linalg.<op><overload>` call: the same
// operands without the opcode, each `%dx.types.Handle` operand replaced by
// the `target("dx.RawBuffer", ...)` handle it was created from, and the
// `%dx.types.LinAlgMatrix*` matrix values left as they are. `<op>` is
// `getLinAlgOpName`'s name for the opcode and `<overload>` the DXIL
// function's overload suffix (e.g. `.mC9M8N8U2S1.f32`).
//
// `feme::cpu::ResourceLoweringPass` then replaces the handle operand with
// the resource heap, its descriptor count and the descriptor index, and
// appends `.res` to the callee name; `feme::cpu::LinAlgLoweringPass`
// lowers the rest (see LinAlgLowering.h).
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_DXIL_LINALGOPS_H
#define FEME_TRANSFORMS_DXIL_LINALGOPS_H

#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <iterator>
#include <optional>

namespace feme::dxil {

inline constexpr unsigned FirstLinAlgOpcode = 322;
inline constexpr unsigned LastLinAlgOpcode = 342;

inline constexpr llvm::StringLiteral RaisedLinAlgPrefix = "feme.linalg.";
inline constexpr llvm::StringLiteral RaisedLinAlgResourceSuffix = ".res";

namespace detail {
struct LinAlgOpInfo {
  llvm::StringLiteral Name;
  /// Operands after the opcode.
  unsigned NumOperands;
  /// The `%dx.types.Handle` operand's index after the opcode, or -1.
  int HandleOperand;
};

inline constexpr LinAlgOpInfo LinAlgOps[] = {
    {"mma", 3, -1},                // 322 MatrixMultiplyAccumulate
    {"fill", 2, -1},               // 323 FillMatrix
    {"copy_convert", 2, -1},       // 324 CopyConvertMatrix
    {"load_desc", 5, 0},           // 325 MatrixLoadFromDescriptor
    {"load_mem", 4, -1},           // 326 MatrixLoadFromMemory
    {"length", 1, -1},             // 327 MatrixLength
    {"coord", 2, -1},              // 328 MatrixGetCoordinate
    {"get", 2, -1},                // 329 MatrixGetElement
    {"set", 3, -1},                // 330 MatrixSetElement
    {"store_desc", 6, 1},          // 331 MatrixStoreToDescriptor
    {"store_mem", 5, -1},          // 332 MatrixStoreToMemory
    {"accumulator_layout", 0, -1}, // 333 MatrixQueryAccumulatorLayout
    {"mul", 2, -1},                // 334 MatrixMultiply
    {"accumulate", 2, -1},         // 335 MatrixAccumulate
    {"matvec", 4, -1},             // 336 MatVecMul
    {"matvec_add", 5, -1},         // 337 MatVecMulAdd
    {"accum_desc", 6, 1},          // 338 MatrixAccumulateToDescriptor
    {"accum_mem", 5, -1},          // 339 MatrixAccumulateToMemory
    {"outer", 3, -1},              // 340 MatrixOuterProduct
    {"convert", 3, -1},            // 341 Convert
    {"vec_accum", 4, 0},           // 342 VectorAccumulateToDescriptor
};
static_assert(std::size(LinAlgOps) == LastLinAlgOpcode - FirstLinAlgOpcode + 1);
} // namespace detail

inline bool isLinAlgOpcode(uint64_t Opcode) {
  return Opcode >= FirstLinAlgOpcode && Opcode <= LastLinAlgOpcode;
}

/// The raised name of linear-algebra \p Opcode (e.g. "mma").
inline llvm::StringRef getLinAlgOpName(unsigned Opcode) {
  return detail::LinAlgOps[Opcode - FirstLinAlgOpcode].Name;
}

/// The number of operands \p Opcode's DXIL call has after the opcode.
inline unsigned getLinAlgOperandCount(unsigned Opcode) {
  return detail::LinAlgOps[Opcode - FirstLinAlgOpcode].NumOperands;
}

/// The index (after the opcode) of \p Opcode's resource handle operand.
inline std::optional<unsigned> getLinAlgHandleOperand(unsigned Opcode) {
  int Index = detail::LinAlgOps[Opcode - FirstLinAlgOpcode].HandleOperand;
  if (Index < 0)
    return std::nullopt;
  return static_cast<unsigned>(Index);
}

/// The opcode of the raised `feme.linalg.*` call to \p CalleeName.
inline std::optional<unsigned> matchRaisedLinAlgOp(llvm::StringRef CalleeName) {
  if (!CalleeName.consume_front(RaisedLinAlgPrefix))
    return std::nullopt;
  llvm::StringRef Name = CalleeName.take_until([](char C) { return C == '.'; });
  for (unsigned Op = FirstLinAlgOpcode; Op <= LastLinAlgOpcode; ++Op)
    if (getLinAlgOpName(Op) == Name)
      return Op;
  return std::nullopt;
}

} // namespace feme::dxil

#endif // FEME_TRANSFORMS_DXIL_LINALGOPS_H
