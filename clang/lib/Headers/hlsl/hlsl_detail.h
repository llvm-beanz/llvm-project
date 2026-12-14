//===----- hlsl_detail.h - HLSL definitions for intrinsics ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef _HLSL_HLSL_DETAILS_H_
#define _HLSL_HLSL_DETAILS_H_

namespace hlsl {

namespace __detail {

constexpr double Pi = 3.14159265358979323846L;

template <typename T, typename U> struct is_same {
  static const bool value = false;
};

template <typename T> struct is_same<T, T> {
  static const bool value = true;
};

template <bool B, typename T> struct enable_if {};

template <typename T> struct enable_if<true, T> {
  using Type = T;
};

template <bool B, class T = void>
using enable_if_t = typename enable_if<B, T>::Type;

template <typename T> struct type_identity {
  using Type = T;
};

template <typename T> using type_identity_t = typename type_identity<T>::Type;

template <typename...> using void_t = void;
// Retain the normalization dependency even for fixed return types.
template <typename, typename T> struct fixed_type : type_identity<T> {};
template <typename Check, typename T>
using fixed_type_t = typename fixed_type<Check, T>::Type;

template <typename T> struct is_arithmetic {
  static const bool Value = __is_arithmetic(T);
};

template <typename T> struct elem_type {
  using Type = T;
};
template <typename T, int N> struct elem_type<vector<T, N>> {
  using Type = T;
};
template <typename T, int R, int C> struct elem_type<matrix<T, R, C>> {
  using Type = T;
};
template <typename T> using elem_type_t = typename elem_type<T>::Type;

// These parameters constrain the shape, but not the common element type.
template <typename T> struct shape_argument {};
template <typename T>
struct elem_type<shape_argument<T>> : type_identity<bool> {};

template <bool B, typename T, typename U> struct conditional {
  using Type = T;
};
template <typename T, typename U> struct conditional<false, T, U> {
  using Type = U;
};
template <bool B, typename T, typename U>
using conditional_t = typename conditional<B, T, U>::Type;

template <typename T, typename... Types> struct is_one_of;
template <typename T> struct is_one_of<T> {
  static const bool value = false;
};
template <typename T, typename First, typename... Rest>
struct is_one_of<T, First, Rest...> {
  static const bool value =
      is_same<T, First>::value || is_one_of<T, Rest...>::value;
};

// The first element is the fallback, not an overload-ranking preference.
template <typename First, typename... Rest> struct element_type_set {
  static const bool Strict = false;
  template <typename T> using contains = is_one_of<T, First, Rest...>;
  template <typename T>
  using select = conditional_t<contains<T>::value, T, First>;
};

template <typename First, typename... Rest>
struct strict_element_type_set : element_type_set<First, Rest...> {
  static const bool Strict = true;
  template <typename T>
  using select = enable_if_t<is_one_of<T, First, Rest...>::value, T>;
};

template <typename T> struct shape {
  static const int Kind = 0;
  static const int Rows = 1;
  static const int Cols = 1;
  template <typename E> using rebind = E;
};
template <typename T, int N> struct shape<vector<T, N>> {
  static const int Kind = 1;
  static const int Rows = 1;
  static const int Cols = N;
  template <typename E> using rebind = vector<E, N>;
};
template <typename T, int R, int C> struct shape<matrix<T, R, C>> {
  static const int Kind = 2;
  static const int Rows = R;
  static const int Cols = C;
  template <typename E> using rebind = matrix<E, R, C>;
};
template <typename T> struct shape<shape_argument<T>> : shape<T> {};
template <typename T, typename E>
using rebind_t = typename shape<T>::template rebind<E>;

template <bool Scalar, unsigned Vectors, unsigned Matrices, bool LongVectors>
struct intrinsic_shapes {
  static const bool HasMatrices = Matrices != 0;
  static const bool HasLongVectors = LongVectors;
  static const int FixedVector = Scalar || Matrices != 0 || LongVectors ? 0
                                 : Vectors == (1 << 2)                  ? 2
                                 : Vectors == (1 << 3)                  ? 3
                                 : Vectors == (1 << 4)                  ? 4
                                                                        : 0;

  template <typename T> struct match {
    using S = shape<T>;
    static const bool Valid =
        S::Kind == 0 ? Scalar || FixedVector != 0
        : S::Kind == 1
            ? (FixedVector != 0
                   ? S::Cols >= FixedVector
                   : (S::Cols <= 4 && (Vectors & (1 << S::Cols))) ||
                         (S::Cols == 1 && Scalar && Vectors != 0) ||
                         (S::Cols > 4 && LongVectors))
            : (Matrices & (1 << ((S::Rows - 1) * 4 + S::Cols - 1))) != 0;
    using Type =
        conditional_t<FixedVector != 0,
                      vector<elem_type_t<T>, FixedVector ? FixedVector : 1>, T>;
  };
};

template <typename T> struct unsigned_type : type_identity<T> {};
template <> struct unsigned_type<int> : type_identity<uint> {};
template <> struct unsigned_type<int64_t> : type_identity<uint64_t> {};
#ifdef __HLSL_ENABLE_16_BIT
template <> struct unsigned_type<int16_t> : type_identity<uint16_t> {};
#endif

template <typename T, typename U> struct common_element {
  using Arithmetic = __decltype((T)0 + (U)0);
  // DXC preserves bool until domain selection, and makes mixed integer
  // computations unsigned even when the signed operand is wider.
  using Numeric =
      conditional_t<__is_unsigned(T) || __is_unsigned(U),
                    typename unsigned_type<Arithmetic>::Type, Arithmetic>;
  using Type = conditional_t<
      is_same<T, U>::value, T,
      conditional_t<is_same<T, bool>::value, U,
                    conditional_t<is_same<U, bool>::value, T, Numeric>>>;
};

template <typename T, int Kind, int R, int C> struct shaped_type;
template <typename T, int R, int C>
struct shaped_type<T, 0, R, C> : type_identity<T> {};
template <typename T, int R, int C>
struct shaped_type<T, 1, R, C> : type_identity<vector<T, C>> {};
template <typename T, int R, int C>
struct shaped_type<T, 2, R, C> : type_identity<matrix<T, R, C>> {};

template <typename... Args> struct common_type;
template <typename T> struct common_type<T> : type_identity<T> {};
template <typename T, typename U, typename... Rest>
struct common_type<T, U, Rest...> {
  using TS = shape<T>;
  using US = shape<U>;
  static const int Kind = TS::Kind > US::Kind ? TS::Kind : US::Kind;
  static const int Rows = TS::Kind == 0         ? US::Rows
                          : US::Kind == 0       ? TS::Rows
                          : TS::Rows < US::Rows ? TS::Rows
                                                : US::Rows;
  static const int Cols = TS::Kind == 0         ? US::Cols
                          : US::Kind == 0       ? TS::Cols
                          : TS::Cols < US::Cols ? TS::Cols
                                                : US::Cols;
  using Element = typename common_element<elem_type_t<T>, elem_type_t<U>>::Type;
  using Combined = typename shaped_type<Element, Kind, Rows, Cols>::Type;
  using Type = typename common_type<Combined, Rest...>::Type;
};

template <typename T> struct numeric_argument {
  static const bool Valid = __is_arithmetic(elem_type_t<T>);
};
template <typename T>
struct numeric_argument<shape_argument<T>> : numeric_argument<T> {};

template <bool Matrices, bool LongVectors, typename... Args>
struct intrinsic_args;
template <bool Matrices, bool LongVectors>
struct intrinsic_args<Matrices, LongVectors> {
  static const bool Valid = true;
  static const int Kind = 0;
  static const bool HasScalar = false;
  static const bool HasVector = false;
};
template <bool Matrices, bool LongVectors, typename T, typename... Rest>
struct intrinsic_args<Matrices, LongVectors, T, Rest...> {
  using S = shape<T>;
  using Tail = intrinsic_args<Matrices, LongVectors, Rest...>;
  static const int Kind = S::Kind == 0 ? Tail::Kind : S::Kind;
  static const bool HasScalar = S::Kind == 0 || Tail::HasScalar;
  static const bool HasVector = S::Kind == 1 || Tail::HasVector;
  static const bool Valid =
      Tail::Valid && numeric_argument<T>::Valid &&
      (S::Kind == 0 || (S::Kind == 1 && (S::Cols <= 4 || LongVectors)) ||
       (S::Kind == 2 && Matrices && S::Rows <= 4 && S::Cols <= 4)) &&
      (S::Kind == 0 || Tail::Kind == 0 || S::Kind == Tail::Kind);
};

template <typename Domain, typename Shapes, typename Common, typename = void>
struct normalized_intrinsic {};
template <typename Domain, typename Shapes, typename Common>
struct normalized_intrinsic<
    Domain, Shapes, Common,
    void_t<typename Domain::template select<elem_type_t<Common>>,
           enable_if_t<Shapes::template match<Common>::Valid>>> {
  using Element = typename Domain::template select<elem_type_t<Common>>;
  using Type = rebind_t<typename Shapes::template match<Common>::Type, Element>;
};

template <typename Domain, typename Shapes, bool Valid, typename... Args>
struct intrinsic_result {};
template <typename Domain, typename Shapes, typename... Args>
struct intrinsic_result<Domain, Shapes, true, Args...>
    : normalized_intrinsic<Domain, Shapes,
                           typename common_type<Args...>::Type> {};
template <typename Domain, typename... Args> struct intrinsic_elements;
template <typename Domain> struct intrinsic_elements<Domain> {
  static const bool Valid = true;
};
template <typename Domain, typename T, typename... Rest>
struct intrinsic_elements<Domain, T, Rest...> {
  static const bool Valid = Domain::template contains<elem_type_t<T>>::value &&
                            intrinsic_elements<Domain, Rest...>::Valid;
};
template <typename Domain, typename T, typename... Rest>
struct intrinsic_elements<Domain, shape_argument<T>, Rest...>
    : intrinsic_elements<Domain, Rest...> {};
template <typename Domain, typename Shapes, typename... Args>
using intrinsic_result_t = typename intrinsic_result<
    Domain, Shapes,
    intrinsic_args<Shapes::HasMatrices, Shapes::HasLongVectors,
                   Args...>::Valid &&
        (!Domain::Strict || intrinsic_elements<Domain, Args...>::Valid),
    Args...>::Type;

template <typename To, typename From> struct intrinsic_conversion {
  static const bool TruncatesVector = shape<From>::Kind == 1 &&
                                      shape<To>::Kind == 1 &&
                                      shape<From>::Cols > shape<To>::Cols;
  static const bool TruncatesMatrix = shape<From>::Kind == 2 &&
                                      shape<To>::Kind == 2 &&
                                      (shape<From>::Rows > shape<To>::Rows ||
                                       shape<From>::Cols > shape<To>::Cols);
  static const bool ConvertsDouble =
      is_same<elem_type_t<From>, double>::value &&
      !is_same<elem_type_t<To>, double>::value;
  static const bool ConvertsInteger =
      __is_integral(elem_type_t<From>) &&
      !is_same<elem_type_t<From>, bool>::value &&
      __is_floating_point(elem_type_t<To>);
  static const bool VectorToScalar =
      shape<From>::Kind == 1 && shape<To>::Kind == 0;
  static const bool MatrixToScalar =
      shape<From>::Kind == 2 && shape<To>::Kind == 0;
};

struct resource_descriptor_heap_struct {
  heap_resource_info operator[](uint32_t Index) {
    return heap_resource_info{Index};
  }
};

struct sampler_descriptor_heap_struct {
  heap_sampler_info operator[](uint32_t Index) {
    return heap_sampler_info{Index};
  }
};

} // namespace __detail

template <typename U, typename T, int R, int C>
constexpr __detail::enable_if_t<sizeof(U) == sizeof(T), matrix<U, R, C>>
bit_cast(matrix<T, R, C> M) {
  return __builtin_bit_cast(matrix<U, R, C>, M);
}

template <typename U, typename T, int N>
constexpr __detail::enable_if_t<sizeof(U) == sizeof(T), vector<U, N>>
bit_cast(vector<T, N> V) {
  return __builtin_bit_cast(vector<U, N>, V);
}

template <typename U, typename T>
constexpr __detail::enable_if_t<sizeof(U) == sizeof(T), U> bit_cast(T F) {
  return __builtin_bit_cast(U, F);
}

} // namespace hlsl
#endif //_HLSL_HLSL_DETAILS_H_
