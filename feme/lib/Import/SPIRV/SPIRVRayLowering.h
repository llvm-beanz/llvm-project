//===- SPIRVRayLowering.h - SPIR-V ray-tracing word-stream rewrite -*- C++ -*-//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_IMPORT_SPIRV_SPIRVRAYLOWERING_H
#define FEME_LIB_IMPORT_SPIRV_SPIRVRAYLOWERING_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

#include <cstdint>

namespace feme::spirv_import {

/// Rewrites a module's `SPV_KHR_ray_query`/`SPV_KHR_ray_tracing` constructs,
/// which MLIR's SPIR-V dialect cannot represent, into forms it can. See
/// "SPIR-V ray-tracing import" in feme/docs/FeMeVulkanDesign.md. Returns
/// \p Words unchanged when the module declares no ray capability.
llvm::SmallVector<uint32_t>
lowerRayTracingOpcodes(llvm::ArrayRef<uint32_t> Words);

} // namespace feme::spirv_import

#endif // FEME_LIB_IMPORT_SPIRV_SPIRVRAYLOWERING_H
