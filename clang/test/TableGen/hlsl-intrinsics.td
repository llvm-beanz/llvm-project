// RUN: clang-tblgen -gen-hlsl-alias-intrinsics -I%p/../../include %s | FileCheck %s --check-prefix=ALIAS
// RUN: clang-tblgen -gen-hlsl-inline-intrinsics -I%p/../../include %s | FileCheck %s --check-prefix=INLINE

include "clang/Basic/HLSLIntrinsics.td"

// Independently deduced parameters normalize once, then call a typed builtin
// alias. The alias prevents default argument promotions at the builtin boundary.
def test_01_numeric : HLSLThreeArgBuiltin<"numericfunc", "__builtin_numeric"> {
  let VaryingTypes = AllNumericTypes;
  let VaryingLongVector = 1;
}

// ALIAS: using test_01_numeric_types = element_type_set<float
// ALIAS: #ifdef __HLSL_ENABLE_16_BIT
// ALIAS: , int16_t
// ALIAS: #endif
// ALIAS: template <typename T>
// ALIAS-NEXT: _HLSL_BUILTIN_ALIAS(__builtin_numeric)
// ALIAS-NEXT: T test_01_numeric_builtin(T, T, T);
// ALIAS-LABEL: // numericfunc overloads
// ALIAS-NEXT: template <typename T0, typename T1, typename T2>
// ALIAS: mismatched vector/scalar lowering for numericfunc
// ALIAS: implicit conversion truncates vector argument
// ALIAS: implicit conversion truncates matrix argument
// ALIAS: constexpr __detail::intrinsic_result_t<__detail::test_01_numeric_types, __detail::intrinsic_shapes<true, 28, 65535, true>, T0, T1, T2> numericfunc(T0 p0, T1 p1, T2 p2) {
// ALIAS-NEXT: return __detail::test_01_numeric_builtin(
// ALIAS-NOT: numericfunc(

// Scalar reductions and fixed parameters do not acquire the varying shape.
def test_02_reduction : HLSLBuiltin<"reduce", "__builtin_reduce"> {
  let Args = [Varying, Varying, UIntTy];
  let ReturnType = VaryingElemType;
  let VaryingTypes = [FloatTy];
  let VaryingScalar = 1;
  let VaryingVecSizes = [3];
}

// ALIAS: __detail::elem_type_t<T> test_02_reduction_builtin(T, T, uint);
// ALIAS-LABEL: // reduce overloads
// ALIAS-NEXT: template <typename T0, typename T1>
// ALIAS: constexpr __detail::elem_type_t<__detail::intrinsic_result_t<__detail::test_02_reduction_types, __detail::intrinsic_shapes<true, 8, 0, false>, T0, T1>> reduce(T0 p0, T1 p1, uint p2)

def test_03_shape_return : HLSLOneArgBuiltin<"predicate", "__builtin_predicate"> {
  let VaryingTypes = [FloatTy];
  let ReturnType = VaryingShape<BoolTy>;
}

// ALIAS: __detail::rebind_t<T, bool> test_03_shape_return_builtin(T);
// ALIAS-LABEL: // predicate overloads
// ALIAS: constexpr __detail::rebind_t<__detail::intrinsic_result_t<
// ALIAS-SAME: >, bool> predicate(T0 p0)

// Shape-only inputs do not participate in element-domain validation.
def test_04_shape_arg : HLSLTwoArgBuiltin<"shapeonly", "__builtin_shapeonly"> {
  let Args = [Varying, VaryingShape<UIntTy>];
  let VaryingTypes = [FloatTy];
  let StrictTypes = 1;
}

// ALIAS: using test_04_shape_arg_types = strict_element_type_set<float>;
// ALIAS: T test_04_shape_arg_builtin(T, __detail::rebind_t<T, uint>);
// ALIAS-LABEL: // shapeonly overloads
// ALIAS: intrinsic_shapes<true, 28, 65535, false>, T0, __detail::shape_argument<T1>> shapeonly(T0 p0, T1 p1)

def test_05_fixed_return : HLSLOneArgBuiltin<"fixedreturn", "__builtin_fixedreturn"> {
  let VaryingTypes = [BoolTy];
  let ReturnType = BoolTy;
}

// ALIAS: bool test_05_fixed_return_builtin(T);
// ALIAS-LABEL: // fixedreturn overloads
// ALIAS: constexpr __detail::fixed_type_t<__detail::intrinsic_result_t<
// ALIAS-SAME: >, bool> fixedreturn(T0 p0)

def test_06_void_return : HLSLOneArgBuiltin<"voidreturn", "__builtin_voidreturn"> {
  let VaryingTypes = [FloatTy];
  let ReturnType = VoidTy;
}

// ALIAS: void test_06_void_return_builtin(T);
// ALIAS-LABEL: // voidreturn overloads
// ALIAS-NOT: constexpr
// ALIAS: inline __detail::fixed_type_t<__detail::intrinsic_result_t<
// ALIAS-SAME: >, void> voidreturn(T0 p0)

// Literal bodies get normalized locals with the requested parameter names.
def test_07_body : HLSLBuiltin<"bodyfunc"> {
  let Args = [Varying, IntTy];
  let ReturnType = VaryingVector<4>;
  let VaryingTypes = [HalfTy, FloatTy];
  let VaryingScalar = 1;
  let Body = "return (vector<__detail::elem_type_t<__decltype(V)>, 4>)V;";
  let ParamNames = ["V", "Count"];
  let IsConstexpr = 1;
}

// ALIAS: using test_07_body_types = element_type_set<float, half>;
// ALIAS-LABEL: // bodyfunc overloads
// ALIAS: constexpr vector<__detail::elem_type_t<__detail::intrinsic_result_t<
// ALIAS-SAME: >>, 4> bodyfunc(T0 __arg0, int __arg1);
// INLINE-LABEL: bodyfunc(T0 __arg0, int __arg1) {
// INLINE-NEXT: __detail::intrinsic_result_t<
// INLINE-SAME: > V = (
// INLINE-NEXT: int Count = (int)__arg1;
// INLINE-NEXT: return (vector<__detail::elem_type_t<__decltype(V)>, 4>)V;
// INLINE-NEXT: }

// Element-only inputs contribute their element, but not their shape.
def test_08_detail : HLSLDetail<"detailfunc", "detail_impl"> {
  let Args = [Varying, Varying, VaryingElemType];
  let ReturnType = Varying;
  let VaryingTypes = [FloatTy];
  let VaryingScalar = 1;
  let VaryingVecSizes = [2];
  let ParamNames = ["A", "B", "C"];
}

// ALIAS-LABEL: // detailfunc overloads
// ALIAS-NEXT: template <typename T0, typename T1, typename T2>
// ALIAS: implicit conversion turns vector to scalar
// ALIAS: implicit conversion turns matrix to scalar
// ALIAS: intrinsic_shapes<true, 4, 0, false>, T0, T1, __detail::elem_type_t<T2>> detailfunc(T0 A, T1 B, T2 C);
// INLINE: inline __detail::intrinsic_result_t<
// INLINE-SAME: > detailfunc(T0 A, T1 B, T2 C) {
// INLINE-NEXT: return __detail::detail_impl(
// INLINE-SAME: (__detail::elem_type_t<
// INLINE-NEXT: }

def test_09_long_vectors : HLSLOneArgBuiltin<"longvec", "__builtin_longvec"> {
  let VaryingTypes = [IntTy];
  let VaryingScalar = 0;
  let VaryingVecSizes = [4];
  let VaryingMatDims = [];
  let VaryingLongVector = 1;
  let Availability = SM6_0;
  let IsConvergent = 1;
  let Stages = [Pixel, Compute];
}

// ALIAS-LABEL: // longvec overloads
// ALIAS-NEXT: template <typename T0>
// ALIAS-NEXT: _HLSL_AVAILABILITY_STAGE(shadermodel, 6.0, pixel)
// ALIAS-NEXT: _HLSL_AVAILABILITY_STAGE(shadermodel, 6.0, compute)
// ALIAS: __attribute__((convergent)) constexpr
// ALIAS-SAME: intrinsic_shapes<false, 16, 0, true>, T0> longvec(T0 p0)

// Fixed signatures retain ordinary declarations and precision availability.
def test_10_fixed_half : HLSLBuiltin<"fixedhalf", "__builtin_fixedhalf"> {
  let Args = [VectorType<HalfTy, 2>, FloatTy];
  let ReturnType = FloatTy;
  let Availability = SM6_0;
}

// ALIAS-LABEL: // fixedhalf overloads
// ALIAS-NEXT: _HLSL_16BIT_AVAILABILITY(shadermodel, 6.2, 6.0)
// ALIAS-NEXT: _HLSL_BUILTIN_ALIAS(__builtin_fixedhalf)
// ALIAS-NEXT: float fixedhalf(half2, float);

def test_11_fixed_int16 : HLSLBuiltin<"fixedint16", "__builtin_fixedint16"> {
  let Args = [Int16Ty];
  let ReturnType = Int16Ty;
}

// ALIAS-LABEL: // fixedint16 overloads
// ALIAS-NEXT: #ifdef __HLSL_ENABLE_16_BIT
// ALIAS-NEXT: _HLSL_AVAILABILITY(shadermodel, 6.2)
// ALIAS-NEXT: _HLSL_BUILTIN_ALIAS(__builtin_fixedint16)
// ALIAS-NEXT: int16_t fixedint16(int16_t);
// ALIAS-NEXT: #endif

def test_12_availability : HLSLBuiltin<"available", "__builtin_available"> {
  let Args = [HalfTy];
  let ReturnType = HalfTy;
  let Availability = SM6_4;
  let Stages = [Pixel];
}

// ALIAS-LABEL: // available overloads
// ALIAS-NEXT: _HLSL_AVAILABILITY_STAGE(shadermodel, 6.4, pixel)
// ALIAS-NEXT: _HLSL_BUILTIN_ALIAS(__builtin_available)
// ALIAS-NEXT: half available(half);

def test_13_void : HLSLBuiltin<"barrier", "__builtin_barrier"> {
  let IsConvergent = 1;
  let Doc = [{Synchronizes execution.
All participating lanes must reach this operation.}];
}

// ALIAS: /// Synchronizes execution.
// ALIAS-NEXT: /// All participating lanes must reach this operation.
// ALIAS-NEXT: // barrier overloads
// ALIAS-NEXT: _HLSL_BUILTIN_ALIAS(__builtin_barrier)
// ALIAS-NEXT: __attribute__((convergent)) void barrier();

def test_14_stage_only : HLSLBuiltin<"stageonly", "__builtin_stageonly"> {
  let Stages = [Pixel];
}

// ALIAS-LABEL: // stageonly overloads
// ALIAS-NEXT: _HLSL_AVAILABILITY_STAGE(shadermodel, 0.0, pixel)
// ALIAS-NEXT: _HLSL_BUILTIN_ALIAS(__builtin_stageonly)
// ALIAS-NEXT: void stageonly();

def test_15_scalar_arg : HLSLBuiltin<"scalararg", "__builtin_scalararg"> {
  let Args = [VaryingElemType];
  let ReturnType = Varying;
  let VaryingTypes = [FloatTy];
  let VaryingScalar = 1;
}

// ALIAS: T test_15_scalar_arg_builtin(__detail::elem_type_t<T>);
// ALIAS-LABEL: // scalararg overloads
// ALIAS: implicit conversion turns vector to scalar
// ALIAS: intrinsic_shapes<true, 0, 0, false>, __detail::elem_type_t<T0>> scalararg(T0 p0)
// ALIAS-NEXT: return __detail::test_15_scalar_arg_builtin<__detail::intrinsic_result_t<

// Mixed-scalar diagnostics are independent of the function name and do not
// require separate overloads.
def test_16_mixed_scalars : HLSLTwoArgBuiltin<"mixedscalar", "__builtin_mixed"> {
  let VaryingTypes = AllNumericTypes;
  let DeprecatedScalarTypes = [FloatTy, IntTy];
}

// ALIAS-LABEL: // mixedscalar overloads
// ALIAS-NEXT: template <typename T0, typename T1>
// ALIAS-NEXT: __attribute__((diagnose_if(__detail::is_same<T0, float>::value && __detail::is_same<T1, int>::value, "In 202x mismatched float/int lowering for mixedscalar is deprecated. Explicitly cast parameters.", "warning", "deprecated-declarations")))
// ALIAS-NEXT: __attribute__((diagnose_if(__detail::is_same<T0, int>::value && __detail::is_same<T1, float>::value, "In 202x mismatched int/float lowering for mixedscalar is deprecated. Explicitly cast parameters.", "warning", "deprecated-declarations")))
// ALIAS: mixedscalar(T0 p0, T1 p1)
// ALIAS-NEXT: return __detail::test_16_mixed_scalars_builtin(
// ALIAS-NOT: mixedscalar(
