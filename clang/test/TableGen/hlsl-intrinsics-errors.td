// RUN: split-file %s %t
// RUN: not clang-tblgen -gen-hlsl-alias-intrinsics -I%p/../../include %t/signature.td 2>&1 | FileCheck %s --check-prefix=SIGNATURE
// RUN: not clang-tblgen -gen-hlsl-alias-intrinsics -I%p/../../include %t/arguments.td 2>&1 | FileCheck %s --check-prefix=ARGUMENTS
// RUN: not clang-tblgen -gen-hlsl-alias-intrinsics -I%p/../../include %t/vectors.td 2>&1 | FileCheck %s --check-prefix=VECTORS
// RUN: not clang-tblgen -gen-hlsl-alias-intrinsics -I%p/../../include %t/matrices.td 2>&1 | FileCheck %s --check-prefix=MATRICES
// RUN: not clang-tblgen -gen-hlsl-alias-intrinsics -I%p/../../include %t/diagnostics.td 2>&1 | FileCheck %s --check-prefix=DIAGNOSTICS

// SIGNATURE: error: a varying signature requires an element type set
// ARGUMENTS: error: a numeric template requires varying arguments
// VECTORS: error: numeric template vector sizes must be between 1 and 4
// MATRICES: error: numeric template matrix sizes must be between 1 and 4
// DIAGNOSTICS: error: mixed-scalar diagnostics require two varying arguments

//--- signature.td
include "clang/Basic/HLSLIntrinsics.td"
def bad_signature : HLSLTwoArgBuiltin<"bad", "__builtin_bad">;

//--- arguments.td
include "clang/Basic/HLSLIntrinsics.td"
def bad_arguments : HLSLBuiltin<"bad", "__builtin_bad"> {
  let VaryingTypes = [FloatTy];
}

//--- vectors.td
include "clang/Basic/HLSLIntrinsics.td"
def bad_vectors : HLSLOneArgBuiltin<"bad", "__builtin_bad"> {
  let VaryingTypes = [FloatTy];
  let VaryingVecSizes = [5];
}

//--- matrices.td
include "clang/Basic/HLSLIntrinsics.td"
def bad_matrices : HLSLOneArgBuiltin<"bad", "__builtin_bad"> {
  let VaryingTypes = [FloatTy];
  let VaryingMatDims = [MatDim<5, 2>];
}

//--- diagnostics.td
include "clang/Basic/HLSLIntrinsics.td"
def bad_diagnostics : HLSLTwoArgBuiltin<"bad", "__builtin_bad"> {
  let Args = [Varying, UIntTy];
  let VaryingTypes = [FloatTy];
  let DeprecatedScalarTypes = [FloatTy, IntTy];
}
