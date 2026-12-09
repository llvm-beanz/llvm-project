# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Translate allocator exceptions without enabling EH in compiler/LLVM code.
function(add_warp_stage_ownership)
  set(LLVM_REQUIRES_EH ON)
  set(LLVM_REQUIRES_RTTI ON)
  add_feme_library(FeMeWarpStageOwnership STATIC PARTIAL_SOURCES_INTENDED
    WarpStageOwnership.cpp
    DISABLE_INSTALL
    LINK_LIBS PRIVATE FeMeTargetCPU)
  target_compile_definitions(FeMeWarpStageOwnership PRIVATE
    NOMINMAX WIN32_LEAN_AND_MEAN)
  set(LLVM_LINK_COMPONENTS Support)
  add_llvm_executable(feme-warp-stage-ownership-test PARTIAL_SOURCES_INTENDED
    WarpStageOwnershipTest.cpp)
  target_compile_definitions(feme-warp-stage-ownership-test PRIVATE
    NOMINMAX WIN32_LEAN_AND_MEAN)
endfunction()
add_warp_stage_ownership()

add_feme_library(feme_warp_compiler SHARED PARTIAL_SOURCES_INTENDED
  WarpShaderCompiler.cpp
  LINK_LIBS PRIVATE
  FeMeCore FeMeTranslateDXSA FeMeTargetDXSA FeMeTargetCPU FeMeTransformsDXIL
  FeMeGraphics FeMeDirect3D FeMeImportDXIL FeMeImage FeMeWarpStageOwnership)
target_compile_definitions(feme_warp_compiler PRIVATE
  FEME_WARP_COMPILER_EXPORTS NOMINMAX WIN32_LEAN_AND_MEAN)
add_dependencies(feme_warp_compiler llvm_vcsrevision_h)

add_llvm_executable(feme-warp-compiler-test PARTIAL_SOURCES_INTENDED
  WarpShaderCompilerTest.cpp WarpCompilerDDITests.cpp WarpCompilerImageTests.cpp
  ../../utils/windows-adapter-bootstrap/WarpTables.cpp
  ../../utils/windows-adapter-bootstrap/WarpHeap.cpp
  ../../utils/windows-adapter-bootstrap/WarpHeapTests.cpp)
target_compile_definitions(feme-warp-compiler-test PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_BOOTSTRAP_WARP_COMPILER=1
  FEME_WARP_HEAP_TEST_LIBRARY=1)
target_link_libraries(feme-warp-compiler-test PRIVATE
  feme_warp_compiler FeMeImage LLVMObject d3d12)
