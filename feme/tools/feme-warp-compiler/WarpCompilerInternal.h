//===- WarpCompilerInternal.h - WARP compiler integration --------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERINTERNAL_H
#define FEME_TOOLS_WARPCOMPILERINTERNAL_H

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Transforms/DXIL/RootBindingPlan.h"

namespace feme::warp {

// An alternate linker requires its own allocation domain, not Memory callbacks.
std::int32_t compileRawDXBC(const std::uint32_t *Tokens, std::uint32_t Count,
                            void **Compiled, FeMeWarpCompiledShaderInfo *Info,
                            cpu::COFFMemoryManagerFactory CreateMemoryManager,
                            cpu::COFFObjectLoadedCallback NotifyLoaded = {},
                            cpu::COFFSymbolLookup LookupSymbol = {});
std::int32_t
compileDXILProgram(const std::uint32_t *Program, std::uint32_t Count,
                   void **Compiled, FeMeWarpCompiledShaderInfo *Info,
                   cpu::COFFMemoryManagerFactory CreateMemoryManager,
                   cpu::COFFObjectLoadedCallback NotifyLoaded = {},
                   cpu::COFFSymbolLookup LookupSymbol = {});

// Borrowed until the non-null compiled shader is destroyed.
const cpu::ExecutableStage &getExecutableStage(void *Compiled);
llvm::ArrayRef<dxil::ShaderBindingRequirement>
getOriginalBindingRequirements(void *Compiled);
bool usesNativeImageOrSamplerHeap(void *Compiled);

} // namespace feme::warp

#endif
