//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This tablegen backend generates hlsl_alias_intrinsics_gen.inc (alias
// overloads and normalizing templates) and hlsl_inline_intrinsics_gen.inc
// (inline/detail overloads) for HLSL intrinsic functions.
//
//===----------------------------------------------------------------------===//

#include "TableGenBackends.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TableGen/Error.h"
#include "llvm/TableGen/Record.h"

using namespace llvm;

/// Minimum shader model version that supports 16-bit types.
static constexpr StringLiteral SM6_2 = "6.2";

//===----------------------------------------------------------------------===//
// Type name helpers
//===----------------------------------------------------------------------===//

static std::string getVectorTypeName(StringRef ElemType, unsigned N) {
  return (ElemType + Twine(N)).str();
}
/// Get the fixed type name string for a VectorType or HLSLType record.
static std::string getFixedTypeName(const Record *R) {
  if (R->isSubClassOf("VectorType"))
    return getVectorTypeName(
        R->getValueAsDef("ElementType")->getValueAsString("Name"),
        R->getValueAsInt("Size"));
  assert(R->isSubClassOf("HLSLType"));
  return R->getValueAsString("Name").str();
}

/// For a VectorType, return its ElementType record; for an HLSLType, return
/// the record itself (it is already a scalar element type).
static const Record *getElementTypeRecord(const Record *R) {
  if (R->isSubClassOf("VectorType"))
    return R->getValueAsDef("ElementType");
  assert(R->isSubClassOf("HLSLType"));
  return R;
}

//===----------------------------------------------------------------------===//
// Type information
//===----------------------------------------------------------------------===//

namespace {

/// Classifies how a type varies across overloads.
enum TypeKindEnum {
  TK_Varying = 0,      ///< Type matches the full varying type (e.g. float3).
  TK_ElemType = 1,     ///< Type is the scalar element type (e.g. float).
  TK_VaryingShape = 2, ///< Type uses the varying shape with a fixed element.
  TK_FixedType = 3,    ///< Type is a fixed concrete type (e.g. "half2").
  TK_Void = 4,         ///< Type is void (only valid for return types).
  TK_VaryingVector = 5 ///< Fixed vector width with a varying element.
};

/// Metadata describing how a type (argument or return) varies across overloads.
struct TypeInfo {
  /// Classification of how this type varies across overloads.
  TypeKindEnum Kind = TK_Varying;

  /// Fixed type name (e.g. "half2") for types with a concrete type that does
  /// not vary across overloads. Empty for varying types.
  std::string FixedType;

  /// Element type name for TK_VaryingShape types (e.g. "bool" for
  /// VaryingShape<BoolTy>). Empty for other type kinds.
  StringRef ShapeElemType;

  /// Explicit parameter name (e.g. "eta"). Empty to use the default "p0",
  /// "p1", ... naming. Only meaningful for argument types.
  StringRef Name;

  unsigned VectorSize = 0;

  /// Construct a TypeInfo from a TableGen record.
  static TypeInfo resolve(const Record *Rec) {
    TypeInfo TI;
    if (Rec->getName() == "VoidTy") {
      TI.Kind = TK_Void;
    } else if (Rec->getName() == "Varying") {
      TI.Kind = TK_Varying;
    } else if (Rec->getName() == "VaryingElemType") {
      TI.Kind = TK_ElemType;
    } else if (Rec->isSubClassOf("VaryingVector")) {
      TI.Kind = TK_VaryingVector;
      TI.VectorSize = Rec->getValueAsInt("Size");
    } else if (Rec->isSubClassOf("VaryingShape")) {
      TI.Kind = TK_VaryingShape;
      TI.ShapeElemType =
          Rec->getValueAsDef("ElementType")->getValueAsString("Name");
    } else if (Rec->isSubClassOf("VectorType") ||
               Rec->isSubClassOf("HLSLType")) {
      TI.Kind = TK_FixedType;
      TI.FixedType = getFixedTypeName(Rec);
    } else {
      llvm_unreachable("unhandled record for type resolution");
    }
    return TI;
  }
};

} // anonymous namespace

//===----------------------------------------------------------------------===//
// Availability helpers
//===----------------------------------------------------------------------===//

static void emitAvailability(raw_ostream &OS, StringRef Version, bool Use16Bit,
                             ArrayRef<StringRef> Stages) {
  if (Version.empty() && !Stages.empty())
    Version = "0.0";
  if (!Stages.empty()) {
    for (StringRef Stage : Stages) {
      OS << (Use16Bit ? "_HLSL_16BIT_AVAILABILITY_STAGE"
                      : "_HLSL_AVAILABILITY_STAGE")
         << "(shadermodel, " << (Use16Bit ? StringRef(SM6_2) : Version) << ", "
         << Stage;
      if (Use16Bit && !Version.empty())
        OS << ", " << Version;
      OS << ")\n";
    }
    return;
  }
  if (Use16Bit) {
    OS << "_HLSL_16BIT_AVAILABILITY(shadermodel, " << SM6_2;
    if (!Version.empty())
      OS << ", " << Version;
    OS << ")\n";
  } else
    OS << "_HLSL_AVAILABILITY(shadermodel, " << Version << ")\n";
}

static std::string getVersionString(const Record *SM) {
  unsigned Major = SM->getValueAsInt("Major");
  unsigned Minor = SM->getValueAsInt("Minor");
  if (Major == 0 && Minor == 0)
    return "";
  return (Twine(Major) + "." + Twine(Minor)).str();
}

//===----------------------------------------------------------------------===//
// Overload context — shared state across all overloads of one intrinsic
//===----------------------------------------------------------------------===//

namespace {

/// Shared state for emitting all overloads of a single HLSL intrinsic.
struct OverloadContext {
  /// Output stream to write generated code to.
  raw_ostream &OS;

  /// Builtin name for _HLSL_BUILTIN_ALIAS (e.g. "__builtin_hlsl_dot").
  /// Empty for inline/detail intrinsics.
  StringRef Builtin;

  /// __detail helper function to call (e.g. "refract_impl").
  /// Empty for alias and inline-body intrinsics.
  StringRef DetailFunc;

  /// Literal inline function body (e.g. "return p0;").
  /// Empty for alias and detail intrinsics.
  StringRef Body;

  /// The HLSL function name to emit (e.g. "dot", "refract").
  StringRef FuncName;

  /// Metadata describing the return type and its variation behavior.
  TypeInfo RetType;

  /// Per-argument metadata describing type and variation behavior.
  SmallVector<TypeInfo, 4> Args;

  /// Whether to emit the function as constexpr.
  bool IsConstexpr = false;

  /// Whether to emit the __attribute__((convergent)) annotation.
  bool IsConvergent = false;

  /// Whether any fixed arg has a 16-bit integer type (e.g. int16_t).
  bool Uses16BitType = false;

  /// Whether any fixed arg has a conditionally-16-bit type (half).
  bool UsesConditionally16BitType = false;

  explicit OverloadContext(raw_ostream &OS) : OS(OS) {}
};

} // anonymous namespace

/// Emit a complete function declaration or definition with pre-resolved types.
static void emitDeclaration(const OverloadContext &Ctx, StringRef RetType,
                            ArrayRef<std::string> ArgTypes) {
  raw_ostream &OS = Ctx.OS;
  bool IsDetail = !Ctx.DetailFunc.empty();
  bool IsInline = !Ctx.Body.empty();
  bool HasBody = IsDetail || IsInline;

  bool EmitNames = HasBody || llvm::any_of(Ctx.Args, [](const TypeInfo &A) {
                     return !A.Name.empty();
                   });

  auto GetParamName = [&](unsigned I) -> std::string {
    if (!Ctx.Args[I].Name.empty())
      return Ctx.Args[I].Name.str();
    return ("p" + Twine(I)).str();
  };

  if (!HasBody)
    OS << "_HLSL_BUILTIN_ALIAS(" << Ctx.Builtin << ")\n";
  if (Ctx.IsConvergent)
    OS << "__attribute__((convergent)) ";
  if (HasBody)
    OS << (Ctx.IsConstexpr ? "constexpr " : "inline ");
  OS << RetType << " " << Ctx.FuncName << "(";

  {
    ListSeparator LS;
    for (unsigned I = 0, N = ArgTypes.size(); I < N; ++I) {
      OS << LS << ArgTypes[I];
      if (EmitNames)
        OS << " " << GetParamName(I);
    }
  }

  if (IsDetail) {
    OS << ") {\n  return __detail::" << Ctx.DetailFunc << "(";
    ListSeparator LS;
    for (unsigned I = 0, N = ArgTypes.size(); I < N; ++I)
      OS << LS << GetParamName(I);
    OS << ");\n}\n";
  } else if (IsInline) {
    OS << ") { " << Ctx.Body << " }\n";
  } else {
    OS << ");\n";
  }
}

//===----------------------------------------------------------------------===//
// Main emission logic
//===----------------------------------------------------------------------===//

/// Build an OverloadContext from an HLSLBuiltin record.
static void buildOverloadContext(const Record *R, OverloadContext &Ctx) {
  Ctx.Builtin = R->getValueAsString("Builtin");
  Ctx.DetailFunc = R->getValueAsString("DetailFunc");
  Ctx.Body = R->getValueAsString("Body");
  Ctx.FuncName = R->getValueAsString("Name");
  Ctx.IsConstexpr = R->getValueAsBit("IsConstexpr");
  Ctx.IsConvergent = R->getValueAsBit("IsConvergent");

  // Note use of 16-bit fixed types in the overload context.
  auto Update16BitFlags = [&Ctx](const Record *Rec) {
    const Record *ElemTy = getElementTypeRecord(Rec);
    Ctx.Uses16BitType |= ElemTy->getValueAsBit("Is16Bit");
    Ctx.UsesConditionally16BitType |=
        ElemTy->getValueAsBit("IsConditionally16Bit");
  };

  // Resolve return and argument types.
  const Record *RetRec = R->getValueAsDef("ReturnType");
  Ctx.RetType = TypeInfo::resolve(RetRec);
  if (Ctx.RetType.Kind == TK_FixedType)
    Update16BitFlags(RetRec);

  std::vector<const Record *> ArgRecords = R->getValueAsListOfDefs("Args");
  std::vector<StringRef> ParamNames = R->getValueAsListOfStrings("ParamNames");

  for (const auto &[I, Arg] : llvm::enumerate(ArgRecords)) {
    TypeInfo TI = TypeInfo::resolve(Arg);
    if (I < ParamNames.size())
      TI.Name = ParamNames[I];
    if (TI.Kind == TK_FixedType)
      Update16BitFlags(Arg);
    Ctx.Args.push_back(TI);
  }

  if (!R->getValueAsListOfDefs("DeprecatedScalarTypes").empty() &&
      (R->getValueAsListOfDefs("VaryingTypes").empty() ||
       Ctx.Args.size() != 2 || llvm::any_of(Ctx.Args, [](const TypeInfo &A) {
         return A.Kind != TK_Varying;
       })))
    PrintFatalError(R,
                    "mixed-scalar diagnostics require two varying arguments");
}

/// Emit a Doxygen documentation comment from the Doc field.
static void emitDocComment(raw_ostream &OS, const Record *R) {
  StringRef Doc = R->getValueAsString("Doc");
  if (Doc.empty())
    return;
  Doc = Doc.trim();
  SmallVector<StringRef> DocLines;
  Doc.split(DocLines, '\n');
  for (StringRef Line : DocLines) {
    if (Line.empty())
      OS << "///\n";
    else
      OS << "/// " << Line << "\n";
  }
}

static void emitFixedSignature(raw_ostream &OS, const Record *R) {
  OverloadContext Ctx(OS);
  buildOverloadContext(R, Ctx);
  if ((Ctx.RetType.Kind != TK_FixedType && Ctx.RetType.Kind != TK_Void) ||
      llvm::any_of(Ctx.Args,
                   [](const TypeInfo &A) { return A.Kind != TK_FixedType; }))
    PrintFatalError(R, "a varying signature requires an element type set");
  emitDocComment(OS, R);
  OS << "// " << Ctx.FuncName << " overloads\n";
  if (Ctx.Uses16BitType)
    OS << "#ifdef __HLSL_ENABLE_16_BIT\n";
  const Record *Availability = R->getValueAsDef("Availability");
  std::string Version = getVersionString(Availability);
  bool AtLeast62 = Availability->getValueAsInt("Major") > 6 ||
                   (Availability->getValueAsInt("Major") == 6 &&
                    Availability->getValueAsInt("Minor") >= 2);
  bool Use16Bit = Ctx.UsesConditionally16BitType && !AtLeast62;
  if (Ctx.Uses16BitType && !AtLeast62)
    Version = SM6_2;
  SmallVector<StringRef> Stages;
  for (const Record *Stage : R->getValueAsListOfDefs("Stages"))
    Stages.push_back(Stage->getValueAsString("Name"));
  if (!Version.empty() || Use16Bit || !Stages.empty())
    emitAvailability(OS, Version, Use16Bit, Stages);
  SmallVector<std::string> ArgTypes;
  for (const TypeInfo &A : Ctx.Args)
    ArgTypes.push_back(A.FixedType);
  emitDeclaration(Ctx,
                  Ctx.RetType.Kind == TK_Void ? "void" : Ctx.RetType.FixedType,
                  ArgTypes);
  if (Ctx.Uses16BitType)
    OS << "#endif\n";
  OS << "\n";
}

static bool usesTemplate(const Record *R) {
  return !R->getValueAsListOfDefs("VaryingTypes").empty();
}

static void emitNumericTemplate(raw_ostream &OS, const Record *R,
                                bool Definition) {
  OverloadContext Ctx(OS);
  buildOverloadContext(R, Ctx);
  std::vector<const Record *> Types = R->getValueAsListOfDefs("VaryingTypes");
  if (llvm::none_of(Ctx.Args, [](const TypeInfo &A) {
        return A.Kind == TK_Varying || A.Kind == TK_ElemType;
      }))
    PrintFatalError(R, "a numeric template requires varying arguments");

  bool Guard = Ctx.Uses16BitType ||
               (!Types.empty() && llvm::all_of(Types, [](const Record *T) {
                 return T->getValueAsBit("Is16Bit");
               }));
  if (Guard)
    OS << "#ifdef __HLSL_ENABLE_16_BIT\n";
  std::string Domain = ("__detail::" + R->getName() + "_types").str();
  if (!Definition) {
    OS << "namespace __detail {\nusing " << R->getName() << "_types = ";
    {
      auto Default = llvm::find_if(Types, [](const Record *T) {
        return T->getValueAsString("Name") == "float";
      });
      if (Default == Types.end())
        Default = llvm::find_if(Types, [](const Record *T) {
          return T->getValueAsString("Name") == "int";
        });
      if (Default == Types.end())
        Default = llvm::find_if(Types, [](const Record *T) {
          return T->getValueAsString("Name") == "uint";
        });
      if (Default != Types.end())
        std::iter_swap(Types.begin(), Default);
      OS << (R->getValueAsBit("StrictTypes") ? "strict_element_type_set"
                                             : "element_type_set")
         << "<" << Types.front()->getValueAsString("Name");
      for (const Record *T : ArrayRef(Types).drop_front()) {
        if (T->getValueAsBit("Is16Bit") && !Guard)
          OS << "\n#ifdef __HLSL_ENABLE_16_BIT\n";
        OS << ", " << T->getValueAsString("Name");
        if (T->getValueAsBit("Is16Bit") && !Guard)
          OS << "\n#endif\n";
      }
      OS << ">";
    }
    OS << ";\n} // namespace __detail\n";
  }

  unsigned Vectors = 0, Matrices = 0;
  for (int64_t N : R->getValueAsListOfInts("VaryingVecSizes")) {
    if (N < 1 || N > 4)
      PrintFatalError(R,
                      "numeric template vector sizes must be between 1 and 4");
    Vectors |= 1U << N;
  }
  for (const Record *MD : R->getValueAsListOfDefs("VaryingMatDims")) {
    int64_t Rows = MD->getValueAsInt("Rows"), Cols = MD->getValueAsInt("Cols");
    if (Rows < 1 || Rows > 4 || Cols < 1 || Cols > 4)
      PrintFatalError(R,
                      "numeric template matrix sizes must be between 1 and 4");
    Matrices |= 1U << ((Rows - 1) * 4 + Cols - 1);
  }
  std::string Shapes =
      ("__detail::intrinsic_shapes<" +
       Twine(R->getValueAsBit("VaryingScalar") ? "true" : "false") + ", " +
       Twine(Vectors) + ", " + Twine(Matrices) + ", " +
       (R->getValueAsBit("VaryingLongVector") ? "true" : "false") + ">")
          .str();
  std::string Args, VaryingArgs;
  SmallVector<unsigned> Deduced;
  for (const auto &[I, A] : llvm::enumerate(Ctx.Args)) {
    std::string T = ("T" + Twine(I)).str();
    switch (A.Kind) {
    case TK_Varying:
      Args += ", " + T;
      VaryingArgs += ", " + T;
      break;
    case TK_ElemType:
      Args += ", __detail::elem_type_t<" + T + ">";
      break;
    case TK_VaryingShape:
      Args += ", __detail::shape_argument<" + T + ">";
      VaryingArgs += ", " + T;
      break;
    default:
      continue;
    }
    Deduced.push_back(I);
  }
  std::string Result =
      "__detail::intrinsic_result_t<" + Domain + ", " + Shapes + Args + ">";
  auto ResolveType = [&](const TypeInfo &TI, const std::string &T) {
    switch (TI.Kind) {
    case TK_Varying:
      return T;
    case TK_ElemType:
      return "__detail::elem_type_t<" + T + ">";
    case TK_VaryingShape:
      return ("__detail::rebind_t<" + T + ", " + TI.ShapeElemType + ">").str();
    case TK_VaryingVector:
      return ("vector<__detail::elem_type_t<" + T + ">, " +
              Twine(TI.VectorSize) + ">")
          .str();
    case TK_Void:
      return std::string("void");
    default:
      return TI.FixedType;
    }
  };
  auto Resolve = [&](const TypeInfo &TI) { return ResolveType(TI, Result); };
  if (!Definition && !Ctx.Builtin.empty()) {
    OS << "namespace __detail {\ntemplate <typename T>\n"
       << "_HLSL_BUILTIN_ALIAS(" << Ctx.Builtin << ")\n"
       << ResolveType(Ctx.RetType, "T") << " " << R->getName() << "_builtin(";
    ListSeparator LS;
    for (const TypeInfo &A : Ctx.Args)
      OS << LS << ResolveType(A, "T");
    OS << ");\n} // namespace __detail\n";
  }
  std::string ReturnType = Resolve(Ctx.RetType);
  if (Ctx.RetType.Kind == TK_FixedType || Ctx.RetType.Kind == TK_Void)
    ReturnType = "__detail::fixed_type_t<" + Result + ", " +
                 (Ctx.RetType.Kind == TK_Void ? "void" : ReturnType) + ">";
  auto GetParamName = [&](unsigned I) {
    if (!Ctx.Body.empty())
      return ("__arg" + Twine(I)).str();
    return Ctx.Args[I].Name.empty() ? ("p" + Twine(I)).str()
                                    : Ctx.Args[I].Name.str();
  };

  if (!Definition) {
    emitDocComment(OS, R);
    OS << "// " << Ctx.FuncName << " overloads\n";
  }
  OS << "template <";
  ListSeparator LS;
  for (unsigned I : Deduced)
    OS << LS << "typename T" << I;
  OS << ">\n";
  SmallVector<StringRef> Stages;
  for (const Record *Stage : R->getValueAsListOfDefs("Stages"))
    Stages.push_back(Stage->getValueAsString("Name"));
  std::string Version = getVersionString(R->getValueAsDef("Availability"));
  if (!Definition && (!Version.empty() || !Stages.empty()))
    emitAvailability(OS, Version, false, Stages);
  if (!Definition) {
    std::vector<const Record *> DeprecatedTypes =
        R->getValueAsListOfDefs("DeprecatedScalarTypes");
    for (const Record *First : DeprecatedTypes) {
      for (const Record *Second : DeprecatedTypes) {
        if (First == Second)
          continue;
        bool GuardPair = !Guard && (First->getValueAsBit("Is16Bit") ||
                                    Second->getValueAsBit("Is16Bit"));
        if (GuardPair)
          OS << "#ifdef __HLSL_ENABLE_16_BIT\n";
        StringRef FirstName = First->getValueAsString("Name");
        StringRef SecondName = Second->getValueAsString("Name");
        OS << "__attribute__((diagnose_if(__detail::is_same<T0, " << FirstName
           << ">::value && __detail::is_same<T1, " << SecondName
           << ">::value, \"In 202x mismatched " << FirstName << "/"
           << SecondName << " lowering for " << Ctx.FuncName
           << " is deprecated. Explicitly cast parameters.\", \"warning\", "
              "\"deprecated-declarations\")))\n";
        if (GuardPair)
          OS << "#endif\n";
      }
    }
  }
  if (!Definition && llvm::count_if(Ctx.Args, [](const TypeInfo &A) {
                       return A.Kind == TK_Varying;
                     }) > 1)
    OS << "__attribute__((diagnose_if("
          "__detail::intrinsic_args<"
       << "true, true" << VaryingArgs
       << ">::HasScalar && __detail::intrinsic_args<true, true" << VaryingArgs
       << ">::HasVector, \"In 202x mismatched vector/scalar lowering for "
       << Ctx.FuncName
       << " is deprecated. Explicitly cast parameters.\", \"warning\", "
          "\"deprecated-declarations\")))\n";
  for (unsigned I : Deduced) {
    if (Definition)
      break;
    std::string To = Resolve(Ctx.Args[I]);
    if (Ctx.Args[I].Kind == TK_ElemType) {
      OS << "__attribute__((diagnose_if(__detail::intrinsic_conversion<" << To
         << ", T" << I
         << ">::VectorToScalar, \"implicit conversion turns "
            "vector to scalar\", \"warning\", \"vector-conversion\")))\n";
      OS << "__attribute__((diagnose_if(__detail::intrinsic_conversion<" << To
         << ", T" << I
         << ">::MatrixToScalar, \"implicit conversion turns "
            "matrix to scalar\", \"warning\", \"matrix-conversion\")))\n";
    }
    OS << "__attribute__((diagnose_if(__detail::intrinsic_conversion<" << To
       << ", T" << I
       << ">::TruncatesVector, \"implicit conversion truncates vector "
          "argument\", "
          "\"warning\", \"vector-conversion\")))\n";
    if (Matrices)
      OS << "__attribute__((diagnose_if(__detail::intrinsic_conversion<" << To
         << ", T" << I
         << ">::TruncatesMatrix, \"implicit conversion truncates matrix "
            "argument\", \"warning\", \"matrix-conversion\")))\n";
  }
  if (!Definition &&
      llvm::any_of(Types,
                   [](const Record *T) {
                     return T->getValueAsString("Name") == "float";
                   }) &&
      llvm::none_of(Types, [](const Record *T) {
        return T->getValueAsString("Name") == "double" ||
               T->getValueAsString("Name") == "int";
      })) {
    std::string Common =
        "typename __detail::common_type<" + Args.substr(2) + ">::Type";
    OS << "__attribute__((diagnose_if(__detail::intrinsic_conversion<" << Result
       << ", " << Common
       << ">::ConvertsDouble, \"In 202x 64 bit API lowering for "
       << Ctx.FuncName
       << " is deprecated. Explicitly cast parameters to 32 or 16 bit "
          "types.\", \"warning\", \"deprecated-declarations\")))\n";
    OS << "__attribute__((diagnose_if(__detail::intrinsic_conversion<" << Result
       << ", " << Common << ">::ConvertsInteger, \"In 202x int lowering for "
       << Ctx.FuncName
       << " is deprecated. Explicitly cast parameters to float types.\", "
          "\"warning\", \"deprecated-declarations\")))\n";
  }
  if (!Definition && Ctx.IsConvergent)
    OS << "__attribute__((convergent)) ";
  OS << ((Ctx.IsConstexpr || !Ctx.Builtin.empty()) &&
                 Ctx.RetType.Kind != TK_Void
             ? "constexpr "
             : "inline ")
     << ReturnType << " " << Ctx.FuncName << "(";
  LS = ListSeparator();
  for (const auto &[I, A] : llvm::enumerate(Ctx.Args)) {
    OS << LS
       << (is_contained(Deduced, I) ? ("T" + Twine(I)).str() : A.FixedType)
       << " " << GetParamName(I);
  }
  if (!Definition && Ctx.Builtin.empty())
    OS << ");\n\n";
  else {
    OS << ") {\n";
    if (!Ctx.Body.empty()) {
      for (const auto &[I, A] : llvm::enumerate(Ctx.Args))
        OS << "  " << Resolve(A) << " "
           << (A.Name.empty() ? ("p" + Twine(I)).str() : A.Name.str()) << " = ("
           << Resolve(A) << ")__arg" << I << ";\n";
      OS << "  " << Ctx.Body << "\n";
    } else {
      OS << "  return ";
      if (!Ctx.DetailFunc.empty())
        OS << "__detail::" << Ctx.DetailFunc;
      else {
        OS << "__detail::" << R->getName() << "_builtin";
        if (llvm::none_of(Ctx.Args, [](const TypeInfo &A) {
              return A.Kind == TK_Varying;
            }))
          OS << "<" << Result << ">";
      }
      OS << "(";
      LS = ListSeparator();
      for (const auto &[I, A] : llvm::enumerate(Ctx.Args))
        OS << LS << "(" << Resolve(A) << ")" << GetParamName(I);
      OS << ");\n";
    }
    OS << "}\n\n";
  }
  if (Guard)
    OS << "#endif\n";
}

/// Emit builtin aliases, normalizing templates, and helper forward
/// declarations.
static void emitAliasBuiltin(raw_ostream &OS, const Record *R) {
  if (usesTemplate(R)) {
    emitNumericTemplate(OS, R, false);
    return;
  }
  if (!R->getValueAsString("DetailFunc").empty() ||
      !R->getValueAsString("Body").empty())
    return;
  emitFixedSignature(OS, R);
}

/// Emit inline overloads for a single HLSLBuiltin record.
/// Skips records that are pure alias declarations.
static void emitInlineBuiltin(raw_ostream &OS, const Record *R) {
  if (R->getValueAsString("DetailFunc").empty() &&
      R->getValueAsString("Body").empty())
    return;
  if (usesTemplate(R)) {
    emitNumericTemplate(OS, R, true);
    return;
  }
  emitFixedSignature(OS, R);
}

void clang::EmitHLSLAliasIntrinsics(const RecordKeeper &Records,
                                    raw_ostream &OS) {
  OS << "// This file is auto-generated by clang-tblgen from "
        "HLSLIntrinsics.td.\n";
  OS << "// Do not edit this file directly.\n\n";

  for (const Record *R : Records.getAllDerivedDefinitions("HLSLBuiltin"))
    emitAliasBuiltin(OS, R);
}

void clang::EmitHLSLInlineIntrinsics(const RecordKeeper &Records,
                                     raw_ostream &OS) {
  OS << "// This file is auto-generated by clang-tblgen from "
        "HLSLIntrinsics.td.\n";
  OS << "// Do not edit this file directly.\n\n";

  for (const Record *R : Records.getAllDerivedDefinitions("HLSLBuiltin"))
    emitInlineBuiltin(OS, R);
}
