# HLSL Intrinsic Normalization Templates

This document describes the templates added to
`clang/lib/Headers/hlsl/hlsl_detail.h` for header-based HLSL intrinsic overload
normalization. Each section includes the complete source of the named template,
including its specializations. Nested templates are included with their enclosing
template.

All definitions below are in `namespace hlsl::__detail`. They build on the
existing `is_same`, `enable_if`, `enable_if_t`, `type_identity`,
`type_identity_t`, `is_arithmetic`, `elem_type`, and `elem_type_t` templates;
those existing definitions are not repeated. The new specialization of
`elem_type` is included with `shape_argument`.

## How the pieces fit together

The generated intrinsic wrappers deduce each argument independently, then ask
these templates for a common normalized type. Normalization separates three
decisions that cannot be represented by ordinary C++ arithmetic ranking alone:

1. **Argument validity:** Are the participating arguments numeric, and can their
   scalar, vector, and matrix shapes be combined?
2. **Common element and shape:** What element type and dimensions result from
   merging the arguments?
3. **Intrinsic policy:** Does this intrinsic accept that shape and element? If
   its element domain is not strict, which fallback element should be used?

`intrinsic_result_t` connects these decisions. A valid substitution produces a
type; an invalid substitution leaves no `Type` member and can remove a generated
wrapper from overload resolution through substitution failure, or SFINAE.

These traits compute types and diagnostic conditions. They do not convert
argument values. `clang/utils/TableGen/HLSLEmitter.cpp` generates the casts to the
normalized parameter types and calls typed builtin aliases or implementation
helpers. The typed aliases avoid default argument promotions at the builtin
boundary.

## `void_t`

```cpp
template <typename...> using void_t = void;
```

Accepts any number of well-formed type arguments and produces `void`.
Substituting those arguments must succeed even though the resulting type does
not depend on their values.

**Use:** `normalized_intrinsic` uses this alias to enable its successful partial
specialization only when both the selected element type and the shape check are
well-formed.

## `fixed_type`

```cpp
// Retain the normalization dependency even for fixed return types.
template <typename, typename T> struct fixed_type : type_identity<T> {};
```

Produces `T` through the inherited `Type` member, but retains a first template
argument that must also be formed successfully.

**Use:** Some polymorphic intrinsics return a fixed type, such as `bool`, rather
than the normalized argument type. Their return declarations must nevertheless
depend on successful argument normalization. Keeping that dependency in a class
template also prevents distinct dependent return declarations from collapsing
into an identical fixed return type too early.

The separate scalar and aggregate forms of `all` and `any` are examples: both
return `bool`, but only the appropriate form should participate for a given
argument.

## `fixed_type_t`

```cpp
template <typename Check, typename T>
using fixed_type_t = typename fixed_type<Check, T>::Type;
```

An alias for the `Type` member of `fixed_type<Check, T>`.

**Use:** The emitter generates return types of the form
`fixed_type_t<intrinsic_result_t<...>, bool>` or
`fixed_type_t<intrinsic_result_t<...>, void>`. These preserve normalization as a
substitution requirement without changing the public return type.

## `shape_argument` and the new `elem_type` specialization

```cpp
// These parameters constrain the shape, but not the common element type.
template <typename T> struct shape_argument {};
template <typename T>
struct elem_type<shape_argument<T>> : type_identity<bool> {};
```

`shape_argument<T>` is a type-level descriptor for an argument whose dimensions
participate in normalization but whose element must not influence the common
element type.

The new specialization of the existing `elem_type` trait reports `bool` for this
descriptor. `common_element` treats `bool` as neutral when combined with another
element, so the descriptor can participate in the common-type calculation
without forcing an element conversion. Its original shape is preserved by a
specialization of `shape`.

**Use:** The emitter represents a `VaryingShape<SomeType>` input with this
descriptor. After normalization, the actual parameter type is obtained by
rebinding the common shape to `SomeType`.

This is not a way to bypass input validation:
`numeric_argument<shape_argument<T>>` checks the original `T`, while
`intrinsic_elements` deliberately skips its element-domain membership check.

## `conditional`

```cpp
template <bool B, typename T, typename U> struct conditional {
  using Type = T;
};
template <typename T, typename U> struct conditional<false, T, U> {
  using Type = U;
};
```

Selects `T` when `B` is true and `U` otherwise.

**Use:** This is the basic type-selection operation for element-domain fallback,
signedness handling, and fixed-width vector shape selection.

The supplied type arguments must still be well-formed; selecting one does not
make it safe to construct an invalid type as the other argument.

## `conditional_t`

```cpp
template <bool B, typename T, typename U>
using conditional_t = typename conditional<B, T, U>::Type;
```

An alias for the type selected by `conditional`.

**Use:** Makes the type expressions in the normalization traits shorter.
Implementation helpers outside this header also use it, for example to choose
a scalar argument type for a one-element vector dot product.

## `is_one_of`

```cpp
template <typename T, typename... Types> struct is_one_of;
template <typename T> struct is_one_of<T> {
  static const bool value = false;
};
template <typename T, typename First, typename... Rest>
struct is_one_of<T, First, Rest...> {
  static const bool value =
      is_same<T, First>::value || is_one_of<T, Rest...>::value;
};
```

Recursively compares `T` with each type in a parameter pack. An empty set reports
false.

**Use:** Both element-domain policies use this trait for membership tests. It
tests exact type identity, not convertibility or arithmetic rank.

## `element_type_set`

```cpp
// The first element is the fallback, not an overload-ranking preference.
template <typename First, typename... Rest> struct element_type_set {
  static const bool Strict = false;
  template <typename T> using contains = is_one_of<T, First, Rest...>;
  template <typename T>
  using select = conditional_t<contains<T>::value, T, First>;
};
```

Defines a non-strict element domain:

- `contains<T>` reports exact membership.
- `select<T>` preserves `T` if it belongs to the domain, otherwise selects
  `First`.
- `Strict` tells the top-level normalization logic that individual input elements
  do not need to be members of this domain.

**Use:** Most numeric intrinsics use a generated alias of this template. The
emitter chooses `float` as the fallback when available, otherwise `int`, then
`uint`, then the first listed element.

Fallback happens after the participating elements have been merged, not
separately for each input. For example, with a domain containing `float` and
`int`, merging `bool` and `int` first produces `int`; converting the `bool` to
the fallback `float` before merging would give the wrong result.

The order of the remaining types does not define overload priority.

## `strict_element_type_set`

```cpp
template <typename First, typename... Rest>
struct strict_element_type_set : element_type_set<First, Rest...> {
  static const bool Strict = true;
  template <typename T>
  using select = enable_if_t<is_one_of<T, First, Rest...>::value, T>;
};
```

Inherits membership testing from `element_type_set`, but disables fallback.
`select<T>` has a type only when `T` belongs to the domain.

**Use:** Records with `StrictTypes` use this policy. For example, `fma` requires
double elements rather than accepting a float input because another argument
happens to promote the merged result to double.

Strict normalization checks both the participating input elements through
`intrinsic_elements` and the merged element through `select`. Even if all inputs
belong to a strict domain, a merged element outside it is rejected.

## `shape`

```cpp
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
```

Describes an argument's dimensions independently of its element:

| Shape | `Kind` | `Rows` | `Cols` |
| --- | --- | --- | --- |
| Scalar | 0 | 1 | 1 |
| Vector | 1 | 1 | Vector length |
| Matrix | 2 | Matrix rows | Matrix columns |

The nested `rebind<E>` alias reconstructs the same shape using element `E`.
The descriptor specialization preserves the shape of the underlying argument.

**Use:** Shape merging, argument validation, result construction, and conversion
diagnostics all use this trait. A one-element vector remains a vector here; it
is not generally collapsed to a scalar.

The primary template describes non-vector, non-matrix types as scalar-shaped.
It does not establish that they are valid numeric arguments; that is the job of
`numeric_argument`.

## `rebind_t`

```cpp
template <typename T, typename E>
using rebind_t = typename shape<T>::template rebind<E>;
```

Changes the element type while retaining the shape of `T`. For example,
rebinding `float3` to `uint` gives `uint3`, and rebinding `float2x3` to `bool`
gives `matrix<bool, 2, 3>`.

**Use:** `normalized_intrinsic` combines a selected element with the selected
shape using this alias. Generated `VaryingShape` parameters and return types
also use it, such as a predicate that returns a boolean vector with the same
dimensions as its numeric input.

## `intrinsic_shapes`

```cpp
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
```

Encodes the shapes supported by an intrinsic, independently of its element
domain. The emitter derives its arguments from `VaryingScalar`,
`VaryingVecSizes`, `VaryingMatDims`, and `VaryingLongVector`.

`Vectors` uses bit `N` for a vector of length `N`. Supporting lengths 2, 3, and 4
therefore gives mask 28. `Matrices` uses bit
`(Rows - 1) * 4 + Cols - 1`; supporting all 1-through-4 row and column
combinations gives mask 65535.

The nested `match<T>` exposes:

- `Valid`: whether the merged argument shape is acceptable.
- `Type`: the selected shape, still using the incoming element type.

An intrinsic restricted to exactly one vector width of 2, 3, or 4, with no
scalar, matrix, or long-vector forms, receives a nonzero `FixedVector`.
This permits scalar splats and truncation of sufficiently large supported
vectors. For example, a fixed three-element policy maps `float` or `float4`
to `float3`, but rejects `float2`. The earlier argument-validation stage still
applies; this does not independently enable long-vector inputs.

Otherwise the merged shape must match the supported masks or long-vector
policy. A policy supporting both scalars and short vectors also accepts a
one-element vector.

**Use:** `normalized_intrinsic` consults this policy after common-type merging.
The `FixedVector ? FixedVector : 1` expression keeps the unused alternative
well-formed: `conditional_t` must never be given an invalid `vector<T, 0>`.

## `unsigned_type`

```cpp
template <typename T> struct unsigned_type : type_identity<T> {};
template <> struct unsigned_type<int> : type_identity<uint> {};
template <> struct unsigned_type<int64_t> : type_identity<uint64_t> {};
#ifdef __HLSL_ENABLE_16_BIT
template <> struct unsigned_type<int16_t> : type_identity<uint16_t> {};
#endif
```

Maps supported signed HLSL integer elements to their unsigned counterparts.
The primary template preserves other types, including floating-point types.
The native 16-bit specialization is present only when those types are enabled.

**Use:** `common_element` uses this mapping when either input is unsigned.
Leaving a floating arithmetic result unchanged is important: an unsigned
integer argument must not turn a floating result into an integer.

## `common_element`

```cpp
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
```

Combines two concrete scalar element types. Ordinary arithmetic supplies an
initial result type, with additional rules:

- Identical elements are preserved, including narrow integers.
- `bool` is neutral when combined with a different element.
- If an integer computation has an unsigned input, its result is made unsigned,
  even when the signed input is wider.
- A floating arithmetic result remains floating.

For example, combining `bool` and `int` produces `int`; combining `int64_t`
and `uint` produces `uint64_t`. Combining two `bool` elements preserves `bool`
until the intrinsic's domain policy is applied.

**Use:** `common_type` applies this operation while folding the arguments.
It does not apply the allowed-element domain or its fallback itself.

## `shaped_type`

```cpp
template <typename T, int Kind, int R, int C> struct shaped_type;
template <typename T, int R, int C>
struct shaped_type<T, 0, R, C> : type_identity<T> {};
template <typename T, int R, int C>
struct shaped_type<T, 1, R, C> : type_identity<vector<T, C>> {};
template <typename T, int R, int C>
struct shaped_type<T, 2, R, C> : type_identity<matrix<T, R, C>> {};
```

Reconstructs a type from a separately computed element, shape kind, and
dimensions. Scalars ignore both dimensions; vectors use the column count;
matrices use both.

**Use:** Each recursive step in `common_type` uses this trait to turn its merged
element and dimensions back into a type before processing the remaining
arguments.

## `common_type`

```cpp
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
```

Left-folds a nonempty argument pack into one common type. Each step merges
elements with `common_element` and dimensions with scalar-splat and
minimum-dimension rules:

- A scalar does not shrink the other argument's shape.
- Two vectors use the smaller length.
- Two matrices use the smaller row count and smaller column count independently.

For example, `float3`, `int`, and `float2` merge to `float2`. A `float2x3`
and an `int3x2` merge to `float2x2`.

**Use:** `intrinsic_result` invokes this fold only after argument validation.
It is not a standalone validator: mixing vectors and matrices must already have
been rejected, and nonnumeric types must not reach its arithmetic expressions.
There is deliberately no empty-pack definition.

## `numeric_argument`

```cpp
template <typename T> struct numeric_argument {
  static const bool Valid = __is_arithmetic(elem_type_t<T>);
};
template <typename T>
struct numeric_argument<shape_argument<T>> : numeric_argument<T> {};
```

Checks whether an argument's actual element is arithmetic. Testing the element
allows numeric vectors and matrices, while rejecting structs, arrays, and
pointers.

The descriptor specialization checks the original argument instead of the
synthetic `bool` element supplied by `elem_type<shape_argument<T>>`.

**Use:** `intrinsic_args` uses this early check to prevent invalid arguments from
reaching `common_element`. Being arithmetic does not itself imply membership in
the intrinsic's element domain.

## `intrinsic_args`

```cpp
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
```

Performs the early argument-pack validation. It requires numeric elements,
permits matrices and long vectors only when their policy flags allow them, and
rejects combinations containing both vectors and matrices. Scalars can
participate with either.

`Kind` tracks the non-scalar kind for a compatible pack. `HasScalar` and
`HasVector` record whether those shapes occurred.

**Use:** `intrinsic_result_t` uses `Valid` to gate common-type computation.
The emitter also uses `HasScalar` and `HasVector` for mixed scalar/vector
deprecation diagnostics.

This is a coarse input check. Exact supported dimensions, including any
fixed-width vector adjustment, are checked later by `intrinsic_shapes::match`.

## `normalized_intrinsic`

```cpp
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
```

Applies intrinsic-specific policy to an already merged common type.

The partial specialization exists only when the domain can select an element
and the shape policy accepts the common shape. It combines the selected shape
and element through `rebind_t`. Otherwise the empty primary template has no
`Type`.

**Use:** This is the final policy-selection stage inherited by a valid
`intrinsic_result`. Non-strict fallback and fixed-width vector selection happen
here, after the common-type fold.

## `intrinsic_result`

```cpp
template <typename Domain, typename Shapes, bool Valid, typename... Args>
struct intrinsic_result {};
template <typename Domain, typename Shapes, typename... Args>
struct intrinsic_result<Domain, Shapes, true, Args...>
    : normalized_intrinsic<Domain, Shapes,
                           typename common_type<Args...>::Type> {};
```

Separates validation from common-type instantiation. The primary template has
no result. Only the `Valid == true` specialization forms `common_type` and
applies normalization.

**Use:** Prevents rejected inputs from instantiating invalid arithmetic
expressions while their types are being considered for overload resolution.
Its inherited `Type`, when present, is exposed by `intrinsic_result_t`.

## `intrinsic_elements`

```cpp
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
```

Checks every component-participating argument's element against the domain.
A shape-only descriptor is skipped because its element does not participate.
Its numeric validity and shape are still checked by `intrinsic_args`.

**Use:** Supplies the per-input domain check for strict normalization.
Checking only the merged element would incorrectly accept, for example, a
float input to a double-only `fma` call whose other arguments are double.

## `intrinsic_result_t`

```cpp
template <typename Domain, typename Shapes, typename... Args>
using intrinsic_result_t = typename intrinsic_result<
    Domain, Shapes,
    intrinsic_args<Shapes::HasMatrices, Shapes::HasLongVectors,
                   Args...>::Valid &&
        (!Domain::Strict || intrinsic_elements<Domain, Args...>::Valid),
    Args...>::Type;
```

The main interface used by generated intrinsic signatures. It combines
argument validity, strict-domain membership when required, common-type
computation, and final element/shape policy selection.

**Use:** Provides the normalized type for casts and for a `Varying` return type.
Other return policies derive a scalar element, rebind the element while
preserving shape, or retain this dependency through `fixed_type_t`.

The emitter controls how an input participates:

| TableGen input | Type supplied to `intrinsic_result_t` | Contribution |
| --- | --- | --- |
| `Varying` | Deduced `Ti` | Element and shape |
| `VaryingElemType` | `elem_type_t<Ti>` | Element only |
| `VaryingShape<SomeType>` | `shape_argument<Ti>` | Shape only |
| Fixed scalar or vector type | Not supplied | Ordinary fixed parameter |

An invalid use of this alias in a substitution context removes the generated
overload. Using an invalid alias directly outside such a context is still a
compilation error.

## `intrinsic_conversion`

```cpp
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
```

Classifies conversions without performing them:

| Member | Condition |
| --- | --- |
| `TruncatesVector` | Both types are vectors and the destination is shorter |
| `TruncatesMatrix` | Both types are matrices and either destination dimension is smaller |
| `ConvertsDouble` | The source element is double and the destination element is not |
| `ConvertsInteger` | A non-boolean integral element converts to a floating element |
| `VectorToScalar` | A vector-shaped source converts to a scalar-shaped destination |
| `MatrixToScalar` | A matrix-shaped source converts to a scalar-shaped destination |

**Use:** Generated `diagnose_if` attributes consult these flags to report
truncation, aggregate-to-scalar conversions, and supported legacy domain
conversions that would otherwise be hidden by explicit normalization casts.
This is a diagnostic classifier, not a general conversion-validity check.

Mixed-scalar `min`/`max` warnings are separate: `DeprecatedScalarTypes` metadata
generates checks using the existing `is_same` trait, without requiring another
template in this header.

## Worked normalization example

Consider a three-argument numeric intrinsic with an illustrative domain of
`element_type_set<float, int, uint>` and shape policy
`intrinsic_shapes<true, 28, 0, false>`. The latter permits scalars and short
vectors, but not matrices or long vectors.

For arguments `float3`, `int`, and `float2`:

1. `intrinsic_args` accepts the numeric scalar/vector combination.
2. The domain is not strict, so input membership does not gate the call.
3. `common_type` merges `float3` and `int` into `float3`, then merges that with
   `float2` into `float2`.
4. `normalized_intrinsic` preserves the allowed `float` element and accepts the
   two-element vector shape.
5. `intrinsic_result_t` exposes `float2`.
6. The generated wrapper converts the first argument to `float2`, splats and
   converts the integer argument to `float2`, and retains the third argument.
   Diagnostic predicates identify the truncation and mixed scalar/vector use.
7. The wrapper invokes its typed builtin alias or implementation helper.

The same machinery handles one argument as well as many. For a boolean input
and a non-strict domain that excludes `bool`, `common_type` initially preserves
`bool`, and domain selection then chooses the fallback element while retaining
the accepted shape.

These rules operate on deduced concrete types. They do not recover DXC's
historical literal-provenance information, nor do they replace
intrinsic-specific implementation helpers or target-specific lowering.
