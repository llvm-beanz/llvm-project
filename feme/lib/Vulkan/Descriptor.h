//===- Descriptor.h - VkDescriptorSetLayout/Pool/Set object model -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The descriptor object model (see "Descriptor Model" in
// feme/docs/FeMeVulkanDesign.md): `VkDescriptorSetLayout`, `VkDescriptorPool`,
// and `VkDescriptorSet`. A descriptor set stores source Vulkan records --
// bound buffer, offset, and range per array element -- rather than a
// `feme::cpu::FemeDescriptor` directly, exactly as that section requires:
// buffers can be rebound, dynamic offsets are supplied at command
// recording/execution time, and the same set may be consumed by pipelines
// with different heap layouts. `Pipeline.cpp`'s dispatch preparation walks
// only the bindings a given pipeline's `feme::cpu::ResourceInfo::BoundRanges`
// actually reference and builds the physical `FemeDescriptor` heap from
// them there.
//
// `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`/`_DYNAMIC` and (V3)
// `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`/`_DYNAMIC` are accepted (see the
// Descriptor Model table's "Required first"/"Required after base buffers"
// rows); every other descriptor type is rejected at `VkDescriptorSetLayout`
// creation. A uniform buffer resolves to the same read-only
// `feme::cpu::FemeDescriptor` shape a non-writable `StructuredBuffer<T>`
// already does -- see `isReadOnlyDescriptorType` -- and (V3)
// `feme::cpu::SPIRVResourceLoweringPass` normalizes a SPIR-V `Uniform`
// storage-class handle (a `cbuffer`/`ConstantBuffer<T>`) into a bound
// resource access the same way it does a `StorageBuffer` one, so a
// uniform-buffer descriptor is consumed by a real compiled shader exactly
// like a storage buffer is (see `UniformBufferDispatchTest` in
// CommandBufferTest.cpp for the end-to-end scenario). A (descriptor set,
// binding) identity is exactly `feme::cpu::BoundResourceRange`'s
// `(Space, BaseRegister)` (see `feme::cpu::SPIRVResourceLoweringPass`'s file
// comment): no translation table is needed between the two.
//
// (V4) `VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER`/`_STORAGE_TEXEL_BUFFER` are
// also accepted, resolving to a `Kind::Typed` `feme::cpu::FemeDescriptor`
// instead of `Kind::Raw`: a texel buffer's shader-side access converts
// through its declared `VkFormat`, unlike a raw/structured buffer's. The CPU
// runtime implements that format conversion only for `<4 x float>`- and
// `<4 x i32>`-shaped shader element types (see
// `femeCpuResourceLoadTypedV4F32`/`StoreTypedV4F32` and
// `femeCpuResourceLoadTypedV4I32`/`StoreTypedV4I32` in
// feme/runtime/CPU/FeMeRuntimeCPU.c), so only the `VkFormat`s that map to one
// of those -- `VK_FORMAT_R32G32B32A32_SFLOAT`/`_UINT`/`_SINT` (the identity
// cases) and `VK_FORMAT_R8G8B8A8_{UNORM,SNORM,UINT,SINT}` (packed) -- are
// usable in a texel buffer's `VkBufferView` here; every other format
// `Format.h` maps is rejected by `feme::vulkan::isTexelBufferFormatSupported`
// at `vkCreateBufferView` for a texel-buffer-typed view specifically (a
// non-texel `VkBufferView` use does not exist in Vulkan). Broader format
// coverage needs the runtime helper library to grow more `ResourceCallKind`
// mangled variants (for the remaining packed formats, e.g.
// `R16G16B16A16_*`, `R11G11B10_FLOAT`, `R10G10B10A2_*`) and, for a
// narrower-than-`<4 x T>` channel count, per-format zero/one-padding logic
// (SPIR-V's own image ops always operate on a full four-component vector
// regardless of the underlying format's real channel count) -- deferred
// past V4.
//
// (V5/C5) `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`/`_STORAGE_IMAGE`/`_SAMPLER`/
// `_COMBINED_IMAGE_SAMPLER`/`_INPUT_ATTACHMENT` are also accepted -- see
// `DescriptorImageBinding` and `DescriptorSet::write`'s image overload. An
// input attachment is retained exactly like a read-only sampled image here:
// the object model can create, update, copy, and bind it even though shader-
// side subpass-input consumption is still a separate, later step. A shader
// that actually reads
// through the image/sampler heap still fails pipeline creation: normalizing
// a Vulkan descriptor-set-bound image/sampler into `feme::cpu`'s image/
// sampler heap needs the same kind of `BoundResourceRange` reflection
// `feme::cpu::ResourceLoweringPass` already builds for a bound buffer, which
// does not exist yet for images (see Roadmap.md's "blocked on G2" note and
// FeMeVulkanDesign.md's V5 Status note) -- so this milestone's descriptor
// sets can *hold* an image/sampler binding (created, updated, copied, bound)
// but a real dispatch cannot yet consume one.
//
// (roadmap E14) `VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK` is also accepted.
// Unlike every other descriptor type above, whose "descriptor" is a handle
// (a bound buffer/view/sampler record), an inline uniform block's
// descriptor *is* its data: `vkUpdateDescriptorSets` writes raw bytes
// directly into the set rather than a handle to storage owned elsewhere.
// `DescriptorSet` therefore holds a third per-binding storage kind, a plain
// byte blob (`InlineUniformBlockBindings`), sized from the layout binding's
// `descriptorCount` -- which for this one descriptor type is the block's
// byte size, not an array element count (see `DescriptorSetLayoutBinding`'s
// field comment). (Roadmap L180) Unlike the image/sampler case above,
// `CommandBuffer.cpp`'s `buildBoundResources` does consume this from a real
// dispatch: it reads `inlineUniformBlockData` directly (no
// `feme::cpu::SPIRVResourceLoweringPass` involvement needed, since an
// inline uniform block is an ordinary `Uniform`-storage-class handle at the
// SPIR-V level, indistinguishable from `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`
// there) and builds a single-element `Kind::Raw` `FemeDescriptor` from the
// blob, exactly like `isReadOnlyDescriptorType` already resolves its
// `Flags` for.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_DESCRIPTOR_H
#define FEME_LIB_VULKAN_DESCRIPTOR_H

#include "ExecutionLifetime.h"

#include "llvm/ADT/ArrayRef.h"

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace feme::vulkan {

class Buffer;
class BufferView;
class ImageView;
class Sampler;

/// Whether \p Type is one of the descriptor types this ICD supports (see
/// the file comment): the six buffer-oriented types from V2/V3/V4, (V5/C5)
/// `SAMPLED_IMAGE`/`STORAGE_IMAGE`/`SAMPLER`/`COMBINED_IMAGE_SAMPLER`/
/// `INPUT_ATTACHMENT`, plus (roadmap E14) `INLINE_UNIFORM_BLOCK`.
bool isSupportedDescriptorType(VkDescriptorType Type);

/// Whether \p Type is a uniform/storage texel buffer, i.e. resolves to a
/// `Kind::Typed` `feme::cpu::FemeDescriptor` through a `VkBufferView`
/// rather than a `Kind::Raw` one through a `VkDescriptorBufferInfo` (see
/// the file comment).
bool isTexelBufferDescriptorType(VkDescriptorType Type);

/// (V5/C5) Whether \p Type carries an image resource (a `VkImageView`, with
/// or without a combined sampler) rather than a buffer -- i.e. is
/// materialized through `DescriptorSet::write`'s image overload and
/// `imageBindingArray` rather than the buffer-oriented `write`/
/// `bindingArray`.
bool isImageDescriptorType(VkDescriptorType Type);

/// (V5) Whether \p Type carries a sampler (a plain `VK_DESCRIPTOR_TYPE_
/// SAMPLER`, or a `COMBINED_IMAGE_SAMPLER`'s sampler half).
bool isSamplerDescriptorType(VkDescriptorType Type);

/// (roadmap E14) Whether \p Type is `VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_
/// BLOCK` -- i.e. materialized through `DescriptorSet`'s byte-blob storage
/// (`InlineUniformBlockBindings`) rather than a handle-array one.
bool isInlineUniformBlockDescriptorType(VkDescriptorType Type);

/// Whether \p Type consumes a dynamic offset supplied at
/// `vkCmdBindDescriptorSets` time.
bool isDynamicDescriptorType(VkDescriptorType Type);

/// Whether \p Type's materialized `FemeDescriptor`/`FemeImageDescriptor`
/// must never carry `FEME_DESCRIPTOR_UAV`/`FEME_IMAGE_STORAGE` -- true for a
/// uniform buffer or a sampled (non-storage) image, matching Vulkan's own
/// read-only restriction on those descriptor types.
bool isReadOnlyDescriptorType(VkDescriptorType Type);

/// One `VkDescriptorSetLayoutBinding`, retained for later validation
/// (pipeline-layout compatibility, `vkAllocateDescriptorSets`'s implicit
/// per-binding array size) and for computing how many dynamic offsets a
/// bound instance of this layout consumes.
struct DescriptorSetLayoutBinding {
  uint32_t Binding = 0;
  VkDescriptorType Type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
  /// The declared array element count -- except (roadmap E14) for
  /// `VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK`, where Vulkan repurposes
  /// `VkDescriptorSetLayoutBinding::descriptorCount` to mean the inline
  /// block's byte size instead (there is no array of separate descriptors
  /// to count). (roadmap L12c) For a binding with \c VariableCount set,
  /// this is the *maximum* a real allocated `VkDescriptorSet` may request
  /// via `VkDescriptorSetVariableDescriptorCountAllocateInfo` -- see that
  /// field's own comment.
  uint32_t Count = 0;
  /// (roadmap L12c) Whether `VkDescriptorSetLayoutCreateInfo`'s chained
  /// `VkDescriptorSetLayoutBindingFlagsCreateInfo` set
  /// `VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT` for this binding
  /// -- per spec, only the layout's own highest-numbered binding may set
  /// it (`vkCreateDescriptorSetLayout` rejects any other placement). A real
  /// `VkDescriptorSet` allocated from a layout with this bit set may
  /// request any *real* element count from `0` up to \c Count via
  /// `VkDescriptorSetVariableDescriptorCountAllocateInfo` at allocation
  /// time (see `DescriptorPool::allocate`); one allocated without
  /// supplying that chained struct at all gets the full \c Count, matching
  /// the spec's "As if it was...set to descriptorCount of the descriptor
  /// set layout" default. A shader that indexes past a real allocated
  /// instance's smaller count (but still within \c Count) reads back as
  /// zero, exactly like this ICD's `descriptorBindingPartiallyBound`
  /// zero-fill convention already established for an unwritten descriptor
  /// (`ResourceHeap.cpp`'s `materializeHeap`, which the same
  /// `min(RangeSize, real array size)` clamp already serves unmodified).
  bool VariableCount = false;
  /// (roadmap L153) Captured from `VkDescriptorSetLayoutBinding::
  /// pImmutableSamplers` at `vkCreateDescriptorSetLayout` time -- one
  /// `Sampler *` per array element -- or empty if this binding declared
  /// none (the common case, and the only legal one for a descriptor type
  /// other than `SAMPLER`/`COMBINED_IMAGE_SAMPLER`). Per spec, an
  /// immutable-sampler binding's sampler half is fixed for the whole
  /// layout's lifetime: never supplied again via `vkUpdateDescriptorSets`
  /// (whose own `VkDescriptorImageInfo::sampler` field is simply ignored
  /// for such a binding, not applied), so `DescriptorSet`'s own
  /// constructor seeds each array element's `DescriptorImageBinding::Samp`
  /// from this list up front, and `DescriptorSet::write` preserves it
  /// rather than overwriting it from an incoming write.
  std::vector<Sampler *> ImmutableSamplers;
};

/// A `VkDescriptorSetLayout`: an ordered (ascending by binding number) list
/// of bindings, matching the order Vulkan specifies for consuming
/// `vkCmdBindDescriptorSets`'s dynamic offsets ("Descriptor Model":
/// contiguous heap ranges per binding array).
class DescriptorSetLayout {
public:
  explicit DescriptorSetLayout(
      std::vector<DescriptorSetLayoutBinding> Bindings);

  llvm::ArrayRef<DescriptorSetLayoutBinding> bindings() const {
    return Bindings;
  }

  /// The binding numbered \p Binding, or null if this layout declares none.
  const DescriptorSetLayoutBinding *find(uint32_t Binding) const;

  /// The number of dynamic offsets a `vkCmdBindDescriptorSets` call binding
  /// this layout must supply: one per array element of every dynamic-type
  /// binding, in ascending binding-number order.
  uint32_t dynamicOffsetCount() const;

private:
  std::vector<DescriptorSetLayoutBinding> Bindings;
};

/// One descriptor array element's source Vulkan record: either a plain
/// buffer binding (raw/structured/uniform buffer -- `Buf` set, `View`
/// null), with the offset/range `vkUpdateDescriptorSets` wrote (see "Memory
/// and Buffers": "Data = memory allocation base + buffer binding offset +
/// descriptor offset"), or (V4) a texel buffer's `VkBufferView` (`View`
/// set, `Buf`/`Offset`/`Range` unused). Both null/unset means never
/// written -- treated as an out-of-bounds access, matching a zero-filled
/// `FemeDescriptor`.
struct DescriptorBufferBinding {
  Buffer *Buf = nullptr;
  VkDeviceSize Offset = 0;
  /// The declared range, or `VK_WHOLE_SIZE`; resolved against the bound
  /// buffer's size when the physical heap is materialized.
  VkDeviceSize Range = 0;
  /// Set instead of `Buf` for a texel buffer descriptor (see
  /// `isTexelBufferDescriptorType`).
  BufferView *View = nullptr;
};

/// (V5) One descriptor array element's source image/sampler record: an
/// image binding (`SAMPLED_IMAGE`/`STORAGE_IMAGE`) sets \p View and leaves
/// \p Samp null; a plain `SAMPLER` sets \p Samp and leaves \p View null; a
/// `COMBINED_IMAGE_SAMPLER` sets both. \p Layout is the `VkImageLayout`
/// `vkUpdateDescriptorSets` recorded for the image half (per
/// `VkDescriptorImageInfo::imageLayout`) -- tracked for parity with the
/// image object model's own layout bookkeeping, but (like every other
/// layout here, see Image.h's file comment) not re-validated against the
/// image's current tracked layout at dispatch time.
struct DescriptorImageBinding {
  ImageView *View = nullptr;
  Sampler *Samp = nullptr;
  VkImageLayout Layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

/// A `VkDescriptorSet`: per-binding arrays of `DescriptorBufferBinding`,
/// (V5) `DescriptorImageBinding`, or (roadmap E14) a raw byte blob for an
/// inline uniform block, sized from its `DescriptorSetLayout` at allocation
/// time. Not dispatchable.
///
/// (roadmap L228(j)) `write`/`writeInlineUniformBlock` and
/// `bindingArray`/`imageBindingArray`/`inlineUniformBlockData` all take
/// \c Mutex: a real application may legally call `vkUpdateDescriptorSets`
/// (or push an update through a command buffer) on a set that a
/// previously submitted, still-running command buffer is concurrently
/// consuming -- an update-after-bind set (see `VK_EXT_descriptor_indexing`
/// and this ICD's own advertised `descriptorBindingUpdateAfterBind*`
/// feature bits) is exactly the case Vulkan defines this for, and
/// (roadmap L228(h)/(i)) `CommandBuffer.cpp`'s `buildBoundResources` now
/// genuinely runs on a queue's own background `QueueExecutor` thread,
/// concurrently with further API calls on the caller's own thread. Every
/// per-binding array's *identity* (which map keys exist) is fixed for the
/// whole lifetime of a `DescriptorSet` -- set once, in the constructor,
/// from its immutable `DescriptorSetLayout` -- so only each array's
/// *contents* need guarding, not `Bindings`/`ImageBindings`/
/// `InlineUniformBlockBindings` themselves. The accessors return a copy
/// taken under \c Mutex rather than an `llvm::ArrayRef` into live storage:
/// an `ArrayRef` into a vector `write` can concurrently overwrite (even in
/// place, without resizing) is not a safe thing to hand back once the
/// lock is released, since a caller reading through it afterward would
/// race with -- and could observe a torn write from -- the very update
/// this lock is meant to guard against.
///
/// (roadmap L410) Inherits `PendingExecutionRefCounted` (`ExecutionLifetime.h`):
/// a `vkCmdBindDescriptorSets` (or push-descriptor-set) command captures a
/// `DescriptorSet *` the same raw-pointer, no-keep-alive way `Pipeline`/
/// `RenderPass`/`Buffer`/`Image` were before `L409`/`L410` fixed them, and
/// `vkFreeDescriptorSets`/`vkResetDescriptorPool`/`vkDestroyDescriptorPool`
/// can all race a still-executing submission's read of it. Unlike those
/// types, a `DescriptorSet` is owned by its `DescriptorPool` via
/// `std::unique_ptr` (`DescriptorPool::Sets`), not through the generic
/// `Allocator` -- see `DescriptorPool::free`/`reset`'s own comments
/// (`Descriptor.cpp`) for how `requestDestroy`'s deferred-destroy path
/// integrates with that ownership instead of an `Allocator`-based one.
class DescriptorSet : public PendingExecutionRefCounted {
public:
  /// Constructs a set from \p Layout, sizing every binding's array to its
  /// declared `Count` -- except (roadmap L12c) the layout's own
  /// `VariableCount`-flagged binding (if any), which is instead sized to
  /// \p VariableDescriptorCount if supplied (from a chained
  /// `VkDescriptorSetVariableDescriptorCountAllocateInfo`, already
  /// range-checked against `Count` by the caller -- see
  /// `vkAllocateDescriptorSets`) or to the layout's own `Count` otherwise,
  /// matching the spec's stated default for an allocation that does not
  /// chain that struct at all.
  explicit DescriptorSet(
      const DescriptorSetLayout &Layout,
      std::optional<uint32_t> VariableDescriptorCount = std::nullopt);

  /// (roadmap F12) Copies \p Other's current bound-array contents into a
  /// new, independently-locked set -- used by
  /// `CommandBuffer::getOrCreatePushDescriptorSet` to snapshot a push
  /// descriptor set's prior state before applying a new push's writes on
  /// top of it. Takes \p Other's \c Mutex while copying (see the class
  /// comment) rather than relying on the implicit copy constructor, which
  /// `std::mutex` not being copyable would delete anyway.
  DescriptorSet(const DescriptorSet &Other);

  const DescriptorSetLayout &getLayout() const { return Layout; }

  /// Writes array element \p ArrayElement of binding \p Binding, per
  /// `vkUpdateDescriptorSets`. A binding or array element this set's layout
  /// does not declare is silently ignored, matching invalid usage the
  /// application is responsible for avoiding (Vulkan's host synchronization
  /// and valid-usage rules, not a runtime-checked error path).
  void write(uint32_t Binding, uint32_t ArrayElement, Buffer *Buf,
             VkDeviceSize Offset, VkDeviceSize Range);

  /// Writes array element \p ArrayElement of binding \p Binding from a
  /// texel buffer's `VkBufferView` (V4), per the same rule above.
  void write(uint32_t Binding, uint32_t ArrayElement, BufferView *View);

  /// (V5) Writes array element \p ArrayElement of binding \p Binding from a
  /// sampled/storage image, plain sampler, or combined image-sampler
  /// binding, per the same rule above. \p View and/or \p Samp may be null
  /// depending on the binding's descriptor type -- see
  /// `DescriptorImageBinding`'s comment.
  void write(uint32_t Binding, uint32_t ArrayElement, ImageView *View,
             Sampler *Samp, VkImageLayout Layout);

  /// (roadmap E14) Writes \p DataSize bytes of \p Data into binding
  /// \p Binding's inline uniform block, starting at byte \p ByteOffset --
  /// per `VkWriteDescriptorSetInlineUniformBlock`, whose `dstArrayElement`
  /// is a byte offset rather than an array index for this descriptor type.
  /// A binding this set's layout does not declare as
  /// `VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK`, or a range that would
  /// write past the declared block size, is silently ignored, matching the
  /// same invalid-usage rule the other `write` overloads document.
  void writeInlineUniformBlock(uint32_t Binding, uint32_t ByteOffset,
                               uint32_t DataSize, const void *Data);

  /// A snapshot copy of the full declared array for \p Binding, taken
  /// under \c Mutex (see the class comment), or empty if this set's
  /// layout declares no such binding. An element whose `Buffer`/
  /// `BufferView` (or a view's underlying buffer) has since been freed is
  /// reported as never written (`LiveObjectRegistry.h`).
  std::vector<DescriptorBufferBinding> bindingArray(uint32_t Binding) const;

  /// (V5) A snapshot copy of the full declared image/sampler array for
  /// \p Binding, taken under \c Mutex (see the class comment), or empty if
  /// this set's layout declares no such binding. A freed `ImageView` (or
  /// its freed `Image`) or `Sampler` is reported as null, as in
  /// `bindingArray`.
  std::vector<DescriptorImageBinding>
  imageBindingArray(uint32_t Binding) const;

  /// (roadmap E14) A snapshot copy of the full inline uniform block byte
  /// blob for \p Binding, taken under \c Mutex (see the class comment), or
  /// empty if this set's layout declares no such binding.
  std::vector<uint8_t> inlineUniformBlockData(uint32_t Binding) const;

private:
  // Owns a deep copy of the layout's bindings (roadmap L305 applied the
  // same fix to `PipelineLayout`) rather than retaining the original
  // `VkDescriptorSetLayout`'s own `DescriptorSetLayout *`: per spec, an
  // application may call `vkDestroyDescriptorSetLayout` as soon as it has
  // finished allocating sets from that layout, so a raw pointer here would
  // dangle the moment a later `vkCmdBindDescriptorSets` call walked back
  // through `getLayout()` -- e.g. to compute `dynamicOffsetCount()` --
  // after the layout object was gone. Several `dEQP-VK.pipeline.*`
  // multisample depth/stencil-resolve cases exercise exactly this
  // allocate-then-destroy-layout sequence and crashed before this fix.
  DescriptorSetLayout Layout;
  std::map<uint32_t, std::vector<DescriptorBufferBinding>> Bindings;
  std::map<uint32_t, std::vector<DescriptorImageBinding>> ImageBindings;
  std::map<uint32_t, std::vector<uint8_t>> InlineUniformBlockBindings;
  /// (roadmap L228(j)) Guards the *contents* of every vector in
  /// `Bindings`/`ImageBindings`/`InlineUniformBlockBindings` -- see the
  /// class comment. `mutable` so a const accessor (`bindingArray` et al.)
  /// may still lock it.
  mutable std::mutex Mutex;
};

/// A `VkDescriptorUpdateTemplate`: the entry list `vkUpdateDescriptorSet
/// WithTemplate` walks against a caller-supplied byte buffer, applying
/// exactly the descriptor-type dispatch `vkUpdateDescriptorSets` itself
/// uses (see `writeDescriptorFromRaw` in Descriptor.cpp) to each entry's
/// `descriptorCount` array elements, read at `offset + i * stride` bytes
/// into that buffer. Both `VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_
/// DESCRIPTOR_SET` and (roadmap F12) `_PUSH_DESCRIPTORS` are accepted --
/// this class's own entry list needs no distinction between the two, since
/// `applyDescriptorUpdateTemplate` below applies them identically to
/// whichever `DescriptorSet` its caller (`vkUpdateDescriptorSetWithTemplate`
/// or `CommandBuffer::pushDescriptorSetWithTemplate`) supplies.
class DescriptorUpdateTemplate {
public:
  explicit DescriptorUpdateTemplate(
      std::vector<VkDescriptorUpdateTemplateEntry> Entries,
      VkPipelineBindPoint BindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS)
      : Entries(std::move(Entries)), BindPoint(BindPoint) {}

  llvm::ArrayRef<VkDescriptorUpdateTemplateEntry> entries() const {
    return Entries;
  }

  /// This template's own creation-time
  /// `VkDescriptorUpdateTemplateCreateInfo::pipelineBindPoint` -- only
  /// meaningful for a `VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS`
  /// template (the only kind `vkCmdPushDescriptorSetWithTemplate` ever
  /// applies), which `CommandBuffer::pushDescriptorSetWithTemplate` reads
  /// this from since that entry point itself takes no
  /// `pipelineBindPoint` argument (unlike `vkCmdPushDescriptorSet`).
  VkPipelineBindPoint bindPoint() const { return BindPoint; }

private:
  std::vector<VkDescriptorUpdateTemplateEntry> Entries;
  VkPipelineBindPoint BindPoint;
};

/// Applies every entry of \p Writes to \p Set, exactly as
/// `vkUpdateDescriptorSets` applies each of its own `pDescriptorWrites`
/// entries -- except each entry's own `dstSet` is ignored, matching
/// `vkCmdPushDescriptorSet`'s spec text ("the dstSet member is ignored").
/// Shared by `vkUpdateDescriptorSets` (whose own loop resolves each entry's
/// `dstSet` itself before calling this once per entry) and (roadmap F12)
/// `CommandBuffer::pushDescriptorSet`, the only caller that targets one
/// fixed \p Set for the whole array instead.
void applyDescriptorWrites(DescriptorSet &Set,
                           llvm::ArrayRef<VkWriteDescriptorSet> Writes);

/// (roadmap F12) Applies every entry of \p Template to \p Set, reading
/// source bytes from \p Data exactly as `vkUpdateDescriptorSetWithTemplate`
/// does. Shared by that entry point and
/// `CommandBuffer::pushDescriptorSetWithTemplate`.
void applyDescriptorUpdateTemplate(DescriptorSet &Set,
                                   const DescriptorUpdateTemplate &Template,
                                   const void *Data);

/// A `VkDescriptorPool`: owns every `DescriptorSet` allocated from it and
/// accounts for `maxSets`, per "Object Model". Per-descriptor-type pool
/// size accounting is intentionally not modeled -- only `maxSets` is
/// enforced -- since this milestone's four descriptor types share one
/// simple accounting rule and a real application's `VkDescriptorPoolSize`
/// list is otherwise unchecked upstream validation's job, not this ICD's.
class DescriptorPool {
public:
  explicit DescriptorPool(uint32_t MaxSets)
      : MaxSets(MaxSets), RemainingSets(MaxSets) {}

  /// (roadmap L410) `Sets`' owned `DescriptorSet`s may have a deferred
  /// destroy pending (see `free`/`reset`'s own comments below) when this
  /// pool itself is destroyed (`vkDestroyDescriptorPool`) -- the default
  /// destructor would free them unconditionally by destroying `Sets`,
  /// unconditionally invalidating any `QueueExecutor` task still reading
  /// one. Declared out of line (`Descriptor.cpp`) since it shares `free`'s
  /// own per-set deferred-destroy helper.
  ~DescriptorPool();

  /// Allocates one set from \p Layout, or null if the pool has no
  /// remaining set slots (`VK_ERROR_OUT_OF_POOL_MEMORY`). \p
  /// VariableDescriptorCount is forwarded to `DescriptorSet`'s own
  /// constructor -- see its comment (roadmap L12c).
  DescriptorSet *
  allocate(const DescriptorSetLayout &Layout,
           std::optional<uint32_t> VariableDescriptorCount = std::nullopt);

  /// `vkFreeDescriptorSets`: returns \p Set's slot to the pool.
  ///
  /// (roadmap L410) Unlike the generic-`Allocator`-owned types this
  /// mirrors (`Buffer`/`Image`/...), a `DescriptorSet` is owned here via
  /// `std::unique_ptr` in `Sets`, not through an `Allocator`, since
  /// `vkFreeDescriptorSets` takes no `pAllocator` parameter at all (sets
  /// are always sub-allocated from their pool, per spec). `free` still
  /// calls `requestDestroy(nullptr)` (the `nullptr` is never consulted --
  /// see `releaseExecutionRefs`'s own comment, `Sync.cpp`): if it returns
  /// true, the set is destroyed immediately as before (dropping `Sets`'
  /// owning `unique_ptr`); if false, a `QueueExecutor` task still has it
  /// retained, so `free` instead releases the `unique_ptr`'s ownership
  /// (without deleting) and lets that task's own eventual
  /// `releaseAndTakeDeferredDestroy` call `delete` it once the last
  /// reference drops.
  void free(DescriptorSet *Set);

  /// `vkResetDescriptorPool`: destroys every set allocated from this pool
  /// and restores its full `maxSets` capacity -- same per-set
  /// deferred-destroy handling as `free` above, applied to every set at
  /// once.
  void reset();

private:
  uint32_t MaxSets;
  uint32_t RemainingSets;
  std::vector<std::unique_ptr<DescriptorSet>> Sets;
};

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_DESCRIPTOR_H
