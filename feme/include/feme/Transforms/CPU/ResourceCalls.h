//===- ResourceCalls.h - `feme.cpu.resource.*` call helpers ------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares the creation and recognition helpers for the canonical,
// type-mangled `feme.cpu.resource.*` calls described in the "Lowering"
// subsection of the "Resource Model" section of feme/docs/FeMeCPUDesign.md.
// `feme::cpu::ResourceLoweringPass` is the only current producer of these
// calls; later phases (widening, wave lowering, the entry wrapper) and the
// eventual `ResourceCallOptimizationPass` are consumers, which is why the
// shape is centralized here rather than duplicated at each use site.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_CPU_RESOURCECALLS_H
#define FEME_TRANSFORMS_CPU_RESOURCECALLS_H

#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Value.h"

#include <optional>

namespace llvm {
class CallInst;
class Function;
class IRBuilderBase;
class Module;
class Type;
} // namespace llvm

namespace feme::cpu {

/// Which canonical resource access a `feme.cpu.resource.*` call performs.
/// See "Lowering" in feme/docs/FeMeCPUDesign.md: typed-buffer accesses go
/// through the format-aware `Typed` family, keyed by descriptor index and
/// element index; raw and structured buffers -- which have no runtime
/// format to convert -- share the `Raw` family, keyed by descriptor index
/// and a byte offset (an already-computed `element_index * Stride` for a
/// structured buffer, or the byte address itself for an unstructured one).
enum class ResourceCallKind : uint8_t {
  LoadTyped,
  StoreTyped,
  LoadRaw,
  StoreRaw,
  /// `feme.cpu.resource.residency.typed.i32`: the tile-residency status (all
  /// ones fully mapped, zero otherwise) of the `LoadTyped` with the same
  /// operands. Shaped and matched like a load returning `i32`. Raw and
  /// structured loads have none: stock WARP always reports them fully mapped.
  ResidencyTyped,
  /// `feme.cpu.resource.atomic.add.typed.i32` (roadmap H8w): a storage
  /// texel buffer RMW atomic (`OpAtomicIAdd` against an
  /// `OpImageTexelPointer` whose own image operand has `Dim == Buffer`,
  /// the identical SPIR-V shape roadmap H8v's storage-*image* atomics use
  /// -- a texel buffer's own atomic is not, as roadmap H8w originally
  /// guessed, an ordinary `OpAccessChain`-derived-pointer atomic).
  /// Addressed by descriptor index and element index exactly like
  /// `LoadTyped`/`StoreTyped`, since `OpImageTexelPointer`'s own
  /// `Coordinate` operand for a 1D buffer image is a single scalar index,
  /// not an (x, y) pair. Returns the value that was in memory immediately
  /// before the add, matching `OpAtomicIAdd`'s own result semantics.
  AtomicAddTyped,
  /// `feme.cpu.resource.atomic.sub.typed.i32` (roadmap H8w):
  /// `OpAtomicISub`'s counterpart to `AtomicAddTyped`.
  AtomicSubTyped,
  /// `feme.cpu.resource.atomic.and.typed.i32` (roadmap H8w): `OpAtomicAnd`'s
  /// counterpart to `AtomicAddTyped`.
  AtomicAndTyped,
  /// `feme.cpu.resource.atomic.or.typed.i32` (roadmap H8w): `OpAtomicOr`'s
  /// counterpart to `AtomicAddTyped`.
  AtomicOrTyped,
  /// `feme.cpu.resource.atomic.xor.typed.i32` (roadmap H8w): `OpAtomicXor`'s
  /// counterpart to `AtomicAddTyped`.
  AtomicXorTyped,
  /// `feme.cpu.resource.atomic.smax.typed.i32` (roadmap H8w):
  /// `OpAtomicSMax`'s counterpart to `AtomicAddTyped` -- a signed maximum.
  AtomicSMaxTyped,
  /// `feme.cpu.resource.atomic.smin.typed.i32` (roadmap H8w):
  /// `OpAtomicSMin`'s counterpart to `AtomicAddTyped` -- a signed minimum.
  AtomicSMinTyped,
  /// `feme.cpu.resource.atomic.umax.typed.i32` (roadmap H8w):
  /// `OpAtomicUMax`'s counterpart to `AtomicAddTyped` -- an unsigned
  /// maximum.
  AtomicUMaxTyped,
  /// `feme.cpu.resource.atomic.umin.typed.i32` (roadmap H8w):
  /// `OpAtomicUMin`'s counterpart to `AtomicAddTyped` -- an unsigned
  /// minimum.
  AtomicUMinTyped,
  /// `feme.cpu.resource.atomic.exchange.typed.i32` (roadmap H8w):
  /// `OpAtomicExchange`'s counterpart to `AtomicAddTyped` -- an
  /// unconditional swap.
  AtomicExchangeTyped,
  /// `feme.cpu.resource.atomic.compare_exchange.typed.i32` (roadmap H8w):
  /// `OpAtomicCompareExchange`'s counterpart to `AtomicAddTyped`, taking an
  /// extra comparator operand (see `MatchedResourceCall::Comparator`)
  /// before the value -- the memory word is only replaced with the value
  /// when it currently equals the comparator, but the value returned is
  /// always the pre-op value either way, matching
  /// `OpAtomicCompareExchange`'s own result semantics.
  AtomicCompareExchangeTyped,
  /// `feme.cpu.resource.atomic.add.raw.i32` (roadmap H8x): an ordinary
  /// storage-buffer/direct-field-storage-block RMW atomic (`OpAtomicIAdd`
  /// against a plain `OpAccessChain`-derived pointer into a
  /// `HandleKind::Storage`/`StorageStruct` handle, *not* an
  /// `OpImageTexelPointer` -- see `AtomicAddTyped`'s own doc for that,
  /// distinct, shape). Addressed by descriptor index and *byte offset*,
  /// exactly like `LoadRaw`/`StoreRaw`, since an ordinary storage buffer has
  /// no per-format element-size table the way a typed/texel buffer does --
  /// the offset is already `element_index * Stride` (a `Storage` handle) or
  /// the field's own declared struct offset (a `StorageStruct` handle),
  /// computed the identical way `lowerRawPointerUses` already computes it
  /// for a plain load/store. Returns the value that was in memory
  /// immediately before the add, matching `OpAtomicIAdd`'s own result
  /// semantics.
  AtomicAddRaw,
  /// `feme.cpu.resource.atomic.sub.raw.i32` (roadmap H8x): `OpAtomicISub`'s
  /// counterpart to `AtomicAddRaw`.
  AtomicSubRaw,
  /// `feme.cpu.resource.atomic.and.raw.i32` (roadmap H8x): `OpAtomicAnd`'s
  /// counterpart to `AtomicAddRaw`.
  AtomicAndRaw,
  /// `feme.cpu.resource.atomic.or.raw.i32` (roadmap H8x): `OpAtomicOr`'s
  /// counterpart to `AtomicAddRaw`.
  AtomicOrRaw,
  /// `feme.cpu.resource.atomic.xor.raw.i32` (roadmap H8x): `OpAtomicXor`'s
  /// counterpart to `AtomicAddRaw`.
  AtomicXorRaw,
  /// `feme.cpu.resource.atomic.smax.raw.i32` (roadmap H8x): `OpAtomicSMax`'s
  /// counterpart to `AtomicAddRaw` -- a signed maximum.
  AtomicSMaxRaw,
  /// `feme.cpu.resource.atomic.smin.raw.i32` (roadmap H8x): `OpAtomicSMin`'s
  /// counterpart to `AtomicAddRaw` -- a signed minimum.
  AtomicSMinRaw,
  /// `feme.cpu.resource.atomic.umax.raw.i32` (roadmap H8x): `OpAtomicUMax`'s
  /// counterpart to `AtomicAddRaw` -- an unsigned maximum.
  AtomicUMaxRaw,
  /// `feme.cpu.resource.atomic.umin.raw.i32` (roadmap H8x): `OpAtomicUMin`'s
  /// counterpart to `AtomicAddRaw` -- an unsigned minimum.
  AtomicUMinRaw,
  /// `feme.cpu.resource.atomic.exchange.raw.i32` (roadmap H8x):
  /// `OpAtomicExchange`'s counterpart to `AtomicAddRaw` -- an unconditional
  /// swap.
  AtomicExchangeRaw,
  /// `feme.cpu.resource.atomic.compare_exchange.raw.i32` (roadmap H8x):
  /// `OpAtomicCompareExchange`'s counterpart to `AtomicAddRaw`, taking an
  /// extra comparator operand (see `MatchedResourceCall::Comparator`)
  /// before the value -- the memory word is only replaced with the value
  /// when it currently equals the comparator, but the value returned is
  /// always the pre-op value either way, matching
  /// `OpAtomicCompareExchange`'s own result semantics.
  AtomicCompareExchangeRaw,
  /// `feme.cpu.resource.getdimensions.typed.i32` (roadmap H144): a typed
  /// buffer's own (`Buffer<T>`/`RWBuffer<T>`) `GetDimensions(out uint
  /// numElements)` -- SPIR-V `OpImageQuerySize` against a `Dim::Buffer`
  /// image handle (`feme::spirv::ImageQuerySizePattern`'s `.x`-width
  /// branch), unlike every other kind above (all keyed by a per-element
  /// index/byte offset into an already-bound resource). Takes no offset
  /// and no stored value -- only the leading (heap, heap_count,
  /// descriptor_index) operands plus the trailing mask, always returning
  /// `i32` regardless of the buffer's own declared element type (unlike
  /// `LoadTyped`'s `ElementType`-typed result) -- `getOrInsertResourceCall`/
  /// `createCall`'s shared operand-building logic special-cases this one
  /// kind to omit the offset parameter both kinds otherwise always carry.
  /// Participates in per-lane masking for non-uniform descriptor queries.
  GetDimensionsTyped,
  /// `feme.cpu.resource.getdimensions.raw.i32` (roadmap H160, extended by
  /// L124(a)): a raw or structured buffer's own (`ByteAddressBuffer`/
  /// `StructuredBuffer<T>`, and their `RW`/`Append`/`Consume` variants)
  /// `GetDimensions` -- SPIR-V `OpArrayLength` against the bound
  /// storage-buffer handle's own runtime-array member. Shaped like
  /// `LoadRaw` (leading (heap, heap_count, descriptor_index) operands, no
  /// stored value) but with *two* trailing `i64` operands ahead of the
  /// mask instead of one: the runtime array's own element stride in
  /// bytes (a compile-time constant threaded through from
  /// `BoundHandle::Stride` for a one-member wrapper handle, or derived
  /// fresh from the array's own element type for a real multi-field
  /// block -- see `createGetDimensionsRaw`'s own doc), and a byte prefix
  /// to subtract from the descriptor's own declared size before dividing
  /// by that stride (`0` for a one-member wrapper handle, whose runtime
  /// array starts at byte 0; the array member's own declared byte offset
  /// for a real multi-field block, whose array does not). The result is
  /// always `i32` (the element count) regardless of the buffer's own
  /// declared element type, exactly like `GetDimensionsTyped`'s own
  /// return-type override.
  GetDimensionsRaw,
  /// Updates a structured UAV's associated counter by +1 or -1. The
  /// increment returns the old value; the decrement returns the new value.
  /// Uses the atomic call shape with a reserved zero byte offset.
  AtomicUpdateCounter,
};

/// Returns whether \p Kind reads or writes through the resource.
bool isLoad(ResourceCallKind Kind);

/// Returns whether \p Kind is one of the `Atomic*Typed`/`Atomic*Raw` kinds
/// above: reads *and* writes through the resource in a single call, unlike
/// every `Load*`/`Store*` kind (see
/// `MemoryEffects::argMemOnly(ModRefInfo::ModRef)` in
/// `getOrInsertResourceCall`'s own comment for why this needs its own
/// category rather than reusing `isLoad`).
bool isAtomic(ResourceCallKind Kind);

/// Returns whether \p Kind is `AtomicCompareExchangeTyped` or
/// `AtomicCompareExchangeRaw` (roadmap H8x): the only two kinds taking an
/// extra leading comparator operand ahead of the value, unlike every other
/// `Atomic*` kind (see `MatchedResourceCall::Comparator`'s own doc).
bool isCompareExchange(ResourceCallKind Kind);

/// The heap/root-constant operands every `feme.cpu.resource.*` call carries
/// alongside its access-specific operands (see "Lowering": "The heap
/// operands come from new function parameters"). These are always values
/// already available in the caller -- typically the trailing parameters
/// `feme::cpu::addResourceEnvParams` appends to a rewritten function.
struct ResourceCallEnv {
  llvm::Value *ResourceHeap = nullptr;
  llvm::Value *ResourceHeapCount = nullptr;
  llvm::Value *SamplerHeap = nullptr;
  llvm::Value *SamplerHeapCount = nullptr;
  llvm::Value *RootConstants = nullptr;
  llvm::Value *RootConstantSize = nullptr;
  /// The image heap/count (roadmap R30): appended alongside the other
  /// fields whenever `feme::cpu::ResourceLoweringPass` grows a function's
  /// signature at all (see that pass's `addResourceEnvParams`), even for a
  /// function with no image access of its own -- the same "always appended"
  /// convention `SamplerHeap`/`RootConstants` already follow.
  llvm::Value *ImageHeap = nullptr;
  llvm::Value *ImageHeapCount = nullptr;
};

/// The result of successfully matching a call against the canonical
/// `feme.cpu.resource.*` shape (see `matchResourceCall`).
struct MatchedResourceCall {
  ResourceCallKind Kind;
  llvm::CallInst *Call = nullptr;
  /// The element type a typed access converts to/from, or the raw access's
  /// value type.
  llvm::Type *ElementType = nullptr;
  ResourceCallEnv Env;
  llvm::Value *DescriptorIndex = nullptr;
  /// The element index (`Typed`), byte offset (`Raw`), or raw-query stride.
  /// Null for a typed-buffer dimension query.
  llvm::Value *Offset = nullptr;
  /// Raw dimension queries only: byte prefix preceding the runtime array.
  llvm::Value *PrefixOffset = nullptr;
  /// The stored value operand, for `StoreTyped`/`StoreRaw`; the RMW/xchg
  /// value operand, for every `Atomic*Typed` kind (roadmap H8w); null for a
  /// load.
  llvm::Value *StoredValue = nullptr;
  /// `AtomicCompareExchangeTyped` (roadmap H8w) only: the comparator
  /// operand; null for every other kind, including every other atomic
  /// kind.
  llvm::Value *Comparator = nullptr;
  llvm::Value *Mask = nullptr;
};

/// Returns the type-mangled `feme.cpu.resource.*` name for \p Kind and
/// \p ElementType, e.g. `feme.cpu.resource.load.typed.v4f32` -- the literal
/// example in "Lowering". Asserts \p ElementType is one of the scalar/vector
/// types the canonical calls support (see the "Descriptor formats" section:
/// integer/floating-point scalars and fixed vectors of them).
std::string mangleResourceCallName(ResourceCallKind Kind,
                                   llvm::Type *ElementType);

/// Gets (inserting if absent) the `feme.cpu.resource.*` declaration for
/// \p Kind and \p ElementType in \p M, with the canonical signature and
/// memory-effect attributes "Lowering" describes (an ordinary declaration
/// rather than an intrinsic, since these are FeMe-private helpers, not part
/// of LLVM's IR vocabulary).
llvm::Function *getOrInsertResourceCall(llvm::Module &M, ResourceCallKind Kind,
                                        llvm::Type *ElementType);

/// Builds a `feme.cpu.resource.load.typed.*` call reading the element at
/// \p ElementIndex through descriptor \p DescriptorIndex, returning
/// \p ElementType.
llvm::CallInst *createTypedLoad(llvm::IRBuilderBase &Builder,
                                const ResourceCallEnv &Env,
                                llvm::Value *DescriptorIndex,
                                llvm::Value *ElementIndex, llvm::Value *Mask,
                                llvm::Type *ElementType,
                                const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.store.typed.*` call writing \p StoredValue to
/// the element at \p ElementIndex through descriptor \p DescriptorIndex.
llvm::CallInst *createTypedStore(llvm::IRBuilderBase &Builder,
                                 const ResourceCallEnv &Env,
                                 llvm::Value *DescriptorIndex,
                                 llvm::Value *ElementIndex,
                                 llvm::Value *StoredValue, llvm::Value *Mask);

/// Builds a `feme.cpu.resource.getdimensions.typed.i32` call (roadmap
/// H144): a typed buffer's own element count through descriptor
/// \p DescriptorIndex -- see `ResourceCallKind::GetDimensionsTyped`'s own
/// doc for why this takes no element index/offset, unlike every other
/// `create*` builder above.
llvm::CallInst *createGetDimensionsTyped(llvm::IRBuilderBase &Builder,
                                         const ResourceCallEnv &Env,
                                         llvm::Value *DescriptorIndex,
                                         llvm::Value *Mask,
                                         const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.getdimensions.raw.i32` call (roadmap H160,
/// extended by L124(a)): a raw or structured buffer's own element count
/// through descriptor \p DescriptorIndex, computed at runtime as
/// `(descriptor's declared byte size - \p PrefixOffset) / \p Stride`
/// (clamped to `0` if the subtraction would underflow) -- see
/// `ResourceCallKind::GetDimensionsRaw`'s own doc for why this takes both a
/// stride and a prefix-byte-offset operand (rather than a byte offset, as
/// `createRawLoad`/`createRawStore` do) and always returns `i32`. Pass `0`
/// for \p PrefixOffset when the handle's runtime array starts at the very
/// beginning of the descriptor (`HandleKind::Storage`'s own one-member
/// wrapper shape).
llvm::CallInst *createGetDimensionsRaw(llvm::IRBuilderBase &Builder,
                                       const ResourceCallEnv &Env,
                                       llvm::Value *DescriptorIndex,
                                       llvm::Value *Stride,
                                       llvm::Value *PrefixOffset,
                                       llvm::Value *Mask,
                                       const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.load.raw.*` call reading a value of type
/// \p ElementType at \p ByteOffset through descriptor \p DescriptorIndex.
llvm::CallInst *createRawLoad(llvm::IRBuilderBase &Builder,
                              const ResourceCallEnv &Env,
                              llvm::Value *DescriptorIndex,
                              llvm::Value *ByteOffset, llvm::Value *Mask,
                              llvm::Type *ElementType,
                              const llvm::Twine &Name = "");

/// Builds the residency-status call of the typed load \p Load, a
/// `feme.cpu.resource.load.typed.*` call.
llvm::CallInst *createResidencyStatus(llvm::IRBuilderBase &Builder,
                                      const llvm::CallInst &Load,
                                      const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.store.raw.*` call writing \p StoredValue at
/// \p ByteOffset through descriptor \p DescriptorIndex.
llvm::CallInst *createRawStore(llvm::IRBuilderBase &Builder,
                               const ResourceCallEnv &Env,
                               llvm::Value *DescriptorIndex,
                               llvm::Value *ByteOffset,
                               llvm::Value *StoredValue, llvm::Value *Mask);

llvm::CallInst *createAtomicUpdateCounter(llvm::IRBuilderBase &Builder,
                                          const ResourceCallEnv &Env,
                                          llvm::Value *DescriptorIndex,
                                          llvm::Value *Delta, llvm::Value *Mask,
                                          const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.add.typed.i32` call (roadmap H8w):
/// performs `*element += Value` at \p ElementIndex through descriptor
/// \p DescriptorIndex, returning the pre-op value.
llvm::CallInst *createAtomicAddTyped(llvm::IRBuilderBase &Builder,
                                     const ResourceCallEnv &Env,
                                     llvm::Value *DescriptorIndex,
                                     llvm::Value *ElementIndex,
                                     llvm::Value *Val, llvm::Value *Mask,
                                     const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.sub.typed.i32` call (roadmap H8w).
/// See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicSubTyped(llvm::IRBuilderBase &Builder,
                                     const ResourceCallEnv &Env,
                                     llvm::Value *DescriptorIndex,
                                     llvm::Value *ElementIndex,
                                     llvm::Value *Val, llvm::Value *Mask,
                                     const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.and.typed.i32` call (roadmap H8w).
/// See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicAndTyped(llvm::IRBuilderBase &Builder,
                                     const ResourceCallEnv &Env,
                                     llvm::Value *DescriptorIndex,
                                     llvm::Value *ElementIndex,
                                     llvm::Value *Val, llvm::Value *Mask,
                                     const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.or.typed.i32` call (roadmap H8w). See
/// `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicOrTyped(llvm::IRBuilderBase &Builder,
                                    const ResourceCallEnv &Env,
                                    llvm::Value *DescriptorIndex,
                                    llvm::Value *ElementIndex,
                                    llvm::Value *Val, llvm::Value *Mask,
                                    const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.xor.typed.i32` call (roadmap H8w).
/// See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicXorTyped(llvm::IRBuilderBase &Builder,
                                     const ResourceCallEnv &Env,
                                     llvm::Value *DescriptorIndex,
                                     llvm::Value *ElementIndex,
                                     llvm::Value *Val, llvm::Value *Mask,
                                     const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.smax.typed.i32` call (roadmap H8w).
/// See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicSMaxTyped(llvm::IRBuilderBase &Builder,
                                      const ResourceCallEnv &Env,
                                      llvm::Value *DescriptorIndex,
                                      llvm::Value *ElementIndex,
                                      llvm::Value *Val, llvm::Value *Mask,
                                      const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.smin.typed.i32` call (roadmap H8w).
/// See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicSMinTyped(llvm::IRBuilderBase &Builder,
                                      const ResourceCallEnv &Env,
                                      llvm::Value *DescriptorIndex,
                                      llvm::Value *ElementIndex,
                                      llvm::Value *Val, llvm::Value *Mask,
                                      const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.umax.typed.i32` call (roadmap H8w).
/// See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicUMaxTyped(llvm::IRBuilderBase &Builder,
                                      const ResourceCallEnv &Env,
                                      llvm::Value *DescriptorIndex,
                                      llvm::Value *ElementIndex,
                                      llvm::Value *Val, llvm::Value *Mask,
                                      const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.umin.typed.i32` call (roadmap H8w).
/// See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicUMinTyped(llvm::IRBuilderBase &Builder,
                                      const ResourceCallEnv &Env,
                                      llvm::Value *DescriptorIndex,
                                      llvm::Value *ElementIndex,
                                      llvm::Value *Val, llvm::Value *Mask,
                                      const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.exchange.typed.i32` call (roadmap
/// H8w). See `createAtomicAddTyped`'s own doc.
llvm::CallInst *createAtomicExchangeTyped(llvm::IRBuilderBase &Builder,
                                          const ResourceCallEnv &Env,
                                          llvm::Value *DescriptorIndex,
                                          llvm::Value *ElementIndex,
                                          llvm::Value *Val,
                                          llvm::Value *Mask,
                                          const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.compare_exchange.typed.i32` call
/// (roadmap H8w): like `createAtomicAddTyped`, but only replaces
/// `*element` with \p Value when it currently equals \p Comparator --
/// either way, returns the pre-op value.
llvm::CallInst *createAtomicCompareExchangeTyped(
    llvm::IRBuilderBase &Builder, const ResourceCallEnv &Env,
    llvm::Value *DescriptorIndex, llvm::Value *ElementIndex,
    llvm::Value *Comparator, llvm::Value *Val, llvm::Value *Mask,
    const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.add.raw.i32` call (roadmap H8x):
/// performs `*byte_offset += Value` at \p ByteOffset through descriptor
/// \p DescriptorIndex, returning the pre-op value. See `createAtomicAddTyped`
/// for the analogous typed-buffer builder this mirrors.
llvm::CallInst *createAtomicAddRaw(llvm::IRBuilderBase &Builder,
                                   const ResourceCallEnv &Env,
                                   llvm::Value *DescriptorIndex,
                                   llvm::Value *ByteOffset, llvm::Value *Val,
                                   llvm::Value *Mask,
                                   const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.sub.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicSubRaw(llvm::IRBuilderBase &Builder,
                                   const ResourceCallEnv &Env,
                                   llvm::Value *DescriptorIndex,
                                   llvm::Value *ByteOffset, llvm::Value *Val,
                                   llvm::Value *Mask,
                                   const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.and.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicAndRaw(llvm::IRBuilderBase &Builder,
                                   const ResourceCallEnv &Env,
                                   llvm::Value *DescriptorIndex,
                                   llvm::Value *ByteOffset, llvm::Value *Val,
                                   llvm::Value *Mask,
                                   const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.or.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicOrRaw(llvm::IRBuilderBase &Builder,
                                  const ResourceCallEnv &Env,
                                  llvm::Value *DescriptorIndex,
                                  llvm::Value *ByteOffset, llvm::Value *Val,
                                  llvm::Value *Mask,
                                  const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.xor.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicXorRaw(llvm::IRBuilderBase &Builder,
                                   const ResourceCallEnv &Env,
                                   llvm::Value *DescriptorIndex,
                                   llvm::Value *ByteOffset, llvm::Value *Val,
                                   llvm::Value *Mask,
                                   const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.smax.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicSMaxRaw(llvm::IRBuilderBase &Builder,
                                    const ResourceCallEnv &Env,
                                    llvm::Value *DescriptorIndex,
                                    llvm::Value *ByteOffset, llvm::Value *Val,
                                    llvm::Value *Mask,
                                    const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.smin.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicSMinRaw(llvm::IRBuilderBase &Builder,
                                    const ResourceCallEnv &Env,
                                    llvm::Value *DescriptorIndex,
                                    llvm::Value *ByteOffset, llvm::Value *Val,
                                    llvm::Value *Mask,
                                    const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.umax.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicUMaxRaw(llvm::IRBuilderBase &Builder,
                                    const ResourceCallEnv &Env,
                                    llvm::Value *DescriptorIndex,
                                    llvm::Value *ByteOffset, llvm::Value *Val,
                                    llvm::Value *Mask,
                                    const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.umin.raw.i32` call (roadmap H8x). See
/// `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicUMinRaw(llvm::IRBuilderBase &Builder,
                                    const ResourceCallEnv &Env,
                                    llvm::Value *DescriptorIndex,
                                    llvm::Value *ByteOffset, llvm::Value *Val,
                                    llvm::Value *Mask,
                                    const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.exchange.raw.i32` call (roadmap H8x).
/// See `createAtomicAddRaw`'s own doc.
llvm::CallInst *createAtomicExchangeRaw(llvm::IRBuilderBase &Builder,
                                        const ResourceCallEnv &Env,
                                        llvm::Value *DescriptorIndex,
                                        llvm::Value *ByteOffset,
                                        llvm::Value *Val, llvm::Value *Mask,
                                        const llvm::Twine &Name = "");

/// Builds a `feme.cpu.resource.atomic.compare_exchange.raw.i32` call
/// (roadmap H8x): like `createAtomicAddRaw`, but only replaces
/// `*byte_offset` with \p Value when it currently equals \p Comparator --
/// either way, returns the pre-op value.
llvm::CallInst *createAtomicCompareExchangeRaw(
    llvm::IRBuilderBase &Builder, const ResourceCallEnv &Env,
    llvm::Value *DescriptorIndex, llvm::Value *ByteOffset,
    llvm::Value *Comparator, llvm::Value *Val, llvm::Value *Mask,
    const llvm::Twine &Name = "");

/// Recognizes \p CI as one of the canonical `feme.cpu.resource.*` calls,
/// returning its decoded operands, or `std::nullopt` if \p CI's callee isn't
/// one (including a call to some other, unrelated function that merely
/// happens to be named `feme.cpu.resource.*`, which is not a call this
/// module itself produced).
std::optional<MatchedResourceCall> matchResourceCall(const llvm::CallInst &CI);

} // namespace feme::cpu

#endif // FEME_TRANSFORMS_CPU_RESOURCECALLS_H
