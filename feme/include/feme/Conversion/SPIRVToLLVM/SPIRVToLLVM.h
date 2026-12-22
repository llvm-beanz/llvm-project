//===- SPIRVToLLVM.h - spirv dialect -> llvm dialect (FeMe) -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares FeMe's `spirv` dialect -> `llvm` dialect conversion,
// which extends MLIR's stock `convert-spirv-to-llvm` with the pieces a
// module destined for LLVM's in-tree `SPIRV` backend needs and MLIR's
// conversion (written for the SPIR-V *runner*, which executes shaders on the
// host) has no reason to emit:
//
// - the target triple and data layout the SPIR-V module was compiled for,
//   as the `llvm.target_triple`/`llvm.data_layout` module attributes
//   `mlir::translateModuleToLLVMIR` forwards onto the `llvm::Module`, and
// - the `llvm.spv.*` target intrinsics that backend consumes, emitted as
//   `llvm.call_intrinsic` ops, for the SPIR-V constructs with no
//   target-independent LLVM equivalent at all (resource handles, image
//   accesses, builtin input variables).
//
// Naming those intrinsics is only meaningful once the module says which
// target it is for, which is why both live in one pass. See the "SPIR-V ->
// MLIR `llvm` dialect -> LLVM IR" section of feme/docs/Design.md.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_CONVERSION_SPIRVTOLLVM_SPIRVTOLLVM_H
#define FEME_CONVERSION_SPIRVTOLLVM_SPIRVTOLLVM_H

#include "mlir/Dialect/SPIRV/IR/SPIRVOps.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"

#include <memory>
#include <string>

namespace llvm {
class Module;
} // namespace llvm

namespace mlir {
class LLVMTypeConverter;
class Operation;
class Pass;
class RewritePatternSet;
} // namespace mlir

namespace feme {
namespace spirv {

/// Returns the LLVM target triple describing the execution environment
/// \p Module is written for: a Vulkan shader triple naming the pipeline stage
/// of its entry points (e.g. "spirv-unknown-vulkan-compute"), or an OpenCL
/// flavored one ("spirv32"/"spirv64-unknown-unknown") for `Kernel` entry
/// points, whose bitness comes from the module's addressing model.
std::string getTargetTriple(mlir::spirv::ModuleOp Module);

/// What `llvm.spv.resource.handlefrombinding` needs to know about a SPIR-V
/// resource variable -- an image, a sampler, or a storage/uniform buffer
/// block -- recovered from its declaration before the conversion drops it.
struct ResourceInfo {
  uint32_t DescriptorSet;
  uint32_t Binding;
  /// Symbol of the string global naming the resource. LLVM's SPIRV backend
  /// reads its contents to name the `OpVariable` it emits, so the name has to
  /// exist in the module as real data rather than as an attribute.
  std::string NameSymbol;
  /// The number of descriptors this binding covers: 1 for an ordinary
  /// (non-arrayed) resource, the declared length of an array-of-blocks
  /// binding (`T blocks[N]` in GLSL) or a bounded array-of-resources one
  /// (`RWBuffer<T> Buf[N]`, roadmap L12a), or `0` -- this map's own
  /// reserved sentinel, never a real Vulkan descriptor count -- for an
  /// *unbounded* array-of-resources binding (`RWBuffer<T> Buf[]`,
  /// L12a): a `spirv.rtarray` of resources has no compile-time-known
  /// length at all (its real, in-use count is a pipeline/descriptor-set-
  /// layout-time property, Vulkan's `VARIABLE_DESCRIPTOR_COUNT` binding
  /// flag, not yet threaded through by this conversion -- see roadmap
  /// L12b/L12c). Any arrayed binding's handle (bounded or unbounded,
  /// block or resource) needs which descriptor to bind, only known at its
  /// own access chain's leading (array) index, so its
  /// `spirv.mlir.addressof` is erased rather than converted (see
  /// feme::spirv::populateSPIRVToLLVMTargetPatterns's
  /// `ArrayedBlockAccessChainPattern`/`ResourceArrayAccessChainPattern`);
  /// every caller branching on `Count` must therefore compare `!= 1`
  /// rather than `> 1`, so an unbounded array's own `0` takes the same
  /// arrayed path a bounded one does.
  uint32_t Count = 1;
};

/// Resource variables, keyed by the symbol declaring them.
using ResourceInfoMap = llvm::StringMap<ResourceInfo>;

/// Recovers \p Module's resource variables, and materializes the name strings
/// their handles have to point at. Must run before the conversion, which
/// drops the declarations this reads.
ResourceInfoMap prepareResourceVariables(mlir::spirv::ModuleOp Module);

/// The address space (7 for `Input`, 8 for `Output`) a non-builtin stage-IO
/// variable's `llvm.mlir.addressof` converts to (see
/// populateSPIRVToLLVMTargetTypeConversions), keyed by the symbol declaring
/// it.
using StageIOInfoMap = llvm::StringMap<unsigned>;

/// A specialization constant's (`spirv.SpecConstant`/`spirv.
/// SpecConstantComposite`) resolved compile-time value, keyed by the symbol
/// declaring it (roadmap L7j). This ICD has no runtime specialization-info
/// override mechanism (Vulkan's `VkSpecializationInfo` is never threaded
/// through `Pipeline.cpp`'s own pipeline-creation path), so a spec
/// constant's own declared default value is the only value it could ever
/// actually take. \c Value is that value: a `mlir::TypedAttr`
/// (`mlir::IntegerAttr`/`mlir::FloatAttr`/`mlir::DenseElementsAttr`) for a
/// scalar or vector-shaped spec constant, recursively folding a vector
/// composite's own constituents (each either another spec constant's own
/// resolved value, looked up by symbol, or an inline non-specialization
/// constant already given as a real attribute) into one aggregate
/// `DenseElementsAttr`; or a plain (untyped) `mlir::ArrayAttr` -- the same
/// representation `spirv.Constant`'s own struct/array value uses (see
/// `processConstantComposite`/`StructConstantPattern`/
/// `ArrayConstantPattern`) -- for a struct/array-shaped spec constant
/// composite, one per member/element. \c Type is the value's own SPIR-V
/// type, carried separately since an `ArrayAttr` has none of its own;
/// `ReferenceOfConversionPattern` pairs the two back together when
/// materializing a replacement for a `spirv.mlir.referenceof`.
struct SpecConstantValue {
  mlir::Attribute Value;
  mlir::Type Type;
};
using SpecConstantValueMap = llvm::StringMap<SpecConstantValue>;

/// Recovers every `spirv.SpecConstant`/`spirv.SpecConstantComposite`'s
/// resolved compile-time value in \p Module (see SpecConstantValueMap),
/// keyed by symbol name. A `spirv.SpecConstantComposite` whose declared
/// type is not a vector, struct, or array (e.g. a matrix, unreached by any
/// real HLSL/CTS source this ICD's frontend surface has confirmed so far)
/// is omitted from the map rather than approximated, so
/// `ReferenceOfConversionPattern` correctly declines it instead of
/// silently miscompiling it. Must run before the conversion, the same way
/// prepareResourceVariables/prepareStageIOVariables do: by the time a
/// `spirv.mlir.referenceof` is legalized, the `spirv.
/// SpecConstant`/`SpecConstantComposite` declaration(s) it names may
/// already have been erased.
SpecConstantValueMap prepareSpecConstants(mlir::spirv::ModuleOp Module);

/// Inlines every `spirv.SpecConstantOperation` in \p Module in place
/// (roadmap H90): the op has no lowering pattern of its own anywhere
/// (neither upstream MLIR nor this project defines one), so the
/// dialect-conversion driver simply refuses to legalize it and the whole
/// conversion fails outright. Unlike `spirv.SpecConstant`/
/// `spirv.SpecConstantComposite` (see SpecConstantValueMap/
/// prepareSpecConstants above), a `spirv.SpecConstantOperation` is not a
/// declaration referenced by symbol from elsewhere -- it directly wraps
/// one real arithmetic/comparison/select op (its own single operation's
/// operands are ordinary SSA values already visible at that program
/// point, most commonly a `spirv.mlir.referenceof` of a spec constant or
/// another `spirv.SpecConstantOperation`, not values threaded through the
/// wrapping op's own operand list, which is always empty), so there is
/// nothing to "resolve" ahead of time the way a plain spec constant's
/// declared default value is: the fix is simply to unwrap it, moving its
/// one enclosed op to stand directly in its place and dropping the
/// wrapper, so that op's own already-existing SPIR-V-to-LLVM conversion
/// pattern (whichever one already handles that op kind for ordinary,
/// non-specialization-constant arithmetic) legalizes it like any other
/// instruction. Must run before the conversion, the same way
/// prepareResourceVariables/prepareStageIOVariables/prepareSpecConstants
/// do.
void inlineSpecConstantOperations(mlir::spirv::ModuleOp Module);

/// Recovers the address space of every non-builtin `Input`/`Output`
/// variable \p Module declares. Must run before the conversion: unlike a
/// resource or builtin variable, a stage-IO variable's declaration survives
/// as a real `llvm.mlir.global`, but by the time its `spirv.mlir.addressof`
/// use is legalized, `spirv.GlobalVariable` siblings earlier in the same
/// block (this one included) may already have been converted, so looking
/// its storage class back up through the (by-then-replaced) declaration is
/// not reliable -- see StageIOAddressOfPattern.
StageIOInfoMap prepareStageIOVariables(mlir::spirv::ModuleOp Module);

/// The `VK_KHR_shader_float_controls` `RoundingModeRTZ` execution mode's
/// declared bit widths (16/32/64), keyed by the entry point (`spirv.func`
/// symbol) that declared it (roadmap F15a). Absent from the map entirely for
/// an entry point that never declared the mode. Recovered from
/// `spirv.ExecutionMode` before the conversion drops it (see
/// ConvertSPIRVToLLVMPass.cpp's collectEntryPoints), since by the time an
/// arithmetic FP op's own conversion pattern runs, the execution mode may
/// already have been legalized away. `DenormFlushToZero`'s own declared
/// widths (roadmap F15b) are recovered into a distinct map of this same
/// type, since an entry point may declare either, both (for the same or
/// different widths), or neither. `DenormPreserve`'s own declared widths
/// (roadmap L456) are likewise recovered into a third map of this same
/// type: at `f32`, the one width real hardware was found (via CTS golden
/// data for plain, undecorated HLSL arithmetic) to flush subnormal
/// arithmetic results by default, this is the only way to opt back out of
/// that default and genuinely request a preserved subnormal result --
/// unlike at `f16`/`f64`, where it still only describes already-default
/// behavior, same as every other width did before L456.
///
/// `VK_KHR_shader_float_controls2`'s own `FPRoundingMode`/`FPFastMathMode`
/// decorations (roadmap F15c) need no map of this kind at all: unlike this
/// whole-entry-point execution mode, they are per-instruction decorations
/// MLIR's deserializer already attaches directly to the individual
/// `spirv.FAdd`/etc. op they decorate, so the arithmetic op conversion
/// patterns below read them straight off \p Op, with no separate
/// before-conversion collection pass needed.
using FloatControlInfoMap = llvm::StringMap<llvm::SmallVector<unsigned, 3>>;

/// `VK_KHR_shader_float_controls2`'s own `FPFastMathDefault` execution mode
/// (roadmap F15d): unlike `FPRoundingMode`/`FPFastMathMode` above, this is a
/// whole-entry-point default -- one `spirv.ExecutionModeId` per
/// floating-point type the entry point declares a default `FPFastMathMode`
/// for -- rather than a per-instruction decoration, so it does need a
/// before-conversion collection pass the same way `RoundingModeRTZWidths`
/// does: an arithmetic op's own conversion pattern only ever sees the op
/// itself, not the module-level `spirv.ExecutionModeId` that names its
/// type's default. Keyed by entry point, then by that type's bit width
/// (16/32/64); absent from the inner map entirely for a width the entry
/// point declared no default for. An arithmetic op of that width carrying
/// its own `fp_fast_math_mode` decoration still takes priority over this
/// default for that one instruction, the same "decoration overrides
/// entry-point-wide default" precedence `RoundingModeRTZWidths`/
/// `FPRoundingMode` already established for `RoundingModeRTZ`.
using FastMathDefaultMap =
    llvm::StringMap<llvm::DenseMap<unsigned, mlir::spirv::FPFastMathMode>>;

/// Adds the type conversions the patterns below rely on to \p TypeConverter,
/// which must already have been populated with
/// `mlir::populateSPIRVToLLVMTypeConversion`: they take precedence over the
/// conversions registered before them.
void populateSPIRVToLLVMTargetTypeConversions(
    mlir::LLVMTypeConverter &TypeConverter);

/// Populates \p Patterns with FeMe's own `spirv` -> `llvm` dialect
/// conversion patterns: the ones MLIR has none for at all, plus the ones
/// where MLIR's conversion targets the SPIR-V runner rather than LLVM's
/// SPIRV backend. They are given a higher benefit than MLIR's, so they win
/// wherever both apply, and are meant to be used alongside (not instead of)
/// `mlir::populateSPIRVToLLVMConversionPatterns`.
/// \p Resources must have been collected by prepareResourceVariables, and
/// \p StageIOVariables by prepareStageIOVariables; both must outlive
/// \p Patterns. \p SpecConstants must have been collected by
/// prepareSpecConstants, likewise outliving \p Patterns. \p
/// RoundingModeRTZWidths and \p DenormFlushToZeroWidths, likewise outliving
/// \p Patterns, are recovered by ConvertSPIRVToLLVMPass.cpp's
/// collectEntryPoints -- FeMe's own pass, not this file, since they are read
/// from `spirv.ExecutionMode`, an op outside a `spirv.func` body these
/// per-op conversion patterns otherwise never see. \p DenormPreserveWidths,
/// likewise recovered by collectEntryPoints (roadmap L456), is the only way
/// to opt a `f32` arithmetic op back out of the flush-by-default behavior
/// \p DenormFlushToZeroWidths's own comment describes.
/// \p FastMathDefaults, likewise recovered by collectEntryPoints (this time
/// from `spirv.ExecutionModeId`), is `FPFastMathDefault`'s own per-type
/// default (roadmap F15d).
void populateSPIRVToLLVMTargetPatterns(
    const mlir::LLVMTypeConverter &TypeConverter,
    mlir::RewritePatternSet &Patterns, const ResourceInfoMap &Resources,
    const StageIOInfoMap &StageIOVariables,
    const SpecConstantValueMap &SpecConstants,
    const FloatControlInfoMap &RoundingModeRTZWidths,
    const FloatControlInfoMap &DenormFlushToZeroWidths,
    const FloatControlInfoMap &DenormPreserveWidths,
    const FastMathDefaultMap &FastMathDefaults);

/// Adds the `bf16` (carried as its `i16` bit pattern) and
/// `!spirv.coopmatrix` (a wave-uniform, row-major `vector<R*C x T>`) type
/// conversions CooperativeMatrix.cpp's patterns rely on. Like
/// populateSPIRVToLLVMTargetTypeConversions, these take precedence over the
/// conversions registered before them.
void populateCooperativeMatrixTypeConversions(
    mlir::LLVMTypeConverter &TypeConverter);

/// Populates \p Patterns with the SPV_KHR_cooperative_matrix,
/// SPV_KHR_bfloat16 and SPV_EXT_float8 conversion patterns (see "Cooperative
/// matrices" in feme/docs/FeMeVulkanDesign.md). They outrank every other
/// FeMe pattern but only match ops on those types.
void populateCooperativeMatrixPatterns(
    const mlir::LLVMTypeConverter &TypeConverter,
    mlir::RewritePatternSet &Patterns);

/// Splits every conversion carrying SPV_EXT_cooperative_matrix_maintenance1's
/// `CooperativeMatrixTransposeEXT` decoration (other than
/// `OpCooperativeMatrixConvertUseEXT` itself) into the undecorated conversion
/// followed by a transposing `OpCooperativeMatrixConvertUseEXT`, so the
/// conversion patterns only see the transpose in one place.
void splitCooperativeMatrixTransposes(mlir::spirv::ModuleOp Module);

/// Creates the pass converting every `spirv.module` nested in a builtin
/// module into the `llvm` dialect, targeting LLVM's in-tree `SPIRV` backend.
/// This is a superset of MLIR's own `convert-spirv-to-llvm` -- see this
/// file's header comment for what it adds.
std::unique_ptr<mlir::Pass> createConvertSPIRVToLLVMPass();

/// The `feme-opt`/`--pass-pipeline` name of the pass above.
llvm::StringRef getConvertSPIRVToLLVMPassArgument();

/// The name of the `llvm.mlir.global` attribute the stage-IO global variable
/// pattern (see populateSPIRVToLLVMTargetPatterns) records a non-builtin
/// `Input`/`Output` variable's `Location`/`Component`/`Index`/interpolation/
/// per-primitive/per-patch decorations under: an `ArrayAttr` of `ArrayAttr`s,
/// each inner one an `(i32 decoration, i32 arg...)` tuple in the same shape
/// `!spirv.Decorations` metadata uses (see
/// `llvm/lib/Target/SPIRV/SPIRVUtils.cpp`'s `buildOpSpirvDecorations`).
/// `attachStageIODecorations` converts this attribute into that real LLVM
/// metadata once a genuine `llvm::Module` exists to attach it to.
llvm::StringRef getStageIODecorationsAttrName();

/// A non-builtin stage-IO global's decorations (see
/// getStageIODecorationsAttrName), keyed by the `llvm.mlir.global`'s symbol
/// name.
using StageIODecorationsMap = llvm::StringMap<mlir::ArrayAttr>;

/// Collects every `llvm.mlir.global` in \p Module (the `llvm` dialect module
/// `createConvertSPIRVToLLVMPass` produces) carrying a
/// getStageIODecorationsAttrName() attribute, keyed by symbol name. Must run
/// before `mlir::translateModuleToLLVMIR`, whose result
/// attachStageIODecorations re-attaches this information to: that translation
/// has no way to carry an attribute it does not understand from a dialect it
/// has no `LLVMTranslationDialectInterface` for.
StageIODecorationsMap collectStageIODecorations(mlir::Operation *Module);

/// Re-attaches \p Decorations (from collectStageIODecorations, run on the
/// `llvm` dialect module \p LLVMModule was translated from) as
/// `!spirv.Decorations` metadata on the matching `llvm::GlobalVariable`s in
/// \p LLVMModule, looked up by name. A no-op for any name \p LLVMModule does
/// not declare a global under (e.g. one dead-code-eliminated during
/// translation).
void attachStageIODecorations(const StageIODecorationsMap &Decorations,
                              llvm::Module &LLVMModule);

/// The name of the `llvm.mlir.global` attribute the stage-IO global variable
/// pattern (see populateSPIRVToLLVMTargetPatterns) records a builtin
/// interface block's (e.g. `gl_PerVertex`) own *per-member* decorations
/// under (roadmap H2c): an `ArrayAttr` of `(memberIndex, tuples...)`
/// entries, one per struct member carrying a recognized decoration, where
/// `tuples` is itself an `ArrayAttr` of `(i32 decoration, i32 arg...)`
/// tuples in the same shape getStageIODecorationsAttrName()'s whole-variable
/// attribute uses. Unlike that whole-variable attribute -- which
/// `attachStageIODecorations` turns into the real `!spirv.Decorations`
/// metadata LLVM's SPIRV backend understands -- this is a FeMe-internal
/// encoding with no backend equivalent (SPIR-V's own `OpMemberDecorate`
/// decorates a *type*, not a global variable, so there is nothing for the
/// backend to attach a per-member decoration to at the global-variable
/// granularity this metadata channel uses); it exists purely for
/// `feme::graphics::CanonicalizeStagePass` (roadmap H2d) to recover which
/// system value/`Location` each member of an interface block corresponds
/// to.
llvm::StringRef getStageIOMemberDecorationsAttrName();

/// A builtin interface block's per-member decorations (see
/// getStageIOMemberDecorationsAttrName), keyed by the `llvm.mlir.global`'s
/// symbol name.
using StageIOMemberDecorationsMap = llvm::StringMap<mlir::ArrayAttr>;

/// Collects every `llvm.mlir.global` in \p Module carrying a
/// getStageIOMemberDecorationsAttrName() attribute, keyed by symbol name.
/// Must run before `mlir::translateModuleToLLVMIR`, the same way
/// collectStageIODecorations does, and for the same reason.
StageIOMemberDecorationsMap
collectStageIOMemberDecorations(mlir::Operation *Module);

/// Re-attaches \p MemberDecorations (from collectStageIOMemberDecorations,
/// run on the `llvm` dialect module \p LLVMModule was translated from) as
/// `feme.spirv.MemberDecorations` metadata on the matching
/// `llvm::GlobalVariable`s in \p LLVMModule, looked up by name. A no-op for
/// any name \p LLVMModule does not declare a global under.
void attachStageIOMemberDecorations(
    const StageIOMemberDecorationsMap &MemberDecorations,
    llvm::Module &LLVMModule);

/// (Roadmap L206) The name of the `llvm.mlir.global` attribute the stage-IO
/// global variable pattern (see populateSPIRVToLLVMTargetPatterns) records
/// a non-builtin `Input`/`Output` variable's *true* SPIR-V-declared
/// signedness under, for the one case that otherwise-erased signedness bit
/// still matters: a genuinely `OpTypeInt 16 1`-typed (signed) scalar/
/// vector/array element (`OpTypeInt 16 0`, unsigned, or any other bit
/// width, never sets this -- see `isSignedInt16LeafType`'s own comment for
/// why only this one case is tracked). Present (a `UnitAttr`) only when
/// true, mirroring `StageIOFlagDecorations`' own boolean-decoration
/// encoding; absent means "not a signed 16-bit integer", which is also the
/// correct default for every stage-IO variable this bit does not apply to.
/// `CanonicalizeStage.cpp`'s `storeStageIOValue` reads the resulting
/// `!feme.spirv.Int16Signed` metadata (once attached by
/// `attachStageIOInt16Signedness` below) to choose `sext` over its own
/// default `zext` when widening such an element's raw 16-bit value to the
/// 32-bit slot `StageStorage` actually addresses -- see roadmap L206's own
/// row for the full root-cause narrative (SPIR-V's `OpTypeInt` signedness
/// operand does not otherwise survive `SPIRVToLLVMPatterns.cpp`'s
/// conversion at all, since LLVM's own integer types carry no such bit).
llvm::StringRef getStageIOInt16SignednessAttrName();

/// A non-builtin stage-IO global that is a genuinely signed 16-bit integer
/// (see getStageIOInt16SignednessAttrName), keyed by the `llvm.mlir.global`'s
/// symbol name -- a name's mere presence in this set is the whole signal
/// (there is no "explicitly unsigned" entry, matching the attribute's own
/// absence-means-false convention).
using StageIOInt16SignednessSet = llvm::StringSet<>;

/// Collects every `llvm.mlir.global` in \p Module carrying a
/// getStageIOInt16SignednessAttrName() attribute, keyed by symbol name.
/// Must run before `mlir::translateModuleToLLVMIR`, the same way
/// collectStageIODecorations does, and for the same reason.
StageIOInt16SignednessSet
collectStageIOInt16Signedness(mlir::Operation *Module);

/// Re-attaches \p SignedNames (from collectStageIOInt16Signedness, run on
/// the `llvm` dialect module \p LLVMModule was translated from) as an
/// empty `!feme.spirv.Int16Signed` metadata node (presence alone is the
/// signal) on the matching `llvm::GlobalVariable`s in \p LLVMModule, looked
/// up by name. A no-op for any name \p LLVMModule does not declare a
/// global under.
void attachStageIOInt16Signedness(const StageIOInt16SignednessSet &SignedNames,
                                  llvm::Module &LLVMModule);

/// (Roadmap L419(j)) The name of the `llvm.mlir.global` attribute the
/// stage-IO global variable pattern records a plain (non-block) `Input`/
/// `Output` variable's own *genuine SPIR-V matrix* type under -- true only
/// when the variable's declared type is (an array of) `spirv.matrix`,
/// never for an ordinary narrow-vector array (`vec3 var[N]`), even though
/// both erase to the identical `llvm` dialect/LLVM IR array-of-vector
/// shape once `getTypeConverter()->convertType` runs (see
/// `isNarrowMatrixLeafType`'s own comment). The SPIR-V spec permits a
/// `MatrixStride` decoration only on a `Block`/`BufferBlock` struct
/// member, never on a bare `Input`/`Output` interface variable, so a
/// genuine matrix's own per-column (row-major: per-row) stride can only
/// ever be the type's own tight, ABI-padding-free one -- but a plain
/// array-of-vectors varying's per-element stride is governed by the
/// *array*'s own (potentially padded) `DataLayout`-determined stride
/// instead, which may or may not agree. `CanonicalizeStage.cpp`'s
/// `resolveOffsetWithinElement` needs exactly this one bit back (see its
/// own comment) to know which of those two cases it is looking at --
/// SPIR-V's own matrix-vs-array distinction is otherwise fully erased by
/// this conversion, with no surviving decoration or type-shape signal left
/// to recover it from downstream. Present (a `UnitAttr`) only when true,
/// mirroring getStageIOInt16SignednessAttrName()'s own convention; absent
/// means "not a genuine matrix", the correct default for every ordinary
/// array-of-vectors stage-IO variable.
llvm::StringRef getStageIONarrowMatrixAttrName();

/// A non-builtin stage-IO global that is a genuine SPIR-V matrix (see
/// getStageIONarrowMatrixAttrName), keyed by the `llvm.mlir.global`'s
/// symbol name -- a name's mere presence in this set is the whole signal,
/// matching getStageIOInt16SignednessAttrName()'s own set-based encoding.
using StageIONarrowMatrixSet = llvm::StringSet<>;

/// Collects every `llvm.mlir.global` in \p Module carrying a
/// getStageIONarrowMatrixAttrName() attribute, keyed by symbol name. Must
/// run before `mlir::translateModuleToLLVMIR`, the same way
/// collectStageIOInt16Signedness does, and for the same reason.
StageIONarrowMatrixSet collectStageIONarrowMatrix(mlir::Operation *Module);

/// Re-attaches \p MatrixNames (from collectStageIONarrowMatrix, run on the
/// `llvm` dialect module \p LLVMModule was translated from) as an empty
/// `!feme.spirv.NarrowMatrix` metadata node (presence alone is the signal)
/// on the matching `llvm::GlobalVariable`s in \p LLVMModule, looked up by
/// name. A no-op for any name \p LLVMModule does not declare a global
/// under.
void attachStageIONarrowMatrix(const StageIONarrowMatrixSet &MatrixNames,
                               llvm::Module &LLVMModule);

} // namespace spirv
} // namespace feme

#endif // FEME_CONVERSION_SPIRVTOLLVM_SPIRVTOLLVM_H
