//===- LiveObjectRegistry.h - Liveness tracking for descriptor referents -===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// `LiveObjectTracked<T>`: a per-type registry of every currently allocated
// `T`, so code holding a raw `T *` it does not own can ask whether that
// object still exists before dereferencing it.
//
// A `DescriptorSet` stores raw `Buffer`/`BufferView`/`Image`/`ImageView`/
// `Sampler` pointers. Vulkan lets an application destroy the resource a
// descriptor names while the descriptor still names it, as long as that
// descriptor is not dynamically used afterwards (the "lifetime" variants of
// dEQP-VK.descriptor_indexing.* destroy every unused descriptor's resources
// between recording and submission). Both the submit-time retain sweep
// (`Sync.cpp`'s `collectDescriptorSetRefs`) and the execution-time
// materialization (`CommandBuffer.cpp`'s `buildBoundResources`) walk every
// element of a bound set, so each must treat a freed referent as an empty
// descriptor instead of reading -- or retaining -- freed memory.
//
// An object is registered from construction until its destructor runs,
// i.e. until `PendingExecutionRefCounted`'s deferred destroy actually frees
// it, not merely until its `vkDestroy*` call: a destroyed-but-still-retained
// object is still safe to read. The registry is per type, so a freed
// `ImageView`'s address reused by some other type's allocation is never
// mistaken for a live `ImageView`. Address reuse by a new object of the same
// type makes a stale descriptor read that (valid) object instead, which is
// harmless: the spec forbids dynamically using such a descriptor anyway.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_LIVEOBJECTREGISTRY_H
#define FEME_LIB_VULKAN_LIVEOBJECTREGISTRY_H

#include "llvm/ADT/DenseSet.h"

#include <mutex>

namespace feme::vulkan {

template <typename T> class LiveObjectTracked {
public:
  /// Whether \p Obj names a currently allocated `T`. Null is never live.
  static bool isLive(const T *Obj) {
    if (!Obj)
      return false;
    Registry &R = registry();
    std::lock_guard<std::mutex> Lock(R.Mutex);
    return R.Live.contains(static_cast<const LiveObjectTracked *>(Obj));
  }

protected:
  LiveObjectTracked() {
    Registry &R = registry();
    std::lock_guard<std::mutex> Lock(R.Mutex);
    R.Live.insert(this);
  }
  ~LiveObjectTracked() {
    Registry &R = registry();
    std::lock_guard<std::mutex> Lock(R.Mutex);
    R.Live.erase(this);
  }
  LiveObjectTracked(const LiveObjectTracked &) = delete;
  LiveObjectTracked &operator=(const LiveObjectTracked &) = delete;

private:
  struct Registry {
    std::mutex Mutex;
    llvm::DenseSet<const LiveObjectTracked *> Live;
  };
  // Intentionally leaked: objects freed during static destruction (e.g. a
  // device torn down at process exit) must still find the registry.
  static Registry &registry() {
    static Registry *R = new Registry;
    return *R;
  }
};

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_LIVEOBJECTREGISTRY_H
