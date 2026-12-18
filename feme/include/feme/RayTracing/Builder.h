//===- Builder.h - Acceleration structure builds and updates ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Builds canonical acceleration structure blobs (see
// AccelerationStructure.h) from BuildInputs.
//
// The builder is a deterministic, single-threaded binned-SAH BVH builder:
// the same inputs always produce byte-identical blobs. Splits use 16
// centroid bins on the widest centroid axis; when no SAH split is better
// than a leaf (and the node has at most four primitives), a leaf is made;
// when no SAH split exists (coincident centroids, non-finite bounds) or
// the node is deeper than MaxTreeDepth - 32, the primitives are split at
// the median of their current order, which bounds the depth below
// MaxTreeDepth. Every split produces two non-empty halves, so a structure
// over N stored primitives has at most 2N - 1 nodes, which is what the
// prebuild size bound is computed from.
//
// Working memory is host heap memory, not the API scratch buffer: the
// prebuild scratch sizes are a small non-zero constant so frontends can
// still satisfy API scratch-buffer rules.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_RAYTRACING_BUILDER_H
#define FEME_RAYTRACING_BUILDER_H

#include "feme/RayTracing/AccelerationStructure.h"
#include "feme/RayTracing/BuildInput.h"

#include "llvm/Support/Error.h"

namespace feme::raytracing {

struct PrebuildInfo {
  /// Upper bound of the blob size any build of inputs with these counts
  /// produces.
  uint64_t ResultDataMaxSize = 0;
  uint64_t ScratchDataSize = 0;
  uint64_t UpdateScratchDataSize = 0;
};

constexpr uint64_t BuildScratchSize = 256;

/// Size bounds for builds of inputs with the counts, kinds and flags of
/// \p Inputs (data spans are not read).
llvm::Expected<PrebuildInfo> getPrebuildInfo(const BuildInputs &Inputs);

/// Builds \p Inputs into \p Dest, which must be at least
/// getPrebuildInfo(Inputs).ResultDataMaxSize bytes. A top-level build
/// resolves each instance's BLAS through \p Resolver to compute its world
/// bounds (an unresolvable BLAS gives the instance empty bounds) and, for
/// InstanceLayout::ArrayOfPointers, reads the descriptors through it.
/// Returns the used size.
llvm::Expected<uint64_t>
buildAccelerationStructure(const BuildInputs &Inputs,
                           llvm::MutableArrayRef<uint8_t> Dest,
                           const AddressResolver *Resolver = nullptr);

/// Updates (refits) \p Src into \p Dest with new vertex/AABB/instance data
/// (D3D PERFORM_UPDATE, Vulkan BUILD_MODE_UPDATE). \p Src and \p Dest may
/// be the same memory (in place). The source must have been built with
/// BuildAllowUpdate and \p Inputs must describe the same kind, geometry
/// types, geometry flags and primitive counts. The tree topology is kept;
/// only primitive data and node bounds change. Returns the used size.
llvm::Expected<uint64_t>
updateAccelerationStructure(const BuildInputs &Inputs,
                            llvm::ArrayRef<uint8_t> Src,
                            llvm::MutableArrayRef<uint8_t> Dest,
                            const AddressResolver *Resolver = nullptr);

} // namespace feme::raytracing

#endif // FEME_RAYTRACING_BUILDER_H
