# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# Translate allocator exceptions without enabling EH in compiler/LLVM code.
function(add_warp_stage_ownership)
  set(LLVM_REQUIRES_EH ON)
  set(LLVM_REQUIRES_RTTI ON)
  add_feme_library(FeMeWarpRuntimeStageOwnership STATIC PARTIAL_SOURCES_INTENDED
    WarpRuntimeStageOwnership.cpp
    DISABLE_INSTALL
    LINK_LIBS PRIVATE FeMeTargetCPURuntime)
  target_compile_definitions(FeMeWarpRuntimeStageOwnership PRIVATE
    NOMINMAX WIN32_LEAN_AND_MEAN)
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

add_feme_library(FeMeWarpCompilerReflection STATIC PARTIAL_SOURCES_INTENDED
  WarpCompilerReflection.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeSignatureRuntime)
target_compile_definitions(FeMeWarpCompilerReflection PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN)

add_feme_library(FeMeWarpCompilerProtocol STATIC PARTIAL_SOURCES_INTENDED
  WarpCompilerProtocol.cpp
  DISABLE_INSTALL)
target_compile_definitions(FeMeWarpCompilerProtocol PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)

add_feme_library(FeMeWarpRootValidation STATIC PARTIAL_SOURCES_INTENDED
  WarpRootValidation.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeDXILBindingRuntime)

add_feme_library(FeMeWarpCompilerMemory STATIC PARTIAL_SOURCES_INTENDED
  WarpCompilerMemory.cpp
  DISABLE_INSTALL)
target_compile_definitions(FeMeWarpCompilerMemory PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)

add_feme_library(FeMeWarpShaderRuntime STATIC PARTIAL_SOURCES_INTENDED
  WarpShaderRuntime.cpp WarpThreadPool.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeTargetCPURuntime FeMeWarpRootValidation FeMeImage
    FeMeGraphicsRuntime FeMeGraphics
    FeMeDirect3D FeMeWarpRuntimeStageOwnership FeMeWarpCompilerMemory
    FeMeRayTracing
  LINK_COMPONENTS Support)
target_compile_definitions(FeMeWarpShaderRuntime PRIVATE
  FEME_WARP_COMPILER_EXPORTS NOMINMAX WIN32_LEAN_AND_MEAN)

add_feme_library(FeMeWarpTransportStorage STATIC PARTIAL_SOURCES_INTENDED
  WarpTransportStorage.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeWarpCompilerMemory)
target_compile_definitions(FeMeWarpTransportStorage PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)

add_feme_library(FeMeWarpCompilerLaunchStorage STATIC PARTIAL_SOURCES_INTENDED
  WarpCompilerLaunchStorage.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeWarpTransportStorage)
target_compile_definitions(FeMeWarpCompilerLaunchStorage PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)

add_feme_library(FeMeWarpCompilerArtifact STATIC PARTIAL_SOURCES_INTENDED
  WarpCompilerArtifact.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeWarpShaderRuntime FeMeWarpCompilerReflection
    FeMeWarpTransportStorage psapi)
target_compile_definitions(FeMeWarpCompilerArtifact PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)

add_feme_library(FeMeWarpCompilerSupervisor STATIC PARTIAL_SOURCES_INTENDED
  WarpCompilerSupervisor.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeWarpCompilerArtifact FeMeWarpCompilerProtocol
    FeMeWarpCompilerLaunchStorage psapi onecore)
target_compile_definitions(FeMeWarpCompilerSupervisor PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)

add_feme_library(FeMeWarpCompilerService STATIC PARTIAL_SOURCES_INTENDED
  WarpCompilerService.cpp
  DISABLE_INSTALL
  LINK_LIBS PRIVATE FeMeWarpCompilerSupervisor)
target_compile_definitions(FeMeWarpCompilerService PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)

add_feme_library(feme_warp_runtime SHARED PARTIAL_SOURCES_INTENDED
  WarpCompilerFrontend.cpp WarpCompilerRevision.cpp WarpRayTracing.cpp
  LINK_LIBS PRIVATE FeMeWarpCompilerService FeMeRayTracing)
target_compile_definitions(feme_warp_runtime PRIVATE
  FEME_WARP_COMPILER_EXPORTS NOMINMAX WIN32_LEAN_AND_MEAN)
add_dependencies(feme_warp_runtime llvm_vcsrevision_h)

set(FEME_WARP_COMPILER_LIBS
  FeMeCore FeMeTranslateDXSA FeMeTargetDXSA FeMeTargetCPU FeMeTransformsDXIL
  FeMeGraphics FeMeDirect3D FeMeImportDXIL FeMeImage FeMeWarpStageOwnership
  FeMeWarpRootValidation FeMeWarpShaderRuntime)
add_feme_library(feme_warp_compiler SHARED PARTIAL_SOURCES_INTENDED
  WarpShaderCompiler.cpp WarpCompilerRevision.cpp WarpRayTracing.cpp
  LINK_LIBS PRIVATE ${FEME_WARP_COMPILER_LIBS} FeMeRayTracing)
target_compile_definitions(feme_warp_compiler PRIVATE
  FEME_WARP_COMPILER_EXPORTS NOMINMAX WIN32_LEAN_AND_MEAN)
add_dependencies(feme_warp_compiler llvm_vcsrevision_h)

add_llvm_executable(feme-warp-compiler-test PARTIAL_SOURCES_INTENDED
  WarpShaderCompilerTest.cpp WarpCompilerDDITests.cpp WarpCompilerImageTests.cpp
  ../../utils/windows-adapter-bootstrap/WarpTables.cpp
  ../../utils/windows-adapter-bootstrap/WarpHeap.cpp
  ../../utils/windows-adapter-bootstrap/WarpMemoryBudget.cpp
  ../../utils/windows-adapter-bootstrap/WarpHeapTests.cpp)
target_compile_definitions(feme-warp-compiler-test PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_BOOTSTRAP_WARP_COMPILER=1
  FEME_WARP_HEAP_TEST_LIBRARY=1)
target_link_libraries(feme-warp-compiler-test PRIVATE
  feme_warp_compiler FeMeImage LLVMObject d3d12)
include(FeMePreviewDDI)
feme_use_preview_ddi(feme-warp-compiler-test)

add_llvm_executable(feme-warp-compiler-isolation-test
  PARTIAL_SOURCES_INTENDED WarpCompilerIsolationTest.cpp
  ../../utils/windows-adapter-bootstrap/WarpMemoryBudget.cpp)
target_compile_definitions(feme-warp-compiler-isolation-test PRIVATE
  FEME_WARP_COMPILER_STATIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(feme-warp-compiler-isolation-test PRIVATE
  FeMeWarpShaderRuntime FeMeWarpCompilerReflection FeMeWarpTransportStorage
  FeMeWarpCompilerProtocol FeMeWarpCompilerLaunchStorage
  FeMeWarpCompilerArtifact FeMeWarpCompilerSupervisor FeMeWarpCompilerService
  psapi onecore)
add_llvm_executable(feme-warp-compiler-worker
  PARTIAL_SOURCES_INTENDED WarpCompilerWorker.cpp WarpShaderCompiler.cpp
  WarpCompilerRevision.cpp)
target_compile_definitions(feme-warp-compiler-worker PRIVATE
  FEME_WARP_COMPILER_EXPORTS
  NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(feme-warp-compiler-worker PRIVATE
  ${FEME_WARP_COMPILER_LIBS} FeMeWarpCompilerReflection)
# CREATE_NO_WINDOW alone still adds a console host to the worker's job.
set_target_properties(feme-warp-compiler-worker PROPERTIES
  WIN32_EXECUTABLE TRUE)
target_link_options(feme-warp-compiler-worker PRIVATE
  /ENTRY:wmainCRTStartup)
add_dependencies(feme-warp-compiler-worker llvm_vcsrevision_h)
add_dependencies(feme-warp-compiler-isolation-test
  feme-warp-compiler-worker)

add_llvm_executable(feme-warp-window-test PARTIAL_SOURCES_INTENDED
  WarpWorkerWindowTest.cpp
  ../../utils/windows-adapter-bootstrap/WarpMemoryBudget.cpp)
target_compile_definitions(feme-warp-window-test PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_WARP_COMPILER_STATIC)
target_link_libraries(feme-warp-window-test PRIVATE FeMeWarpCompilerMemory psapi)
set_target_properties(feme-warp-window-test PROPERTIES WIN32_EXECUTABLE TRUE)
target_link_options(feme-warp-window-test PRIVATE /ENTRY:wmainCRTStartup)

set(LLVM_LINK_COMPONENTS Support)
add_llvm_executable(feme-warp-runtime-test PARTIAL_SOURCES_INTENDED
  WarpCompilerFrontendTest.cpp
  ../../utils/windows-adapter-bootstrap/WarpMemoryBudget.cpp)
target_compile_definitions(feme-warp-runtime-test PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(feme-warp-runtime-test PRIVATE feme_warp_runtime)
add_dependencies(feme-warp-runtime-test feme-warp-compiler-worker)

add_llvm_executable(feme-warp-native-service-test PARTIAL_SOURCES_INTENDED
  WarpCompilerNativeFrontendTest.cpp
  ../../utils/windows-adapter-bootstrap/WarpTables.cpp
  ../../utils/windows-adapter-bootstrap/WarpHeap.cpp
  ../../utils/windows-adapter-bootstrap/WarpMemoryBudget.cpp)
target_compile_definitions(feme-warp-native-service-test PRIVATE
  NOMINMAX WIN32_LEAN_AND_MEAN FEME_BOOTSTRAP_WARP_COMPILER=1
  FEME_BOOTSTRAP_WARP_COMPILER_SERVICE=1)
target_link_libraries(feme-warp-native-service-test PRIVATE
  feme_warp_runtime FeMeImage d3d12)
feme_use_preview_ddi(feme-warp-native-service-test)
add_dependencies(feme-warp-native-service-test feme-warp-compiler-worker)
