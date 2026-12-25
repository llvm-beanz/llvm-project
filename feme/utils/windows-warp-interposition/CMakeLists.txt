# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

cmake_minimum_required(VERSION 3.29)
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT
  "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")
project(FeMeWarpInterposition LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "This diagnostic requires 64-bit Windows.")
endif()
if(NOT MSVC)
  message(FATAL_ERROR "Use an MSVC-compatible compiler and PE linker.")
endif()

option(FEME_PROBE_DDI_MATRIX_ONLY
  "Configure only the public DDI-version audit tests" OFF)
set(FEME_PROBE_DDI_VERSIONS "" CACHE STRING
  "Semicolon-separated D3D12DDI_SUPPORTED_00NN macros to audit")
set(FEME_PROBE_DDI_EXPECT_UNSUPPORTED "" CACHE STRING
  "Subset of FEME_PROBE_DDI_VERSIONS expected to fail before CreateDevice")
option(FEME_PROBE_PAGING_QUEUE
  "Exercise public kernel paging-queue create/destroy in the DDI matrix" OFF)
option(FEME_PROBE_GPU_VA
  "Exercise public kernel GPU virtual-address reserve/free in the DDI matrix" OFF)
option(FEME_PROBE_MONITORED_FENCE
  "Exercise public runtime-owned monitored-fence CPU wait/signal in the DDI matrix" OFF)
if(FEME_PROBE_MONITORED_FENCE AND
   (FEME_PROBE_GPU_VA OR FEME_PROBE_PAGING_QUEUE))
  message(FATAL_ERROR
    "Run monitored-fence probing separately from the other callback probes.")
endif()
option(FEME_PROBE_GPU_VA_EXPECT_INVALIDARG
  "Require the measured E_INVALIDARG reservation rejection, not reserve/free success" OFF)
if(FEME_PROBE_GPU_VA_EXPECT_INVALIDARG AND NOT FEME_PROBE_GPU_VA)
  message(FATAL_ERROR
    "FEME_PROBE_GPU_VA_EXPECT_INVALIDARG requires FEME_PROBE_GPU_VA.")
endif()
if(FEME_PROBE_GPU_VA AND FEME_PROBE_PAGING_QUEUE)
  message(FATAL_ERROR
    "Run GPU VA reservation and paging-queue probes separately.")
endif()
if((FEME_PROBE_PAGING_QUEUE OR FEME_PROBE_GPU_VA OR
    FEME_PROBE_MONITORED_FENCE) AND
   NOT FEME_PROBE_DDI_VERSIONS)
  message(FATAL_ERROR
    "Set FEME_PROBE_DDI_VERSIONS when enabling kernel callback probes.")
endif()
if(FEME_PROBE_DDI_MATRIX_ONLY AND NOT FEME_PROBE_DDI_VERSIONS)
  message(FATAL_ERROR
    "Set FEME_PROBE_DDI_VERSIONS when FEME_PROBE_DDI_MATRIX_ONLY is enabled.")
endif()

if(NOT FEME_PROBE_DDI_MATRIX_ONLY)
  set(FEME_WARP_REFERENCE "" CACHE FILEPATH "Existing WARP 1.0.19 x64 DLL")
  if(NOT EXISTS "${FEME_WARP_REFERENCE}")
    message(FATAL_ERROR "Supply FEME_WARP_REFERENCE; no binaries are downloaded.")
  endif()
  file(SHA256 "${FEME_WARP_REFERENCE}" REFERENCE_HASH)
  if(NOT REFERENCE_HASH STREQUAL
     "1fd2f9d991f00d890d06c00f791a756446f5f29da508b12fdeb8ffd1b5696add")
    message(FATAL_ERROR "The reference DLL is not the pinned WARP 1.0.19 x64 binary.")
  endif()
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

set(FEME_WINDOWS_SDK_ROOT "")
foreach(CANDIDATE
    "C:/Program Files (x86)/Windows Kits/10/Include"
    "C:/Program Files/Windows Kits/10/Include")
  if(EXISTS "${CANDIDATE}")
    set(FEME_WINDOWS_SDK_ROOT "${CANDIDATE}")
    break()
  endif()
endforeach()
set(FEME_WINDOWS_SDK_VERSION "")
file(GLOB FEME_SDK_VERSION_DIRS
  LIST_DIRECTORIES true
  "${FEME_WINDOWS_SDK_ROOT}/10.0.*")
list(REVERSE FEME_SDK_VERSION_DIRS)
foreach(VERSION_DIR IN LISTS FEME_SDK_VERSION_DIRS)
  if(EXISTS "${VERSION_DIR}/um/d3d12umddi.h")
    get_filename_component(FEME_WINDOWS_SDK_VERSION
      "${VERSION_DIR}" NAME)
    break()
  endif()
endforeach()
if(NOT FEME_WINDOWS_SDK_VERSION)
  message(FATAL_ERROR
    "The Windows SDK DDI headers were not found under "
    "${FEME_WINDOWS_SDK_ROOT}")
endif()
set(FEME_WINDOWS_SDK_INCLUDE
  "${FEME_WINDOWS_SDK_ROOT}/${FEME_WINDOWS_SDK_VERSION}/um"
  "${FEME_WINDOWS_SDK_ROOT}/${FEME_WINDOWS_SDK_VERSION}/shared")
include_directories(SYSTEM ${FEME_WINDOWS_SDK_INCLUDE})
include(../../cmake/modules/FeMePreviewDDI.cmake)

# PE forwarding preserves the reference functions' ABI without guessing private
# signatures or importing Microsoft's implementation into this project.
include(../windows-probe-tests/WindowsProbeTests.cmake)
feme_initialize_probe_tests()
if(NOT FEME_PROBE_DDI_MATRIX_ONLY)
set(REFERENCE_EXPORTS
  D3D11RefGetLastCreation D3DLayerGetInterface OpenAdapter OpenAdapter10_2
  OpenDisplayAdapter1 QueryDListForApplication1 QueryDListForApplication2
  QueryMuxDListForApplication)
foreach(VARIANT reference public-exports private-ordinal bare negotiation
                pinned-version pinned-version-newer callback-probe)
  set(OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/${VARIANT}")
  file(MAKE_DIRECTORY "${OUTPUT_DIR}")
  if(NOT VARIANT STREQUAL bare AND NOT VARIANT STREQUAL negotiation AND
     NOT VARIANT STREQUAL pinned-version AND
     NOT VARIANT STREQUAL pinned-version-newer AND
     NOT VARIANT STREQUAL callback-probe)
    configure_file("${FEME_WARP_REFERENCE}"
      "${OUTPUT_DIR}/feme_warp_reference.dll" COPYONLY)
  endif()
  if(VARIANT STREQUAL negotiation OR VARIANT STREQUAL pinned-version OR
     VARIANT STREQUAL pinned-version-newer OR VARIANT STREQUAL callback-probe)
    add_library(${VARIANT}-shim SHARED
      ../windows-adapter-bootstrap/BootstrapStub.cpp)
  else()
    add_library(${VARIANT}-shim SHARED Intercept.cpp)
  endif()
  if(VARIANT STREQUAL pinned-version OR VARIANT STREQUAL callback-probe)
    # W0(g)'s audit: pin the earliest public D3D12 UMD DDI baseline
    # (Interface Version R1, Build 10) to keep the negotiated device-funcs
    # surface minimal while observing what the stock runtime asks for.
    target_compile_definitions(${VARIANT}-shim PRIVATE
      FEME_BOOTSTRAP_PINNED_VERSION=D3D12DDI_SUPPORTED_0010)
  elseif(VARIANT STREQUAL pinned-version-newer)
    # W0(g) control: pin the newest public D3D12 UMD DDI baseline in this
    # WDK to check whether reaching CreateDevice (once the two observed
    # caps are answered) is specific to the oldest version or general.
    target_compile_definitions(${VARIANT}-shim PRIVATE
      FEME_BOOTSTRAP_PINNED_VERSION=D3D12DDI_SUPPORTED_0119)
  endif()
  if(VARIANT STREQUAL callback-probe)
    # W0(g) follow-up: actually invoke the one pure user-mode, non-allocation
    # thunk callback (pfnSetErrorCb) observed to be non-null, wrapped in SEH
    # so a fault is observed rather than silently tearing down the process.
    target_compile_definitions(${VARIANT}-shim PRIVATE
      FEME_BOOTSTRAP_PROBE_CALLBACK=1)
  endif()
  if(NOT VARIANT STREQUAL bare AND NOT VARIANT STREQUAL negotiation AND
     NOT VARIANT STREQUAL pinned-version AND
     NOT VARIANT STREQUAL pinned-version-newer AND
     NOT VARIANT STREQUAL callback-probe)
    foreach(EXPORT IN LISTS REFERENCE_EXPORTS)
      target_link_options(${VARIANT}-shim PRIVATE
        "/EXPORT:${EXPORT}=feme_warp_reference.${EXPORT}")
    endforeach()
  endif()
  if(VARIANT STREQUAL reference)
    target_link_options(${VARIANT}-shim PRIVATE
      "/EXPORT:OpenAdapter12=feme_warp_reference.OpenAdapter12")
  elseif(NOT VARIANT STREQUAL negotiation AND
         NOT VARIANT STREQUAL pinned-version AND
         NOT VARIANT STREQUAL pinned-version-newer AND
         NOT VARIANT STREQUAL callback-probe)
    target_link_options(${VARIANT}-shim PRIVATE
      "/EXPORT:OpenAdapter12=FeMeInterceptOpenAdapter12")
  endif()
  if(VARIANT STREQUAL reference OR VARIANT STREQUAL private-ordinal)
    target_link_options(${VARIANT}-shim PRIVATE
      "/EXPORT:PrivateBootstrap=feme_warp_reference.#199,@199,NONAME")
  endif()
  set_target_properties(${VARIANT}-shim PROPERTIES
    OUTPUT_NAME d3d10warp RUNTIME_OUTPUT_DIRECTORY "${OUTPUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
  add_executable(${VARIANT}-harness ../windows-adapter-probe/AdapterProbe.cpp)
  set_target_properties(${VARIANT}-harness PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
  target_link_libraries(${VARIANT}-harness PRIVATE d3d12 dxgi)
  add_dependencies(${VARIANT}-harness ${VARIANT}-shim)
  if(MSVC)
    target_compile_options(${VARIANT}-shim PRIVATE /W4 /WX /wd4201 /UNDEBUG)
    target_compile_options(${VARIANT}-harness PRIVATE /W4 /WX /UNDEBUG)
  endif()
  if(VARIANT STREQUAL reference)
    feme_add_probe_test(NAME reference-forwarding COMMAND ${VARIANT}-harness)
  elseif(VARIANT STREQUAL negotiation)
    feme_add_probe_test(NAME os-routed-negotiation COMMAND ${VARIANT}-harness
      --warp-bootstrap $<TARGET_FILE:${VARIANT}-shim>)
  elseif(VARIANT STREQUAL pinned-version)
    feme_add_probe_test(NAME os-routed-pinned-version COMMAND ${VARIANT}-harness
      --warp-bootstrap-audit $<TARGET_FILE:${VARIANT}-shim>
      --expect-create-device)
  elseif(VARIANT STREQUAL pinned-version-newer)
    feme_add_probe_test(NAME os-routed-pinned-version-newer COMMAND ${VARIANT}-harness
      --warp-bootstrap-audit $<TARGET_FILE:${VARIANT}-shim>)
  elseif(VARIANT STREQUAL callback-probe)
    feme_add_probe_test(NAME os-routed-callback-probe COMMAND ${VARIANT}-harness
      --warp-bootstrap-audit $<TARGET_FILE:${VARIANT}-shim> --expect-callback)
  else()
    feme_add_probe_test(NAME ${VARIANT}-interception COMMAND ${VARIANT}-harness
      --warp-shim $<TARGET_FILE:${VARIANT}-shim>)
  endif()
endforeach()

feme_add_probe_test(NAME generic-software-rejection COMMAND bare-harness
  --stub $<TARGET_FILE:bare-shim>)
endif()

# Allow the VM-first W0(g) version bisect to test an explicit set of public
# WDK DDI versions without editing this project for each trial.
set(SEEN_DDI_VERSIONS)
foreach(DDI_VERSION IN LISTS FEME_PROBE_DDI_EXPECT_UNSUPPORTED)
  if(NOT DDI_VERSION IN_LIST FEME_PROBE_DDI_VERSIONS)
    message(FATAL_ERROR
      "Expected unsupported version '${DDI_VERSION}' is not in "
      "FEME_PROBE_DDI_VERSIONS")
  endif()
endforeach()
foreach(DDI_VERSION IN LISTS FEME_PROBE_DDI_VERSIONS)
  if(NOT DDI_VERSION MATCHES "^D3D12DDI_SUPPORTED_[0-9][0-9][0-9][0-9]$")
    message(FATAL_ERROR
      "Invalid DDI version '${DDI_VERSION}'; use a public "
      "D3D12DDI_SUPPORTED_00NN macro from d3d12umddi.h")
  endif()
  if(DDI_VERSION IN_LIST SEEN_DDI_VERSIONS)
    message(FATAL_ERROR "Duplicate DDI version '${DDI_VERSION}'")
  endif()
  list(APPEND SEEN_DDI_VERSIONS "${DDI_VERSION}")
  string(REGEX REPLACE "^D3D12DDI_SUPPORTED_" "" DDI_VERSION_SUFFIX
    "${DDI_VERSION}")
  set(VARIANT "pinned-version-custom-${DDI_VERSION_SUFFIX}")
  set(OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/${VARIANT}")
  file(MAKE_DIRECTORY "${OUTPUT_DIR}")

  add_library(${VARIANT}-shim SHARED
    ../windows-adapter-bootstrap/BootstrapStub.cpp)
  target_compile_definitions(${VARIANT}-shim PRIVATE
    FEME_BOOTSTRAP_PINNED_VERSION=${DDI_VERSION})
  if(FEME_PROBE_PAGING_QUEUE)
    target_compile_definitions(${VARIANT}-shim PRIVATE
      FEME_BOOTSTRAP_PROBE_PAGING_QUEUE=1)
  endif()
  if(FEME_PROBE_GPU_VA)
    target_compile_definitions(${VARIANT}-shim PRIVATE
      FEME_BOOTSTRAP_PROBE_GPU_VA=1)
  endif()
  if(FEME_PROBE_MONITORED_FENCE)
    target_compile_definitions(${VARIANT}-shim PRIVATE
      FEME_BOOTSTRAP_PROBE_MONITORED_FENCE=1)
  endif()
  set_target_properties(${VARIANT}-shim PROPERTIES
    OUTPUT_NAME d3d10warp RUNTIME_OUTPUT_DIRECTORY "${OUTPUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${OUTPUT_DIR}")

  add_executable(${VARIANT}-harness ../windows-adapter-probe/AdapterProbe.cpp)
  set_target_properties(${VARIANT}-harness PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
  if(DDI_VERSION_SUFFIX STRGREATER_EQUAL "0022")
    target_compile_definitions(${VARIANT}-harness PRIVATE
      FEME_PROBE_EXPECT_CORE_LAYER_ALLOCATION_CALLBACKS=1
      FEME_PROBE_EXPECT_KT_ALLOCATION_CALLBACKS=0)
  else()
    target_compile_definitions(${VARIANT}-harness PRIVATE
      FEME_PROBE_EXPECT_CORE_LAYER_ALLOCATION_CALLBACKS=0
      FEME_PROBE_EXPECT_KT_ALLOCATION_CALLBACKS=1)
  endif()
  target_link_libraries(${VARIANT}-harness PRIVATE d3d12 dxgi)
  add_dependencies(${VARIANT}-harness ${VARIANT}-shim)
  if(MSVC)
    target_compile_options(${VARIANT}-shim PRIVATE /W4 /WX /wd4201 /UNDEBUG)
    target_compile_options(${VARIANT}-harness PRIVATE /W4 /WX /UNDEBUG)
  endif()
  set(EXPECTED_STAGE --expect-create-device)
  set(UNEXPECTED_STAGE --expect-unsupported)
  if(FEME_PROBE_PAGING_QUEUE)
    set(EXPECTED_STAGE --expect-paging-queue)
  endif()
  if(FEME_PROBE_GPU_VA)
    set(EXPECTED_STAGE --expect-gpu-va)
    if(FEME_PROBE_GPU_VA_EXPECT_INVALIDARG)
      set(EXPECTED_STAGE --expect-gpu-va-rejected)
    endif()
  endif()
  if(FEME_PROBE_MONITORED_FENCE)
    set(EXPECTED_STAGE --expect-monitored-fence)
  endif()
  if(DDI_VERSION IN_LIST FEME_PROBE_DDI_EXPECT_UNSUPPORTED)
    set(EXPECTED_STAGE --expect-unsupported)
    set(UNEXPECTED_STAGE --expect-create-device)
  endif()
  feme_add_probe_test(NAME "os-routed-${VARIANT}" COMMAND ${VARIANT}-harness
    --warp-bootstrap-audit $<TARGET_FILE:${VARIANT}-shim> ${EXPECTED_STAGE})
  feme_add_probe_test(NAME "os-routed-${VARIANT}-wrong-stage"
    COMMAND ${CMAKE_COMMAND}
      "-DHARNESS=$<TARGET_FILE:${VARIANT}-harness>"
      "-DSHIM=$<TARGET_FILE:${VARIANT}-shim>"
      "-DEXPECTATION=${UNEXPECTED_STAGE}"
      -P "${CMAKE_CURRENT_LIST_DIR}/../windows-adapter-probe/ExpectAuditFailure.cmake")
  if(NOT FEME_PROBE_MONITORED_FENCE AND
     NOT DDI_VERSION IN_LIST FEME_PROBE_DDI_EXPECT_UNSUPPORTED)
    feme_add_probe_test(NAME "os-routed-${VARIANT}-monitored-fence-disabled"
      COMMAND ${CMAKE_COMMAND}
        "-DHARNESS=$<TARGET_FILE:${VARIANT}-harness>"
        "-DSHIM=$<TARGET_FILE:${VARIANT}-shim>"
        "-DEXPECTATION=--expect-monitored-fence"
        -P "${CMAKE_CURRENT_LIST_DIR}/../windows-adapter-probe/ExpectAuditFailure.cmake")
  endif()
  if(NOT FEME_PROBE_PAGING_QUEUE AND
     NOT DDI_VERSION IN_LIST FEME_PROBE_DDI_EXPECT_UNSUPPORTED)
    feme_add_probe_test(NAME "os-routed-${VARIANT}-paging-disabled"
      COMMAND ${CMAKE_COMMAND}
        "-DHARNESS=$<TARGET_FILE:${VARIANT}-harness>"
        "-DSHIM=$<TARGET_FILE:${VARIANT}-shim>"
        "-DEXPECTATION=--expect-paging-queue"
        -P "${CMAKE_CURRENT_LIST_DIR}/../windows-adapter-probe/ExpectAuditFailure.cmake")
  endif()
  if(NOT FEME_PROBE_GPU_VA AND
     NOT DDI_VERSION IN_LIST FEME_PROBE_DDI_EXPECT_UNSUPPORTED)
    feme_add_probe_test(NAME "os-routed-${VARIANT}-gpu-va-disabled"
        COMMAND ${CMAKE_COMMAND}
          "-DHARNESS=$<TARGET_FILE:${VARIANT}-harness>"
          "-DSHIM=$<TARGET_FILE:${VARIANT}-shim>"
          "-DEXPECTATION=--expect-gpu-va"
          -P "${CMAKE_CURRENT_LIST_DIR}/../windows-adapter-probe/ExpectAuditFailure.cmake")
    feme_add_probe_test(NAME "os-routed-${VARIANT}-gpu-va-rejected-disabled"
      COMMAND ${CMAKE_COMMAND}
          "-DHARNESS=$<TARGET_FILE:${VARIANT}-harness>"
          "-DSHIM=$<TARGET_FILE:${VARIANT}-shim>"
          "-DEXPECTATION=--expect-gpu-va-rejected"
          -P "${CMAKE_CURRENT_LIST_DIR}/../windows-adapter-probe/ExpectAuditFailure.cmake")
  endif()
  if(FEME_PROBE_GPU_VA AND
     NOT DDI_VERSION IN_LIST FEME_PROBE_DDI_EXPECT_UNSUPPORTED)
    set(WRONG_GPU_VA_OUTCOME --expect-gpu-va-rejected)
    if(FEME_PROBE_GPU_VA_EXPECT_INVALIDARG)
      set(WRONG_GPU_VA_OUTCOME --expect-gpu-va)
    endif()
    feme_add_probe_test(NAME "os-routed-${VARIANT}-gpu-va-wrong-outcome"
      COMMAND ${CMAKE_COMMAND}
          "-DHARNESS=$<TARGET_FILE:${VARIANT}-harness>"
          "-DSHIM=$<TARGET_FILE:${VARIANT}-shim>"
          "-DEXPECTATION=${WRONG_GPU_VA_OUTCOME}"
          -P "${CMAKE_CURRENT_LIST_DIR}/../windows-adapter-probe/ExpectAuditFailure.cmake")
  endif()
endforeach()

set(WARP_PRIVATE_INFO_VARIANT warp-private-info)
set(WARP_PRIVATE_INFO_OUTPUT_DIR
  "${CMAKE_CURRENT_BINARY_DIR}/${WARP_PRIVATE_INFO_VARIANT}")
file(MAKE_DIRECTORY "${WARP_PRIVATE_INFO_OUTPUT_DIR}")
add_library(${WARP_PRIVATE_INFO_VARIANT}-shim SHARED
  ../windows-adapter-bootstrap/BootstrapStub.cpp)
target_compile_definitions(${WARP_PRIVATE_INFO_VARIANT}-shim PRIVATE
  FEME_BOOTSTRAP_PINNED_VERSION=D3D12DDI_SUPPORTED_0010
  FEME_BOOTSTRAP_PROBE_WARP_PRIVATE_INFO=1)
set_target_properties(${WARP_PRIVATE_INFO_VARIANT}-shim PROPERTIES
  OUTPUT_NAME d3d10warp
  RUNTIME_OUTPUT_DIRECTORY "${WARP_PRIVATE_INFO_OUTPUT_DIR}"
  ARCHIVE_OUTPUT_DIRECTORY "${WARP_PRIVATE_INFO_OUTPUT_DIR}")
add_executable(${WARP_PRIVATE_INFO_VARIANT}-harness
  ../windows-adapter-probe/AdapterProbe.cpp)
set_target_properties(${WARP_PRIVATE_INFO_VARIANT}-harness PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${WARP_PRIVATE_INFO_OUTPUT_DIR}")
target_link_libraries(${WARP_PRIVATE_INFO_VARIANT}-harness PRIVATE d3d12 dxgi)
add_dependencies(${WARP_PRIVATE_INFO_VARIANT}-harness
  ${WARP_PRIVATE_INFO_VARIANT}-shim)
if(MSVC)
  target_compile_options(${WARP_PRIVATE_INFO_VARIANT}-shim PRIVATE
    /W4 /WX /wd4201 /UNDEBUG)
  target_compile_options(${WARP_PRIVATE_INFO_VARIANT}-harness PRIVATE
    /W4 /WX /UNDEBUG)
endif()
feme_add_probe_test(NAME os-routed-warp-private-info
  COMMAND ${WARP_PRIVATE_INFO_VARIANT}-harness
    --warp-bootstrap-audit $<TARGET_FILE:${WARP_PRIVATE_INFO_VARIANT}-shim>
    --expect-warp-private-info)

set(WARP_CONTEXT_VARIANT warp-context)
set(WARP_CONTEXT_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/${WARP_CONTEXT_VARIANT}")
file(MAKE_DIRECTORY "${WARP_CONTEXT_OUTPUT_DIR}")
add_library(${WARP_CONTEXT_VARIANT}-shim SHARED
  ../windows-adapter-bootstrap/BootstrapStub.cpp)
target_compile_definitions(${WARP_CONTEXT_VARIANT}-shim PRIVATE
  FEME_BOOTSTRAP_PINNED_VERSION=D3D12DDI_SUPPORTED_0010
  FEME_BOOTSTRAP_PROBE_WARP_PRIVATE_INFO=1
  FEME_BOOTSTRAP_PROBE_WARP_CONTEXT=1)
set_target_properties(${WARP_CONTEXT_VARIANT}-shim PROPERTIES
  OUTPUT_NAME d3d10warp
  RUNTIME_OUTPUT_DIRECTORY "${WARP_CONTEXT_OUTPUT_DIR}"
  ARCHIVE_OUTPUT_DIRECTORY "${WARP_CONTEXT_OUTPUT_DIR}")
add_executable(${WARP_CONTEXT_VARIANT}-harness
  ../windows-adapter-probe/AdapterProbe.cpp)
set_target_properties(${WARP_CONTEXT_VARIANT}-harness PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${WARP_CONTEXT_OUTPUT_DIR}")
target_link_libraries(${WARP_CONTEXT_VARIANT}-harness PRIVATE d3d12 dxgi)
add_dependencies(${WARP_CONTEXT_VARIANT}-harness ${WARP_CONTEXT_VARIANT}-shim)
if(MSVC)
  target_compile_options(${WARP_CONTEXT_VARIANT}-shim PRIVATE
    /W4 /WX /wd4201 /UNDEBUG)
  target_compile_options(${WARP_CONTEXT_VARIANT}-harness PRIVATE
    /W4 /WX /UNDEBUG)
endif()
feme_add_probe_test(NAME os-routed-warp-context
  COMMAND ${WARP_CONTEXT_VARIANT}-harness
    --warp-bootstrap-audit $<TARGET_FILE:${WARP_CONTEXT_VARIANT}-shim>
    --expect-warp-context)

set(WARP_DEVICE_CONTEXT_VARIANT warp-device-context)
set(WARP_DEVICE_CONTEXT_OUTPUT_DIR
  "${CMAKE_CURRENT_BINARY_DIR}/${WARP_DEVICE_CONTEXT_VARIANT}")
file(MAKE_DIRECTORY "${WARP_DEVICE_CONTEXT_OUTPUT_DIR}")
add_library(${WARP_DEVICE_CONTEXT_VARIANT}-shim SHARED
  ../windows-adapter-bootstrap/BootstrapStub.cpp
  ../windows-adapter-bootstrap/WarpHeap.cpp
  ../windows-adapter-bootstrap/WarpMemoryBudget.cpp)
target_compile_definitions(${WARP_DEVICE_CONTEXT_VARIANT}-shim PRIVATE
  FEME_BOOTSTRAP_PINNED_VERSION=D3D12DDI_SUPPORTED_0110
  FEME_BOOTSTRAP_PROBE_WARP_PRIVATE_INFO=1
  FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT=1)
set_target_properties(${WARP_DEVICE_CONTEXT_VARIANT}-shim PROPERTIES
  OUTPUT_NAME d3d10warp
  RUNTIME_OUTPUT_DIRECTORY "${WARP_DEVICE_CONTEXT_OUTPUT_DIR}"
  ARCHIVE_OUTPUT_DIRECTORY "${WARP_DEVICE_CONTEXT_OUTPUT_DIR}")
add_executable(${WARP_DEVICE_CONTEXT_VARIANT}-harness
  ../windows-adapter-probe/AdapterProbe.cpp)
set_target_properties(${WARP_DEVICE_CONTEXT_VARIANT}-harness PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${WARP_DEVICE_CONTEXT_OUTPUT_DIR}")
target_link_libraries(${WARP_DEVICE_CONTEXT_VARIANT}-harness PRIVATE d3d12 dxgi)
add_dependencies(${WARP_DEVICE_CONTEXT_VARIANT}-harness
  ${WARP_DEVICE_CONTEXT_VARIANT}-shim)
if(MSVC)
  target_compile_options(${WARP_DEVICE_CONTEXT_VARIANT}-shim PRIVATE
    /W4 /WX /wd4201 /UNDEBUG)
  target_compile_options(${WARP_DEVICE_CONTEXT_VARIANT}-harness PRIVATE
    /W4 /WX /UNDEBUG)
endif()
feme_add_probe_test(NAME os-routed-warp-device-context
  COMMAND ${WARP_DEVICE_CONTEXT_VARIANT}-harness
    --warp-bootstrap-audit
    $<TARGET_FILE:${WARP_DEVICE_CONTEXT_VARIANT}-shim>
    --expect-warp-device-context)

set(WARP_PROTOTYPE_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/warp-prototype")
add_library(warp-prototype-shim SHARED
  ../windows-adapter-bootstrap/BootstrapStub.cpp
  ../windows-adapter-bootstrap/WarpHeap.cpp
  ../windows-adapter-bootstrap/WarpMemoryBudget.cpp
  ../windows-adapter-bootstrap/WarpTables.cpp)
target_compile_definitions(warp-prototype-shim PRIVATE
  FEME_BOOTSTRAP_PINNED_VERSION=D3D12DDI_SUPPORTED_0110
  FEME_BOOTSTRAP_PROBE_WARP_PRIVATE_INFO=1
  FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT=1
  FEME_BOOTSTRAP_WARP_PROTOTYPE=1)
set_target_properties(warp-prototype-shim PROPERTIES
  OUTPUT_NAME d3d10warp
  RUNTIME_OUTPUT_DIRECTORY "${WARP_PROTOTYPE_OUTPUT_DIR}"
  ARCHIVE_OUTPUT_DIRECTORY "${WARP_PROTOTYPE_OUTPUT_DIR}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/RecordCounters.hlsl")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/RecordCounters.hlsl"
  FEME_RECORD_COUNTER_SOURCE)
configure_file(RecordCounterShader.h.in
  "${CMAKE_CURRENT_BINARY_DIR}/RecordCounterShader.h" @ONLY)
add_executable(warp-prototype-harness
  ../windows-adapter-probe/WarpPrototypeProbe.cpp
  ../windows-adapter-probe/WarpGraphicsProbe.cpp
  ../windows-adapter-probe/WarpGraphicsPipelineProbe.cpp
  ../windows-adapter-probe/WarpGraphicsCorpusProbe.cpp
  ../windows-adapter-probe/WarpGraphicsMSAAProbe.cpp
  ../windows-adapter-probe/WarpGraphicsGeometryProbe.cpp
  ../windows-adapter-probe/WarpGraphicsDepthProbe.cpp
  ../windows-adapter-probe/WarpGraphicsRasterFeaturesProbe.cpp
  ../windows-adapter-probe/WarpGraphicsTiledProbe.cpp
  ../windows-adapter-probe/WarpGraphicsMeshProbe.cpp
  ../windows-adapter-probe/WarpGraphicsFeedbackProbe.cpp
  ../windows-adapter-probe/WarpGraphicsBarrierProbe.cpp
  ../windows-adapter-probe/WarpGraphicsPresentProbe.cpp
  ../windows-adapter-probe/WarpGraphicsRasterProbe.cpp
  ../windows-adapter-probe/WarpGraphicsBlendProbe.cpp
  ../windows-adapter-probe/WarpGraphicsTessellationProbe.cpp
  ../windows-adapter-probe/WarpGraphicsQueryProbe.cpp
  ../windows-adapter-probe/WarpGraphicsInputProbe.cpp
  ../windows-adapter-probe/WarpGraphicsIndirectProbe.cpp
  ../windows-adapter-probe/WarpGraphicsCacheProbe.cpp
  ../windows-adapter-probe/WarpGraphicsShaderModelProbe.cpp
  ../windows-adapter-probe/WarpGraphicsSM66Probe.cpp
  ../windows-adapter-probe/WarpGraphicsSM67Probe.cpp
  ../windows-adapter-probe/WarpGraphicsSM68Probe.cpp
  ../windows-adapter-probe/WarpGraphicsSM610Probe.cpp
  ../windows-adapter-probe/WarpRaytracingASProbe.cpp
  ../windows-adapter-probe/WarpWorkGraphProbe.cpp
  ../../lib/Graphics/D3DTessellator.cpp)
target_include_directories(warp-prototype-harness PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}" ../../include)
set_target_properties(warp-prototype-harness PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${WARP_PROTOTYPE_OUTPUT_DIR}")
target_link_libraries(warp-prototype-harness PRIVATE d3d12 dxgi d3dcompiler
  dwmapi)
add_dependencies(warp-prototype-harness warp-prototype-shim)
target_compile_options(warp-prototype-shim PRIVATE /W4 /WX /wd4201 /UNDEBUG)
target_compile_options(warp-prototype-harness PRIVATE /W4 /WX /wd4201 /UNDEBUG)
feme_add_probe_test(NAME os-routed-warp-prototype-shader-rejection
  COMMAND warp-prototype-harness --expect-shader-rejection)
feme_add_probe_test(NAME os-routed-warp-prototype-not-a-device
  WILL_FAIL COMMAND warp-prototype-harness)
feme_add_probe_test(NAME os-routed-warp-prototype-reference-buffer
  COMMAND warp-prototype-harness --reference)

set(FEME_WARP_COMPILER_DLL "" CACHE FILEPATH "Owned FeMe compiler bridge DLL")
set(FEME_WARP_COMPILER_LIBRARY "" CACHE FILEPATH "Compiler bridge import library")
option(FEME_WARP_COMPILER_SERVICE
  "Compile through the admitted worker service and runtime-only DLL; OFF selects the legacy in-process compiler"
  ON)
set(FEME_WARP_COMPILER_MODULE_NAME "feme_warp_compiler.dll")
set(FEME_WARP_COMPILER_BACKEND "legacy-in-process")
# Routing decision A: the job-limited worker service is the selected policy.
set(FEME_WARP_COMPILER_POLICY_FINAL false)
if(FEME_WARP_COMPILER_SERVICE)
  set(FEME_WARP_COMPILER_POLICY_FINAL true)
  set(FEME_WARP_COMPILER_MODULE_NAME "feme_warp_runtime.dll")
  set(FEME_WARP_COMPILER_BACKEND "admitted-worker")
endif()
if(FEME_WARP_COMPILER_DLL OR FEME_WARP_COMPILER_LIBRARY)
  if(NOT EXISTS "${FEME_WARP_COMPILER_DLL}" OR
     NOT EXISTS "${FEME_WARP_COMPILER_LIBRARY}")
    message(FATAL_ERROR "Both FeMe compiler DLL and import library are required")
  endif()
  if(FEME_WARP_COMPILER_SERVICE)
    get_filename_component(COMPILER_MODULE_NAME "${FEME_WARP_COMPILER_DLL}" NAME)
    string(TOLOWER "${COMPILER_MODULE_NAME}" COMPILER_MODULE_NAME)
    if(NOT COMPILER_MODULE_NAME STREQUAL FEME_WARP_COMPILER_MODULE_NAME)
      message(FATAL_ERROR
        "The compiler service requires feme_warp_runtime.dll, not a renamed compiler DLL; set FEME_WARP_COMPILER_SERVICE=OFF for the legacy in-process compiler")
    endif()
  endif()
  get_filename_component(FEME_WARP_COMPILER_DIRECTORY
    "${FEME_WARP_COMPILER_DLL}" DIRECTORY)
  set(FEME_WARP_COMPILER_WORKER
    "${FEME_WARP_COMPILER_DIRECTORY}/feme-warp-compiler-worker.exe")
  if(NOT EXISTS "${FEME_WARP_COMPILER_WORKER}")
    message(FATAL_ERROR
      "Build feme-warp-compiler-worker beside the FeMe compiler DLL before packaging")
  endif()
  set(WARP_COMPILER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/warp-compiler")
  if(FEME_WARP_COMPILER_SERVICE AND
     EXISTS "${WARP_COMPILER_OUTPUT_DIR}/feme_warp_compiler.dll")
    message(FATAL_ERROR
      "Use a separate build directory for the runtime-only compiler-service package")
  endif()
  add_library(warp-compiler-shim SHARED
    ../windows-adapter-bootstrap/BootstrapStub.cpp
    ../windows-adapter-bootstrap/WarpHeap.cpp
    ../windows-adapter-bootstrap/WarpMemoryBudget.cpp
    ../windows-adapter-bootstrap/WarpTables.cpp
    ../../lib/Image/CopyWalk.cpp
    ../../lib/Image/SubresourceLayout.cpp)
  target_include_directories(warp-compiler-shim PRIVATE ../../include)
  target_compile_definitions(warp-compiler-shim PRIVATE
    FEME_BOOTSTRAP_PINNED_VERSION=D3D12DDI_SUPPORTED_0110
    FEME_BOOTSTRAP_PROBE_WARP_PRIVATE_INFO=1
    FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT=1
    FEME_BOOTSTRAP_WARP_PROTOTYPE=1 FEME_BOOTSTRAP_WARP_COMPILER=1)
  target_link_libraries(warp-compiler-shim PRIVATE "${FEME_WARP_COMPILER_LIBRARY}" d3d12)
  feme_use_preview_ddi(warp-compiler-shim)
  set_target_properties(warp-compiler-shim PROPERTIES
    OUTPUT_NAME d3d10warp
    RUNTIME_OUTPUT_DIRECTORY "${WARP_COMPILER_OUTPUT_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${WARP_COMPILER_OUTPUT_DIR}"
    LINK_DEPENDS "${FEME_WARP_COMPILER_DLL};${FEME_WARP_COMPILER_WORKER}")
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_custom_command(TARGET warp-compiler-shim POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FEME_WARP_COMPILER_DLL}"
      "${WARP_COMPILER_OUTPUT_DIR}/${FEME_WARP_COMPILER_MODULE_NAME}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FEME_WARP_COMPILER_WORKER}"
      "${WARP_COMPILER_OUTPUT_DIR}/feme-warp-compiler-worker.exe"
    # LLVM may link zlib/zstd/libxml2 as DLLs; package their closure.
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/PackageRuntimeDependencies.py"
      --package "${WARP_COMPILER_OUTPUT_DIR}"
      --source "${FEME_WARP_COMPILER_DIRECTORY}"
      "$<TARGET_FILE_NAME:warp-compiler-shim>" feme-warp-compiler-worker.exe)
  add_executable(warp-compiler-harness
    ../windows-adapter-probe/WarpPrototypeProbe.cpp
    ../windows-adapter-probe/WarpGraphicsProbe.cpp
    ../windows-adapter-probe/WarpGraphicsPipelineProbe.cpp
    ../windows-adapter-probe/WarpGraphicsCorpusProbe.cpp
    ../windows-adapter-probe/WarpGraphicsMSAAProbe.cpp
    ../windows-adapter-probe/WarpGraphicsGeometryProbe.cpp
    ../windows-adapter-probe/WarpGraphicsDepthProbe.cpp
    ../windows-adapter-probe/WarpGraphicsRasterFeaturesProbe.cpp
    ../windows-adapter-probe/WarpGraphicsTiledProbe.cpp
    ../windows-adapter-probe/WarpGraphicsMeshProbe.cpp
    ../windows-adapter-probe/WarpGraphicsFeedbackProbe.cpp
    ../windows-adapter-probe/WarpGraphicsBarrierProbe.cpp
    ../windows-adapter-probe/WarpGraphicsPresentProbe.cpp
    ../windows-adapter-probe/WarpGraphicsRasterProbe.cpp
    ../windows-adapter-probe/WarpGraphicsBlendProbe.cpp
    ../windows-adapter-probe/WarpGraphicsTessellationProbe.cpp
    ../windows-adapter-probe/WarpGraphicsQueryProbe.cpp
    ../windows-adapter-probe/WarpGraphicsInputProbe.cpp
    ../windows-adapter-probe/WarpGraphicsIndirectProbe.cpp
    ../windows-adapter-probe/WarpGraphicsCacheProbe.cpp
    ../windows-adapter-probe/WarpGraphicsShaderModelProbe.cpp
    ../windows-adapter-probe/WarpGraphicsSM66Probe.cpp
   ../windows-adapter-probe/WarpGraphicsSM67Probe.cpp
    ../windows-adapter-probe/WarpGraphicsSM68Probe.cpp
    ../windows-adapter-probe/WarpGraphicsSM610Probe.cpp
    ../windows-adapter-probe/WarpRaytracingASProbe.cpp
    ../windows-adapter-probe/WarpWorkGraphProbe.cpp
  ../windows-adapter-probe/WarpWorkGraphProbe.cpp
    ../../lib/Graphics/D3DTessellator.cpp)
  target_include_directories(warp-compiler-harness PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}" ../../include)
  set_target_properties(warp-compiler-harness PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${WARP_COMPILER_OUTPUT_DIR}")
  target_link_libraries(warp-compiler-harness PRIVATE d3d12 dxgi d3dcompiler
    dwmapi)
  # With the preview DDI headers the owned driver negotiates DDI 0111-0122 and
  # reports shader models 6.9 and 6.10 by default (W8).
  if(FEME_WARP_PREVIEW_DDI)
    target_compile_definitions(warp-compiler-harness PRIVATE
      FEME_WARP_PREVIEW_DDI_DRIVER=1)
  endif()
  if(FEME_WARP_COMPILER_SERVICE)
    target_compile_definitions(warp-compiler-shim PRIVATE
      FEME_BOOTSTRAP_WARP_COMPILER_SERVICE=1)
    target_compile_definitions(warp-compiler-harness PRIVATE
      FEME_BOOTSTRAP_WARP_COMPILER_SERVICE=1)
  endif()
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(FEME_WARP_PROFILE_VERSION 244)
  set(FEME_WARP_SERVICE_QUOTA_GATES "")
  if(FEME_WARP_COMPILER_SERVICE)
    set(FEME_WARP_PROFILE_VERSION 249)
  endif()
  set(FEME_WARP_STATE_HISTORY_GATES "")
  set(FEME_WARP_PLANAR_STATE_HISTORY_GATES "")
  set(FEME_WARP_UAV_ALIAS_HISTORY_GATES "")
  set(FEME_WARP_TEXTURE_UAV_HISTORY_GATES "")
  set(FEME_WARP_TEXTURE_ALIAS_HISTORY_GATES "")
  set(FEME_WARP_INDEXED_RECORD_COUNTER_GATES "")
  set(FEME_WARP_DXIL_RECORD_COUNTER_GATES "")
  set(FEME_WARP_BUFFER_ATOMIC_GATES "")
  set(FEME_WARP_SHARED_PROCESS_GATES "")
  set(FEME_WARP_SHARED_TYPED_LAYOUT_GATES "")
  set(FEME_WARP_SHARED_PLANAR_GATES "")
  set(FEME_WARP_ROOT_PROMISE_GATES "")
  set(FEME_WARP_LARGE_STATIC_SAMPLER_GATES "")
  set(FEME_WARP_UNBOUNDED_COUNTER_GATES "")
  set(FEME_WARP_OCCLUSION_GATES "")
  set(FEME_WARP_STREAM_QUERY_GATES "")
  set(FEME_WARP_IMAGE_UAV_CLEAR_GATES "")
  set(FEME_WARP_TYPED_UAV_CLEAR_GATES "")
  set(FEME_WARP_STRUCTURED_UAV_CLEAR_GATES "")
  set(WARP_TYPED_IMAGE_FORMATS uint8 sint8 uint16 sint16
    uint8x4 sint8x4 uint16x4 sint16x4 uint8x2 sint8x2 uint16x2 sint16x2
    uint32 sint32 uint32x2 sint32x2 uint32x4 sint32x4
    float32 float32x2 float32x4 float16 float16x2 float16x4 unorm8 unorm8x4)
  set(FEME_WARP_RAW_UAV_CLEAR_GATES "")
  set(FEME_WARP_RAW_UAV_LOAD_GATES "")
  set(FEME_WARP_SRGB_SAMPLER_GATES "")
  set(FEME_WARP_FLOAT_SAMPLER_GATES "")
  set(FEME_WARP_MIRRORED_FLOAT_SAMPLER_GATES "")
  set(FEME_WARP_TYPELESS_SAMPLER_GATES "")
  set(FEME_WARP_TYPELESS_UAV_GATES "")
  set(FEME_WARP_DIMENSION_FORMAT_UAV_GATES "")
  set(FEME_WARP_BC_COPY_GATES "")
  set(FEME_WARP_BC_SAMPLER_GATES "")
  set(FEME_WARP_BC_LOAD_GATES "")
  set(FEME_WARP_FLOAT_LOAD_GATES "")
  set(FEME_WARP_INTEGER_LOAD_GATES "")
  target_compile_definitions(warp-compiler-harness PRIVATE
    FEME_WARP_PROFILE_VERSION=${FEME_WARP_PROFILE_VERSION})
  set(FEME_WARP_PROFILE_DXC_EVIDENCE false)
  set(FEME_WARP_PROFILE_COEXIST_EVIDENCE false)
  add_dependencies(warp-compiler-harness warp-compiler-shim)
  target_compile_options(warp-compiler-shim PRIVATE /W4 /WX /wd4201 /UNDEBUG)
  target_compile_options(warp-compiler-harness PRIVATE /W4 /WX /wd4201 /UNDEBUG)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-buffer
    COMMAND warp-compiler-harness)
  # Verify-only: every packaged import resolves in the package or System32.
  feme_add_probe_test(NAME os-routed-warp-compiler-package-runtime-closure
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/PackageRuntimeDependencies.py"
      --package "${WARP_COMPILER_OUTPUT_DIR}"
      "$<TARGET_FILE_NAME:warp-compiler-shim>" feme-warp-compiler-worker.exe
      "$<TARGET_FILE_NAME:warp-compiler-harness>")
  foreach(version IN ITEMS 1.0 1.1)
    set(gate "os-routed-warp-compiler-owned-static-sampler-budget-${version}")
    feme_add_probe_test(NAME "${gate}"
      COMMAND warp-compiler-harness --static-sampler-budget "${version}")
    string(APPEND FEME_WARP_LARGE_STATIC_SAMPLER_GATES "    \"${gate}\",\n")
    set(gate "os-routed-warp-compiler-reference-static-sampler-budget-${version}")
    feme_add_probe_test(NAME "${gate}"
      COMMAND warp-compiler-harness --reference-static-sampler-budget "${version}")
    string(APPEND FEME_WARP_LARGE_STATIC_SAMPLER_GATES "    \"${gate}\",\n")
  endforeach()
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-placed-buffers
    COMMAND warp-compiler-harness --placed-buffers)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-cross-queue-placed-buffers
    COMMAND warp-compiler-harness --cross-queue-placed-buffers)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-cross-queue-placed-buffers
    COMMAND warp-compiler-harness --reference-cross-queue-placed-buffers)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-compute-producer-placed-buffers
    COMMAND warp-compiler-harness --cross-queue-placed-buffers compute)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-compute-producer-placed-buffers
    COMMAND warp-compiler-harness --reference-cross-queue-placed-buffers compute)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-placed-residency
    COMMAND warp-compiler-harness --placed-residency)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-placed-residency
    COMMAND warp-compiler-harness --reference-placed-residency)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-initial-residency
    COMMAND warp-compiler-harness --initial-residency)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-initial-residency
    COMMAND warp-compiler-harness --reference-initial-residency)
  feme_add_probe_test(NAME os-routed-warp-compiler-reject-reserved-buffer
    COMMAND warp-compiler-harness --reject-reserved-buffer)
  feme_add_probe_test(NAME os-routed-warp-compiler-reject-reserved-texture
    COMMAND warp-compiler-harness --reject-reserved-texture)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-shared-buffer-export
    COMMAND warp-compiler-harness --shared-buffer-export)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-shared-buffer-import
    COMMAND warp-compiler-harness --shared-buffer-import)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-shared-quota-admission
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "FeMe WARP memory admission denied:"
      --required "clean-denial=1 slot-recovery=1"
      --required "payload=193 guards=3904 fence=1 healthy=1 retirement-recovery=1: PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --shared-quota-admission)
  if(FEME_WARP_COMPILER_SERVICE)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-service-compiler-admission
      TIMEOUT 180
      COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
        --required "FeMe WARP compiler: parent executable arena admission failed"
        --required "FeMe WARP compiler: parent reflection admission failed"
        --required "FeMe WARP compiler: parent shader adoption failed"
        --required "FeMe WARP compiler: control-block admission failed"
        --required "Service compiler quota at shared limit: 0x8007000e"
        --required "Service compiler quota after eviction: 0x8007000e"
        --required "Service compiler quota after residency: 0x8007000e"
        --required "one-owner-recovery=1: PASS"
        --required "dispatch=1 fence=1 healthy=1 compiler-free=1: PASS"
        --required "payload=193 guards=3904 fence=1 healthy=1 retirement-recovery=1: PASS"
        "$<TARGET_FILE:warp-compiler-harness>" --service-compiler-admission)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-service-dispatch-admission
      TIMEOUT 180
      COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
        --required "FeMe WARP dispatch workspace admission failed"
        --required "FeMe WARP compiler: dispatch workspace admission failed"
        --required "FeMe WARP compiler: CPU dispatch heap admission failed"
        --required "Over-cap service dispatch workspace Close: 0x8007000e"
        --required "Over-cap service compiler workspace Close: 0x8007000e"
        --required "Over-cap service CPU dispatch heap Close: 0x8007000e"
        --required "payload=193 guards=3904 fence=1 healthy=1 retirement-recovery=1: PASS"
        --required "Service dispatch admission: three denials and held replays PASS"
        "$<TARGET_FILE:warp-compiler-harness>" --service-dispatch-admission)
    string(APPEND FEME_WARP_SERVICE_QUOTA_GATES
      "    \"os-routed-warp-compiler-owned-service-compiler-admission\",\n"
      "    \"os-routed-warp-compiler-owned-service-dispatch-admission\",\n")
  endif()
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-shared-buffer
    COMMAND warp-compiler-harness --reference-shared-buffer)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-shared-heap-import
    COMMAND warp-compiler-harness --shared-heap-import)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-shared-heap
    COMMAND warp-compiler-harness --reference-shared-heap)
  feme_add_probe_test(NAME os-routed-warp-compiler-reject-msaa-texture
    COMMAND warp-compiler-harness --reject-msaa-texture)
  feme_add_probe_test(NAME os-routed-warp-compiler-reject-planar-formats
    COMMAND warp-compiler-harness --reject-planar-formats)
  foreach(FORMAT IN ITEMS nv12 p010 p016)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-planar-${FORMAT}
      COMMAND warp-compiler-harness --planar-${FORMAT})
    feme_add_probe_test(NAME os-routed-warp-compiler-reference-planar-${FORMAT}
      COMMAND warp-compiler-harness --reference-planar-${FORMAT})
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-planar-${FORMAT}-array
      COMMAND warp-compiler-harness --planar-${FORMAT}-array)
    feme_add_probe_test(NAME os-routed-warp-compiler-reference-planar-${FORMAT}-array
      COMMAND warp-compiler-harness --reference-planar-${FORMAT}-array)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-copy-handoff-planar-${FORMAT}-array
      COMMAND warp-compiler-harness --copy-handoff-planar-${FORMAT}-array)
    feme_add_probe_test(NAME os-routed-warp-compiler-reference-copy-handoff-planar-${FORMAT}-array
      COMMAND warp-compiler-harness --reference-copy-handoff-planar-${FORMAT}-array)
    foreach(mode IN ITEMS "" ordered- reference- reference-ordered-)
      set(gate_mode "${mode}")
      if(NOT mode MATCHES "^reference")
        set(gate_mode "owned-${mode}")
      endif()
      foreach(shape IN ITEMS scalar array)
        foreach(queue IN ITEMS direct compute)
          foreach(states IN ITEMS ordinary split)
            set(gate "os-routed-warp-compiler-${gate_mode}${queue}-${FORMAT}-${shape}-${states}-planar-state-history")
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "--${mode}planar-state-history"
                "${FORMAT}" "${shape}" "${queue}" "${states}")
            string(APPEND FEME_WARP_PLANAR_STATE_HISTORY_GATES "    \"${gate}\",\n")
          endforeach()
        endforeach()
      endforeach()
    endforeach()
  endforeach()
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-budgeted-residency
    COMMAND warp-compiler-harness --budgeted-residency)
  if(FEME_WARP_COMPILER_SERVICE)
    # The worker route has no in-process JIT/reflection construction sites;
    # the 4 MiB fixture reaches the transported parent-side sites instead.
    set(FEME_WARP_MEMORY_ADMISSION_COMPILER_SITES
      --required "FeMe WARP compiler: parent executable arena admission failed"
      --required "FeMe WARP compiler: parent reflection admission failed"
      --required "FeMe WARP compiler: parent shader adoption failed"
      --required "W2 bounded memory admission PASS")
  else()
    set(FEME_WARP_MEMORY_ADMISSION_COMPILER_SITES
      --required "FeMe WARP compiler: JIT mapped memory admission failed"
      --required "FeMe WARP compiler: native reflection admission failed"
      --required "FeMe WARP compiler: pipeline groupshared admission failed")
  endif()
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-memory-admission
    TIMEOUT 180
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      ${FEME_WARP_MEMORY_ADMISSION_COMPILER_SITES}
      --required "FeMe WARP compiler: control-block admission failed"
      --required "FeMe WARP queue worker stack admission failed"
      --required "FeMe WARP query recording admission failed"
      --required "FeMe WARP barrier recording admission failed"
      --required "FeMe WARP root snapshot admission failed"
      --required "FeMe WARP dispatch workspace admission failed"
      --required "FeMe WARP compiler: dispatch workspace admission failed"
      --required "FeMe WARP compiler: CPU dispatch heap admission failed"
      --required "Runtime-owned fence operations at metadata limit: 0x00000000"
      --required "Residency operations at metadata limit: 0x00000000"
      "$<TARGET_FILE:warp-compiler-harness>" --memory-admission)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-submission-admission
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "FeMe WARP immutable recording admission failed"
      --required "FeMe WARP queue recording cell admission failed"
      --required "Submission admission: owner Close denial and queue-cell denial/recovery PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --submission-admission)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-format-support
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Format support: 80 formats, 53 round trips PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --format-support)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-format-support
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Format support: 80 formats, 53 round trips PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --reference-format-support)
  foreach(owner IN ITEMS owned reference)
    set(mode "")
    if(owner STREQUAL "reference")
      set(mode "reference-")
    endif()
    feme_add_probe_test(
      NAME os-routed-warp-compiler-${owner}-graphics-format-support
      COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
        --required "Graphics format support: 12 claimed formats and 53 render targets PASS"
        "$<TARGET_FILE:warp-compiler-harness>"
        "--${mode}graphics-format-support")
  endforeach()
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-gather
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Gather: 31 cases PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --gather)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-gather
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Gather: 31 cases PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --reference-gather)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-video-depth-formats
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Video and depth views: 34 cases PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --video-depth-formats)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-video-depth-formats
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Video and depth views: 34 cases PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --reference-video-depth-formats)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-range-flags
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Range flags: 78 cases, 26 rejections PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --range-flags)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-range-flags
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Range flags: 78 cases, 26 rejections PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --reference-range-flags)
  feme_add_probe_test(
    NAME os-routed-warp-compiler-owned-structured-append-consume
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Structured append/consume: 20 cases PASS"
      --required "Unaligned structured roots: 8 cases PASS"
      --required "Typed over structured view: PASS"
      --required "Typed UAV component mismatch: PASS"
      "$<TARGET_FILE:warp-compiler-harness>" --structured-append-consume)
  feme_add_probe_test(
    NAME os-routed-warp-compiler-reference-structured-append-consume
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
      --required "Structured append/consume: 20 cases PASS"
      --required "Unaligned structured roots: 8 cases PASS"
      --required "Typed over structured view: PASS"
      --required "Typed UAV component mismatch: PASS"
      "$<TARGET_FILE:warp-compiler-harness>"
      --reference-structured-append-consume)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-invalid-memory-budget
    COMMAND warp-compiler-harness --reject-memory-budget 0)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-budgeted-residency
    COMMAND warp-compiler-harness --reference-budgeted-residency)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-footprint-copies
    COMMAND warp-compiler-harness --footprint-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-footprint-copies
    COMMAND warp-compiler-harness --ordered-footprint-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-footprint-copies
    COMMAND warp-compiler-harness --reference-footprint-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-ordered-footprint-copies
    COMMAND warp-compiler-harness --reference-ordered-footprint-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-texture-copies
    COMMAND warp-compiler-harness --texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-texture-copies
    COMMAND warp-compiler-harness --ordered-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-texture-copies
    COMMAND warp-compiler-harness --reference-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-ordered-texture-copies
    COMMAND warp-compiler-harness --reference-ordered-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-texture-array-copies
    COMMAND warp-compiler-harness --texture-array-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-texture-array-copies
    COMMAND warp-compiler-harness --ordered-texture-array-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-texture-array-copies
    COMMAND warp-compiler-harness --reference-texture-array-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-ordered-texture-array-copies
    COMMAND warp-compiler-harness --reference-ordered-texture-array-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-small-placed-texture-copies
    COMMAND warp-compiler-harness --small-placed-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-small-placed-texture-copies
    COMMAND warp-compiler-harness --reference-small-placed-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-mixed-placed-texture-copies
    COMMAND warp-compiler-harness --mixed-placed-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-mixed-placed-texture-copies
    COMMAND warp-compiler-harness --reference-mixed-placed-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-predicated-texture-copies
    COMMAND warp-compiler-harness --predicated-texture-copies)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-predicated-texture-copies
    COMMAND warp-compiler-harness --reference-predicated-texture-copies)
  foreach(mode IN ITEMS "" ordered- reference- reference-ordered-)
    set(gate_mode "${mode}")
    if(NOT mode MATCHES "^reference")
      set(gate_mode "owned-${mode}")
    endif()
    foreach(queue IN ITEMS direct compute copy)
      foreach(shape IN ITEMS volume array)
        foreach(states IN ITEMS ordinary simultaneous split)
          if(queue STREQUAL "copy" AND states STREQUAL "split")
            continue()
          endif()
          set(gate "os-routed-warp-compiler-${gate_mode}${queue}-${shape}-${states}-state-history-copies")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}state-history-texture-copies"
              "${queue}" "${shape}" "${states}")
          string(APPEND FEME_WARP_STATE_HISTORY_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
    endforeach()
  endforeach()
  foreach(mode IN ITEMS "" ordered- reference- reference-ordered-)
    foreach(format IN ITEMS bc1 bc1-srgb bc2 bc2-srgb bc3 bc3-srgb bc4 bc4-snorm
        bc5 bc5-snorm bc6 bc6-sfloat bc7 bc7-srgb)
      foreach(storage IN ITEMS typed typeless)
        set(storage_args "")
        if(storage STREQUAL "typeless")
          set(storage_args typeless)
        endif()
        set(gate "os-routed-warp-compiler-${mode}${storage}-${format}-texture-copies")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "--${mode}bc-texture-copies"
            "${format}" ${storage_args})
        string(APPEND FEME_WARP_BC_COPY_GATES "    \"${gate}\",\n")
      endforeach()
    endforeach()
  endforeach()
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-placed-buffers
    COMMAND warp-compiler-harness --reference-placed-buffers)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-commands
    COMMAND warp-compiler-harness --commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-duplicate-submissions
    COMMAND warp-compiler-harness --duplicate-submissions)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-duplicate-submissions
    COMMAND warp-compiler-harness --reference-duplicate-submissions)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-buffer-commands
    COMMAND warp-compiler-harness --buffer-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-fences
    COMMAND warp-compiler-harness --fences)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-fences
    COMMAND warp-compiler-harness --reference-fences)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-explicit-removal
    COMMAND warp-compiler-harness --explicit-removal)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-explicit-removal
    COMMAND warp-compiler-harness --reference-explicit-removal)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-shared-fence-process-shared
    COMMAND warp-compiler-harness --shared-fence-process shared)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-shared-fence-process-shared
    COMMAND warp-compiler-harness --reference-shared-fence-process shared)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-to-reference-shared-fence-process-shared
    COMMAND warp-compiler-harness --shared-fence-to-reference shared)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-to-owned-shared-fence-process-shared
    COMMAND warp-compiler-harness --reference-shared-fence-to-owned shared)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-shared-fence-process-cross-adapter
    COMMAND warp-compiler-harness --shared-fence-process cross-adapter)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-shared-fence-process-cross-adapter
    COMMAND warp-compiler-harness --reference-shared-fence-process cross-adapter)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-to-reference-shared-fence-process-cross-adapter
    COMMAND warp-compiler-harness --shared-fence-to-reference cross-adapter)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-to-owned-shared-fence-process-cross-adapter
    COMMAND warp-compiler-harness --reference-shared-fence-to-owned cross-adapter)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-compute-root-validation
    COMMAND warp-compiler-harness --compute-root-validation)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-compute-root-validation
    COMMAND warp-compiler-harness --reference-compute-root-validation)
  set(WARP_TYPED_SHARED_SHAPES "")
  foreach(format IN ITEMS float sint typeless uint8 sint8 uint16 sint16
      uint8x4 sint8x4 uint16x4 sint16x4 uint8x2 sint8x2 uint16x2 sint16x2
      uint32x2 uint32x4 sint32x2 sint32x4 float32x2 float32x4
      float16 float16x2 float16x4 unorm8 unorm8x4
      typeless8 typeless8x2 unorm8x2 typeless16 unorm16
      typeless16x2 unorm16x2 typeless8x4 srgb8x4 typeless16x4
      typeless32x2 typeless32x4)
    foreach(shape IN ITEMS mips array volume 1d-array)
      list(APPEND WARP_TYPED_SHARED_SHAPES "${format}-${shape}")
    endforeach()
  endforeach()
  foreach(format IN ITEMS bc1 bc1-srgb bc1-typeless bc2 bc2-srgb bc2-typeless
      bc3 bc3-srgb bc3-typeless bc4 bc4-snorm bc4-typeless
      bc5 bc5-snorm bc5-typeless bc6 bc6-sfloat bc6-typeless
      bc7 bc7-srgb bc7-typeless)
    foreach(shape IN ITEMS mips array)
      list(APPEND WARP_TYPED_SHARED_SHAPES "${format}-${shape}")
    endforeach()
  endforeach()
  # Stock exports carrying render-target or depth-stencil bind permission.
  # FeMe cannot create these, so they only run from stock exporters.
  set(WARP_OUTPUT_SHARED_SHAPES "")
  foreach(format IN ITEMS rgba8-rt r8-rt d32-ds d16-ds d24s8-ds d32s8-ds)
    foreach(suffix IN ITEMS "" -mips -array -mips-array)
      list(APPEND WARP_OUTPUT_SHARED_SHAPES "${format}${suffix}")
    endforeach()
  endforeach()
  # Stock cross-adapter row-major exports.
  list(APPEND WARP_OUTPUT_SHARED_SHAPES rgba8-xadapter)
  # 64KB-tiled exports, which both drivers create and import.
  set(WARP_TILED_SHARED_SHAPES rgba8-64kb-undefined rgba8-64kb-standard)
  foreach(ownership IN ITEMS owned reference)
    set(shared_texture_flag "--shared-texture")
    if(ownership STREQUAL "reference")
      set(shared_texture_flag "--reference-shared-texture")
    endif()
    foreach(format IN ITEMS uint rgba8 bc1)
      feme_add_probe_test(
        NAME "os-routed-warp-compiler-${ownership}-shared-texture-${format}"
        COMMAND warp-compiler-harness "${shared_texture_flag}" "${format}")
      if(NOT format STREQUAL "bc1")
        feme_add_probe_test(
        NAME "os-routed-warp-compiler-${ownership}-shared-texture-${format}-1d"
        COMMAND warp-compiler-harness "${shared_texture_flag}" "${format}" 1d)
      endif()
    endforeach()
    set(shared_layout_flag "--shared-texture-layout")
    if(ownership STREQUAL "reference")
      set(shared_layout_flag "--reference-shared-texture-layout")
    endif()
    foreach(shape IN ITEMS mips array volume 1d-array nv12 nv12-array
        p010 p010-array p016 p016-array ${WARP_TYPED_SHARED_SHAPES})
      set(gate "os-routed-warp-compiler-${ownership}-shared-texture-layout-${shape}")
      set(layout_flag "${shared_layout_flag}")
      if(ownership STREQUAL "reference" AND shape MATCHES "^(nv12|p010|p016)")
        set(gate "os-routed-warp-compiler-reference-shared-texture-source-${shape}")
        set(layout_flag "--reference-shared-texture-source")
      endif()
      feme_add_probe_test(
        NAME "${gate}"
        COMMAND warp-compiler-harness "${layout_flag}" "${shape}")
      if(shape MATCHES "^(nv12|p010|p016)")
        string(APPEND FEME_WARP_SHARED_PLANAR_GATES "    \"${gate}\",\n")
      elseif(shape IN_LIST WARP_TYPED_SHARED_SHAPES)
        string(APPEND FEME_WARP_SHARED_TYPED_LAYOUT_GATES "    \"${gate}\",\n")
      endif()
    endforeach()
    set(process_flag "--shared-texture-process")
    if(ownership STREQUAL "reference")
      set(process_flag "--reference-shared-texture-process")
    endif()
    set(process_shapes mips array volume 1d-array uint rgba8 bc1
        uint-1d rgba8-1d nv12 nv12-array p010 p010-array p016 p016-array
        ${WARP_TYPED_SHARED_SHAPES} ${WARP_TILED_SHARED_SHAPES})
    if(ownership STREQUAL "reference")
      list(APPEND process_shapes ${WARP_OUTPUT_SHARED_SHAPES})
    endif()
    foreach(shape IN LISTS process_shapes)
      if(ownership STREQUAL "reference" AND shape MATCHES "^(nv12|p010|p016)")
        continue()
      endif()
      set(gate "os-routed-warp-compiler-${ownership}-shared-texture-process-${shape}")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "${process_flag}" "${shape}")
      string(APPEND FEME_WARP_SHARED_PROCESS_GATES "    \"${gate}\",\n")
    endforeach()
  endforeach()
  foreach(route IN ITEMS owned-to-reference reference-to-owned)
    if(route STREQUAL "owned-to-reference")
      set(process_flag "--shared-texture-to-reference")
    else()
      set(process_flag "--reference-shared-texture-to-owned")
    endif()
    set(route_shapes uint rgba8 bc1 uint-1d rgba8-1d
        mips array 1d-array volume nv12 nv12-array p010 p010-array p016 p016-array
        ${WARP_TYPED_SHARED_SHAPES} ${WARP_TILED_SHARED_SHAPES})
    if(route STREQUAL "reference-to-owned")
      list(APPEND route_shapes ${WARP_OUTPUT_SHARED_SHAPES})
    endif()
    foreach(shape IN LISTS route_shapes)
      set(gate "os-routed-warp-compiler-${route}-shared-texture-process-${shape}")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "${process_flag}" "${shape}")
      string(APPEND FEME_WARP_SHARED_PROCESS_GATES "    \"${gate}\",\n")
    endforeach()
  endforeach()
  foreach(ownership IN ITEMS owned reference)
    set(mismatch_flag "--static-sampler-mismatch")
    if(ownership STREQUAL "reference")
      set(mismatch_flag "--reference-static-sampler-mismatch")
    endif()
    foreach(mode IN ITEMS regular comparison)
      foreach(version IN ITEMS 1.0 1.1)
        feme_add_probe_test(
          NAME "os-routed-warp-compiler-${ownership}-static-sampler-mismatch-${mode}-${version}"
          COMMAND warp-compiler-harness "${mismatch_flag}" "${mode}" "${version}")
      endforeach()
    endforeach()
  endforeach()
  foreach(queue IN ITEMS direct compute)
    foreach(ownership IN ITEMS owned reference)
      set(clear_flag "--uav-clear")
      if(ownership STREQUAL "reference")
        set(clear_flag "--reference-uav-clear")
      endif()
      foreach(format IN ITEMS float uint)
        set(gate "os-routed-warp-compiler-${ownership}-${queue}-${format}-image-uav-clear")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "${clear_flag}" "${queue}" "${format}")
        string(APPEND FEME_WARP_IMAGE_UAV_CLEAR_GATES "    \"${gate}\",\n")
        foreach(dimension IN ITEMS 1d 1d-array 2d 3d)
          set(gate "os-routed-warp-compiler-${ownership}-${queue}-${format}-${dimension}-image-uav-clear")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "${clear_flag}" "${queue}"
              "${format}" "${dimension}")
          string(APPEND FEME_WARP_IMAGE_UAV_CLEAR_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
      foreach(format IN LISTS WARP_TYPED_IMAGE_FORMATS)
        foreach(clear_type IN ITEMS uint float)
          if(clear_type STREQUAL "float" AND NOT format MATCHES "^(float|unorm)")
            continue()
          endif()
          foreach(dimension IN ITEMS buffer 1d 1d-array 2d 2d-array 3d)
            set(gate "os-routed-warp-compiler-${ownership}-${queue}-${clear_type}-${format}-${dimension}-typed-uav-clear")
            set(typed_clear_flag "--typed-uav-clear")
            if(ownership STREQUAL "reference")
              set(typed_clear_flag "--reference-typed-uav-clear")
            endif()
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "${typed_clear_flag}" "${queue}"
                "${clear_type}" "${format}" "${dimension}")
            string(APPEND FEME_WARP_TYPED_UAV_CLEAR_GATES "    \"${gate}\",\n")
          endforeach()
        endforeach()
      endforeach()
      foreach(ordering IN ITEMS normal ordered)
        set(structured_clear_flag "--")
        if(ownership STREQUAL "reference")
          string(APPEND structured_clear_flag "reference-")
        endif()
        if(ordering STREQUAL "ordered")
          string(APPEND structured_clear_flag "ordered-")
        endif()
        string(APPEND structured_clear_flag "structured-uav-clear")
        foreach(stride IN ITEMS 4 12 16 32 2048)
          set(structured_gate "os-routed-warp-compiler-${ownership}-${queue}-${ordering}-structured-${stride}-uav-clear")
          feme_add_probe_test(NAME "${structured_gate}"
            COMMAND warp-compiler-harness "${structured_clear_flag}" "${queue}" "${stride}")
          string(APPEND FEME_WARP_STRUCTURED_UAV_CLEAR_GATES "    \"${structured_gate}\",\n")
        endforeach()
      endforeach()
      set(gate "os-routed-warp-compiler-${ownership}-${queue}-raw-uav-clear")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "${clear_flag}" "${queue}" raw)
      string(APPEND FEME_WARP_RAW_UAV_CLEAR_GATES "    \"${gate}\",\n")
      set(gate "os-routed-warp-compiler-${ownership}-${queue}-raw-rect-uav-clear")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "${clear_flag}" "${queue}" raw-rect)
      string(APPEND FEME_WARP_RAW_UAV_CLEAR_GATES "    \"${gate}\",\n")
      set(gate "os-routed-warp-compiler-${ownership}-${queue}-raw-uav-vector-load")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "${clear_flag}" "${queue}" raw-load)
      string(APPEND FEME_WARP_RAW_UAV_LOAD_GATES "    \"${gate}\",\n")
    endforeach()
  endforeach()
  foreach(ownership IN ITEMS owned reference)
    foreach(ordering IN ITEMS normal ordered)
      set(record_flag "--")
      if(ownership STREQUAL "reference")
        string(APPEND record_flag "reference-")
      endif()
      if(ordering STREQUAL "ordered")
        string(APPEND record_flag "ordered-")
      endif()
      string(APPEND record_flag "record-counters")
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${ownership}-${ordering}-record-counters
        COMMAND warp-compiler-harness "${record_flag}")
      foreach(stride IN ITEMS 32 2048)
        if(ownership STREQUAL "reference" AND stride STREQUAL "2048")
          continue()
        endif()
        feme_add_probe_test(
          NAME os-routed-warp-compiler-${ownership}-${ordering}-stride-${stride}-record-counters
          COMMAND warp-compiler-harness "${record_flag}" "${stride}")
      endforeach()
      string(REPLACE "record-counters" "indexed-record-counters"
        indexed_record_flag "${record_flag}")
      foreach(stride IN ITEMS 16 32)
        set(indexed_record_args)
        if(stride STREQUAL "32")
          set(indexed_record_args 32)
        endif()
        set(gate "os-routed-warp-compiler-${ownership}-${ordering}-indexed-${stride}-record-counters")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "${indexed_record_flag}" ${indexed_record_args})
        string(APPEND FEME_WARP_INDEXED_RECORD_COUNTER_GATES "    \"${gate}\",\n")
        foreach(boundary IN ITEMS null bounds)
          set(gate "os-routed-warp-compiler-${ownership}-${ordering}-indexed-${stride}-${boundary}-record-counters")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "${indexed_record_flag}" "${stride}" "${boundary}")
          string(APPEND FEME_WARP_INDEXED_RECORD_COUNTER_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
      set(statistics_flag "--")
      if(ownership STREQUAL "reference")
        string(APPEND statistics_flag "reference-")
      endif()
      if(ordering STREQUAL "ordered")
        string(APPEND statistics_flag "ordered-")
      endif()
      string(APPEND statistics_flag "pipeline-statistics")
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${ownership}-direct-${ordering}-pipeline-statistics
        COMMAND warp-compiler-harness "${statistics_flag}")
      string(REPLACE "pipeline-statistics" "cross-queue-pipeline-statistics"
        cross_statistics_flag "${statistics_flag}")
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${ownership}-direct-${ordering}-cross-queue-pipeline-statistics
        COMMAND warp-compiler-harness "${cross_statistics_flag}")
      string(REPLACE "pipeline-statistics" "query-predicate"
        predicate_flag "${cross_statistics_flag}")
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${ownership}-direct-${ordering}-cross-queue-query-predicate
        COMMAND warp-compiler-harness "${predicate_flag}")
      foreach(query_kind IN ITEMS occlusion binary-occlusion)
        foreach(cross_queue IN ITEMS "" "cross-queue-")
          string(REPLACE "pipeline-statistics"
            "${cross_queue}${query_kind}-queries"
            query_flag "${statistics_flag}")
          set(gate "os-routed-warp-compiler-${ownership}-direct-${ordering}-${cross_queue}${query_kind}-queries")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "${query_flag}")
          string(APPEND FEME_WARP_OCCLUSION_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
      string(REPLACE "pipeline-statistics" "stream-output-queries"
        stream_query_flag "${cross_statistics_flag}")
      foreach(stream RANGE 0 3)
        set(gate "os-routed-warp-compiler-${ownership}-direct-${ordering}-cross-queue-stream-output-queries-${stream}")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "${stream_query_flag}-${stream}")
        string(APPEND FEME_WARP_STREAM_QUERY_GATES "    \"${gate}\",\n")
      endforeach()
    endforeach()
    foreach(queue IN ITEMS direct compute copy)
      foreach(ordering IN ITEMS normal ordered)
        set(timestamp_flag "--")
        if(ownership STREQUAL "reference")
          string(APPEND timestamp_flag "reference-")
        endif()
        if(ordering STREQUAL "ordered")
          string(APPEND timestamp_flag "ordered-")
        endif()
        if(queue STREQUAL "compute")
          string(APPEND timestamp_flag "compute-")
        elseif(queue STREQUAL "copy")
          string(APPEND timestamp_flag "copy-")
        endif()
        string(APPEND timestamp_flag "timestamp-queries")
        feme_add_probe_test(
          NAME os-routed-warp-compiler-${ownership}-${queue}-${ordering}-timestamp-queries
          COMMAND warp-compiler-harness "${timestamp_flag}")
        set(cross_timestamp_prefix "--")
        if(ownership STREQUAL "reference")
          string(APPEND cross_timestamp_prefix "reference-")
        endif()
        if(ordering STREQUAL "ordered")
          string(APPEND cross_timestamp_prefix "ordered-")
        endif()
        feme_add_probe_test(
          NAME os-routed-warp-compiler-${ownership}-${queue}-${ordering}-same-type-cross-queue-timestamp-queries
          COMMAND warp-compiler-harness
            "${cross_timestamp_prefix}same-type-cross-queue-timestamp-queries" "${queue}")
        if(NOT queue STREQUAL "copy")
          feme_add_probe_test(
            NAME os-routed-warp-compiler-${ownership}-${queue}-${ordering}-cross-queue-timestamp-queries
            COMMAND warp-compiler-harness
              "${cross_timestamp_prefix}cross-queue-timestamp-queries" "${queue}")
        endif()
      endforeach()
    endforeach()
  endforeach()
  foreach(queue IN ITEMS direct compute)
    foreach(operation IN ITEMS equal not-equal)
      foreach(ordering IN ITEMS normal ordered)
        set(snapshot_flag "--")
        if(ordering STREQUAL "ordered")
          string(APPEND snapshot_flag "ordered-")
        endif()
        if(queue STREQUAL "compute")
          string(APPEND snapshot_flag "compute-")
        endif()
        if(operation STREQUAL "not-equal")
          string(APPEND snapshot_flag "not-equal-")
        endif()
        string(APPEND snapshot_flag "predicate-snapshot-timestamp-queries")
        feme_add_probe_test(
          NAME os-routed-warp-compiler-owned-${queue}-${operation}-${ordering}-predicate-snapshot-timestamp-queries
          COMMAND warp-compiler-harness "${snapshot_flag}")
      endforeach()
    endforeach()
  endforeach()
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-buffer-commands
    COMMAND warp-compiler-harness --ordered-buffer-commands)
  foreach(ownership IN ITEMS owned reference)
    foreach(queue IN ITEMS direct bundle compute copy)
      foreach(ordering IN ITEMS normal ordered)
        set(immediate_flag "--")
        if(ownership STREQUAL "reference")
          string(APPEND immediate_flag "reference-")
        endif()
        if(ordering STREQUAL "ordered")
          string(APPEND immediate_flag "ordered-")
        endif()
        string(APPEND immediate_flag "immediate-writes")
        feme_add_probe_test(
          NAME os-routed-warp-compiler-${ownership}-${queue}-${ordering}-immediate-writes
          COMMAND warp-compiler-harness "${immediate_flag}" "${queue}")
      endforeach()
    endforeach()
  endforeach()
  set(FEME_WARP_ATOMIC_COPY_GATES "")
  foreach(ownership IN ITEMS owned reference)
    foreach(queue IN ITEMS direct compute copy)
      foreach(ordering IN ITEMS normal ordered)
        set(atomic_flag "--")
        if(ownership STREQUAL "reference")
          string(APPEND atomic_flag "reference-")
        endif()
        if(ordering STREQUAL "ordered")
          string(APPEND atomic_flag "ordered-")
        endif()
        string(APPEND atomic_flag "atomic-copies")
        set(gate "os-routed-warp-compiler-${ownership}-${queue}-${ordering}-atomic-copies")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "${atomic_flag}" "${queue}")
        string(APPEND FEME_WARP_ATOMIC_COPY_GATES "    \"${gate}\",\n")
      endforeach()
    endforeach()
  endforeach()
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-buffer-commands
    COMMAND warp-compiler-harness --reference-buffer-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-indirect-commands
    COMMAND warp-compiler-harness --indirect-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-indirect-commands
    COMMAND warp-compiler-harness --reference-indirect-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-indirect-commands
    COMMAND warp-compiler-harness --ordered-indirect-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-predicate-commands
    COMMAND warp-compiler-harness --predicate-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-predicate-commands
    COMMAND warp-compiler-harness --reference-predicate-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-predicate-commands
    COMMAND warp-compiler-harness --ordered-predicate-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-predicate-indirect-commands
    COMMAND warp-compiler-harness --predicate-indirect-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-predicate-indirect-commands
    COMMAND warp-compiler-harness --reference-predicate-indirect-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-predicate-indirect-commands
    COMMAND warp-compiler-harness --ordered-predicate-indirect-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-cbv-commands
    COMMAND warp-compiler-harness --cbv-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-cbv-commands
    COMMAND warp-compiler-harness --reference-cbv-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-cbv-commands
    COMMAND warp-compiler-harness --ordered-cbv-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-constant-commands
    COMMAND warp-compiler-harness --constant-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-constant-commands
    COMMAND warp-compiler-harness --reference-constant-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-constant-commands
    COMMAND warp-compiler-harness --ordered-constant-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-visibility-commands
    COMMAND warp-compiler-harness --visibility-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-visibility-commands
    COMMAND warp-compiler-harness --reference-visibility-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-visibility-commands
    COMMAND warp-compiler-harness --ordered-visibility-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-table-commands
    COMMAND warp-compiler-harness --table-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-table-commands
    COMMAND warp-compiler-harness --reference-table-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-table-commands
    COMMAND warp-compiler-harness --ordered-table-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-view-commands
    COMMAND warp-compiler-harness --view-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-view-commands
    COMMAND warp-compiler-harness --reference-view-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-view-commands
    COMMAND warp-compiler-harness --ordered-view-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-structured-view-commands
    COMMAND warp-compiler-harness --structured-view-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-structured-view-commands
    COMMAND warp-compiler-harness --reference-structured-view-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-structured-view-commands
    COMMAND warp-compiler-harness --ordered-structured-view-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-array-commands
    COMMAND warp-compiler-harness --array-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-array-commands
    COMMAND warp-compiler-harness --reference-array-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-array-commands
    COMMAND warp-compiler-harness --ordered-array-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-structured-array-commands
    COMMAND warp-compiler-harness --structured-array-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-structured-array-commands
    COMMAND warp-compiler-harness --reference-structured-array-commands)
  feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-structured-array-commands
    COMMAND warp-compiler-harness --ordered-structured-array-commands)
  foreach(operation IN ITEMS increment decrement append consume)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-counter-${operation}-commands
      COMMAND warp-compiler-harness --counter-${operation}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-reference-counter-${operation}-commands
      COMMAND warp-compiler-harness --reference-counter-${operation}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-counter-${operation}-commands
      COMMAND warp-compiler-harness --ordered-counter-${operation}-commands)
    foreach(mode IN ITEMS "" "ordered-" "reference-")
      set(owner "owned-${mode}")
      if(mode STREQUAL "reference-")
        set(owner "${mode}")
      endif()
      set(gate "os-routed-warp-compiler-${owner}unbounded-counter-${operation}-commands")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "--${mode}counter-${operation}-commands" unbounded)
      string(APPEND FEME_WARP_UNBOUNDED_COUNTER_GATES "    \"${gate}\",\n")
    endforeach()
  endforeach()
  set(WARP_TYPED_FORMATS uint sint float uint2 sint2 float2 uint4 sint4 float4
    uint16 sint16 float16 uint8 sint8 unorm8
    uint16x4 sint16x4 float16x4 uint8x4 sint8x4 unorm8x4
    uint8x2 sint8x2 uint16x2 sint16x2 float16x2)
  set(FEME_WARP_PACKED_GATES "")
  set(FEME_WARP_TYPED_UAV_GATES "")
  foreach(scalar IN LISTS WARP_TYPED_FORMATS)
    foreach(prefix IN ITEMS owned owned-ordered owned-dxil reference)
      string(APPEND FEME_WARP_TYPED_UAV_GATES
        "    \"os-routed-warp-compiler-${prefix}-typed-uav-${scalar}-commands\",\n")
    endforeach()
    if(scalar MATCHES "(16|8)")
      foreach(prefix IN ITEMS owned owned-ordered owned-dxil reference)
        foreach(binding IN ITEMS typed mapped-typed)
          string(APPEND FEME_WARP_PACKED_GATES
            "    \"os-routed-warp-compiler-${prefix}-${binding}-${scalar}-commands\",\n")
        endforeach()
      endforeach()
    endif()
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-typed-${scalar}-commands
      COMMAND warp-compiler-harness --typed-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-reference-typed-${scalar}-commands
      COMMAND warp-compiler-harness --reference-typed-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-typed-${scalar}-commands
      COMMAND warp-compiler-harness --ordered-typed-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-mapped-typed-${scalar}-commands
      COMMAND warp-compiler-harness --mapped-typed-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-reference-mapped-typed-${scalar}-commands
      COMMAND warp-compiler-harness --mapped-reference-typed-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-mapped-typed-${scalar}-commands
      COMMAND warp-compiler-harness --mapped-ordered-typed-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-typed-uav-${scalar}-commands
      COMMAND warp-compiler-harness --typed-uav-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-reference-typed-uav-${scalar}-commands
      COMMAND warp-compiler-harness --reference-typed-uav-${scalar}-commands)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-ordered-typed-uav-${scalar}-commands
      COMMAND warp-compiler-harness --ordered-typed-uav-${scalar}-commands)
  endforeach()
  find_program(FEME_DXC_EXECUTABLE NAMES dxc
    DOC "DXC for original owned-DXIL execution fixtures")
  if(FEME_DXC_EXECUTABLE)
    set(FEME_WARP_PROFILE_DXC_EVIDENCE true)
    get_filename_component(FEME_COMPILER_DIRECTORY
      "${FEME_WARP_COMPILER_DLL}" DIRECTORY)
    find_program(FEME_SPLIT_FILE_EXECUTABLE NAMES split-file
      HINTS "${FEME_COMPILER_DIRECTORY}" REQUIRED)
    set(record_source "${CMAKE_CURRENT_SOURCE_DIR}/RecordCounters.hlsl")
    set(record_fixtures)
    foreach(kind IN ITEMS single indexed bounds)
      set(indexed 1)
      set(bounded 0)
      set(record_workloads "${kind}")
      if(kind STREQUAL "single")
        set(indexed 0)
      elseif(kind STREQUAL "indexed")
        list(APPEND record_workloads null)
      else()
        set(bounded 1)
      endif()
      foreach(stride IN ITEMS 16 32)
        math(EXPR words "${stride} / 4")
        foreach(ownership IN ITEMS owned reference)
          set(branch 0)
          if(ownership STREQUAL "reference" AND indexed)
            set(branch 1)
          endif()
          foreach(phase IN ITEMS append consume)
            set(record_${phase}_fixture
              "${WARP_COMPILER_OUTPUT_DIR}/record-counters-${ownership}-${kind}-${stride}-${phase}.dxil")
            set(phase_define)
            if(phase STREQUAL "consume")
              set(phase_define -DCONSUME=1)
            endif()
            add_custom_command(OUTPUT "${record_${phase}_fixture}"
              COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
                -DRECORD_WORDS=${words} -DINDEXED_RECORDS=${indexed}
                -DBOUNDED_RECORDS=${bounded}
                -DBRANCH_COUNTER_SELECTION=${branch} ${phase_define}
                -Fo "${record_${phase}_fixture}" "${record_source}"
              DEPENDS "${record_source}"
              VERBATIM)
            list(APPEND record_fixtures "${record_${phase}_fixture}")
          endforeach()
          foreach(ordering IN ITEMS normal ordered)
            set(record_flag "--")
            if(ownership STREQUAL "reference")
              string(APPEND record_flag "reference-")
            endif()
            if(ordering STREQUAL "ordered")
              string(APPEND record_flag "ordered-")
            endif()
            string(APPEND record_flag "dxil-record-counters")
            foreach(queue IN ITEMS direct compute)
              foreach(workload IN LISTS record_workloads)
                set(gate "os-routed-warp-compiler-${ownership}-${queue}-${ordering}-${stride}-${workload}-dxil-record-counters")
                feme_add_probe_test(NAME "${gate}"
                  COMMAND warp-compiler-harness "${record_flag}"
                    "${record_append_fixture}" "${record_consume_fixture}"
                    "${queue}" "${stride}" "${workload}")
                string(APPEND FEME_WARP_DXIL_RECORD_COUNTER_GATES "    \"${gate}\",\n")
              endforeach()
            endforeach()
          endforeach()
        endforeach()
      endforeach()
    endforeach()
    add_custom_target(warp-dxil-record-counter-fixtures
      DEPENDS ${record_fixtures})
    add_dependencies(warp-compiler-harness warp-dxil-record-counter-fixtures)
    set(graphics_source "${CMAKE_CURRENT_SOURCE_DIR}/GraphicsFirstTriangle.hlsl")
    set(graphics_fixtures)
    foreach(entry IN ITEMS VSMain PSMain IdsVSMain IdsPSMain)
      set(profile vs_6_0)
      if(entry MATCHES "PSMain$")
        set(profile ps_6_0)
      endif()
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/graphics-first-triangle-${entry}.dxil")
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T ${profile} -E ${entry}
          -Fo "${fixture}" "${graphics_source}"
        DEPENDS "${graphics_source}"
        VERBATIM)
      list(APPEND graphics_fixtures "${fixture}")
    endforeach()
    add_custom_target(warp-graphics-first-triangle-fixtures
      DEPENDS ${graphics_fixtures})
    add_dependencies(warp-compiler-harness
      warp-graphics-first-triangle-fixtures)
    foreach(owner IN ITEMS owned reference)
      set(mode "")
      if(owner STREQUAL "reference")
        set(mode "reference-")
      endif()
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${owner}-graphics-first-triangle
        COMMAND warp-compiler-harness "--${mode}graphics-first-triangle"
          ${graphics_fixtures})
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${owner}-graphics-first-triangle-dxbc
        COMMAND warp-compiler-harness "--${mode}graphics-first-triangle"
          "${graphics_source}" legacy)
    endforeach()
    # --graphics-pipeline MODE PREFIX loads PREFIX-<Entry>.dxil per entry.
    set(graphics_pipeline_topologies_source GraphicsTopologies.hlsl)
    set(graphics_pipeline_topologies_entries ColorVS ColorPS IdsVS)
    set(graphics_pipeline_linkage_source GraphicsLinkage.hlsl)
    set(graphics_pipeline_linkage_entries SubsetVS SubsetPS PositionVS
      SystemPS WideVS NarrowPS PackedVS PackedPS MissingPS)
    set(graphics_pipeline_bindings_source GraphicsBindings.hlsl)
    set(graphics_pipeline_bindings_entries TransformVS ConstantPS QuadVS
      BufferVS ColorPS LoadPS StaticSamplePS HeapSamplePS SamplePS WritePS)
    set(graphics_depth_entries DepthVS ColorPS DepthPS GreaterEqualPS
      LessEqualPS DepthOnlyPS ReadDepthPS ReadStencilPS ReadOnlyPS LateUAVPS
      EarlyUAVPS)
    foreach(depth_mode IN ITEMS depth stencil depth-bias depth-output)
      set(graphics_pipeline_${depth_mode}_source GraphicsDepth.hlsl)
      set(graphics_pipeline_${depth_mode}_entries ${graphics_depth_entries})
    endforeach()
    set(graphics_blend_entries FullVS FloatPS UintPS IntPS DualPS FloatMRTPS
      UintMRTPS MixedPS)
    foreach(blend_mode IN ITEMS blend logic-op mrt rt-formats)
      set(graphics_pipeline_${blend_mode}_source GraphicsBlend.hlsl)
      set(graphics_pipeline_${blend_mode}_entries ${graphics_blend_entries})
    endforeach()
    set(graphics_raster_entries ClipVS ColorPS FacePS PositionPS InterpVS
      LinearPS CentroidPS SamplePS NoPerspPS FlatPS IndexVS IndexPS CoarsePS
      FinePS AttrDerivPS DiscardPS CountPS CountOnlyPS Clip8VS ClipReadPS
      Cull8VS MixedVS WhitePS Helper66PS)
    set(graphics_raster_modes raster-rules cull-fill lines viewports
      interpolation derivatives clip-distance)
    foreach(raster_mode IN LISTS graphics_raster_modes)
      set(graphics_pipeline_${raster_mode}_source GraphicsRaster.hlsl)
      set(graphics_pipeline_${raster_mode}_entries ${graphics_raster_entries})
    endforeach()
    set(graphics_msaa_entries FullVS PlainVS ColorPS IndexPS CoverageInPS
      CoverageOutPS LinearPS CentroidPS SamplePS EvalSamplePS EvalCentroidPS
      EvalSnappedPS DepthPS CountPS DumpCS DumpDepthCS DumpUintCS DumpArrayCS
      PositionsCS TargetPositionPS TargetCenterPS UintPS SintPS)
    set(graphics_msaa_modes msaa-coverage msaa-shading msaa-resolve msaa-depth
      msaa-forced sample-positions sample-positions-programmable
      msaa-format-support msaa-share msaa-share-to-owned msaa-share-to-reference
      msaa-views msaa-target-positions
      msaa-resolve-modes msaa-copies video-render-targets)
    # Stock WARP miscovers and removes the device for most programmable
    # sample patterns, so only FeMe runs the exhaustive pattern checks.
    set(graphics_owned_only_modes sample-positions-programmable)
    foreach(msaa_mode IN LISTS graphics_msaa_modes)
      set(graphics_pipeline_${msaa_mode}_source GraphicsMSAA.hlsl)
      set(graphics_pipeline_${msaa_mode}_entries ${graphics_msaa_entries})
    endforeach()
    set(graphics_geometry_entries PassVS InstVS ColorPS PointGS LineGS
      LineAdjGS TriGS TriAdjGS Inst32GS Inst3GS PointOutGS LineOutGS PrimOutGS
      PrimPS LayerGS LayerPS BindGS StripGS LineStripGS StreamsGS Stream1PS
      Stream0PS)
    set(graphics_geometry_modes geometry-shader gs-instancing gs-layers
      stream-output so-statistics)
    foreach(geometry_mode IN LISTS graphics_geometry_modes)
      set(graphics_pipeline_${geometry_mode}_source GraphicsGeometry.hlsl)
      set(graphics_pipeline_${geometry_mode}_entries
        ${graphics_geometry_entries})
    endforeach()
    # The -dxbc modes compile GraphicsGeometry.hlsl with the shader model 5
    # profiles at run time, so PREFIX is the source itself.
    foreach(geometry_mode IN ITEMS geometry-shader stream-output)
      foreach(owner IN ITEMS owned reference)
        set(mode "")
        if(owner STREQUAL "reference")
          set(mode "reference-")
        endif()
        feme_add_probe_test(
          NAME os-routed-warp-compiler-${owner}-graphics-${geometry_mode}-dxbc
          COMMAND warp-compiler-harness "--${mode}graphics-pipeline"
            ${geometry_mode}-dxbc
            "${CMAKE_CURRENT_SOURCE_DIR}/GraphicsGeometry.hlsl")
      endforeach()
    endforeach()
    set(graphics_tessellation_entries PassVS TriIntegerHS TriPow2HS TriOddHS
      TriEvenHS TriEvenCcwHS TriOddPointHS QuadIntegerHS QuadPow2HS QuadOddHS
      QuadEvenHS QuadOddCcwHS QuadIntegerPointHS IsoIntegerHS IsoPow2HS
      IsoOddHS IsoEvenHS IsoEvenPointHS QuadMaxHS TriDS QuadDS IsoDS RenderDS
      RenderPS RenderGS RenderGSPS RecordGS PatchDS)
    foreach(count RANGE 1 32)
      list(APPEND graphics_tessellation_entries Patch${count}HS)
    endforeach()
    set(graphics_tessellation_modes tessellation-domains tessellation-pipeline
      patch-topologies)
    foreach(tessellation_mode IN LISTS graphics_tessellation_modes)
      set(graphics_pipeline_${tessellation_mode}_source GraphicsTessellation.hlsl)
      set(graphics_pipeline_${tessellation_mode}_entries
        ${graphics_tessellation_entries})
      foreach(owner IN ITEMS owned reference)
        set(mode "")
        if(owner STREQUAL "reference")
          set(mode "reference-")
        endif()
        feme_add_probe_test(
          NAME os-routed-warp-compiler-${owner}-graphics-${tessellation_mode}-dxbc
          COMMAND warp-compiler-harness "--${mode}graphics-pipeline"
            ${tessellation_mode}-dxbc
            "${CMAKE_CURRENT_SOURCE_DIR}/GraphicsTessellation.hlsl")
      endforeach()
    endforeach()
    set(graphics_query_modes occlusion-queries pipeline-statistics
      predicated-draws)
    foreach(query_mode IN LISTS graphics_query_modes)
      set(graphics_pipeline_${query_mode}_source GraphicsQuery.hlsl)
      set(graphics_pipeline_${query_mode}_entries QuadVS ColorPS GreenPS
        DiscardPS CoveragePS SamplePS EarlyPS DepthPS PassGS TwiceGS StripGS
        InstGS AdjGS NoneGS TriHS TriDS)
    endforeach()
    set(graphics_indirect_modes execute-indirect bundles)
    foreach(indirect_mode IN LISTS graphics_indirect_modes)
      set(graphics_pipeline_${indirect_mode}_source GraphicsIndirect.hlsl)
      set(graphics_pipeline_${indirect_mode}_entries MoveVS ConstPS CbvPS
        BufferPS TablePS)
    endforeach()
    set(graphics_cache_modes cached-pso pipeline-library)
    foreach(cache_mode IN LISTS graphics_cache_modes)
      set(graphics_pipeline_${cache_mode}_source GraphicsCache.hlsl)
      set(graphics_pipeline_${cache_mode}_entries QuadVS ColorPS FillCS)
    endforeach()
    set(graphics_input_modes vertex-formats instancing unbounded-tables)
    foreach(input_mode IN LISTS graphics_input_modes)
      set(graphics_pipeline_${input_mode}_source GraphicsInput.hlsl)
      set(graphics_pipeline_${input_mode}_entries FloatVS UintVS IntVS
        InstanceVS TableVS FullVS TablePS)
    endforeach()
    # caps compares every graphics CheckFeatureSupport answer with stock WARP;
    # ddi-caps checks the answers derived from the DDI 0110 caps, and for the
    # owned driver the negotiated version; corpus renders combined-feature
    # scenes and compares them with stock golden hashes.
    set(graphics_pipeline_caps_entries)
    set(graphics_pipeline_ddi-caps_entries)
    # gap-report checks each driver's feature level 12_2 answers against the
    # checked-in W4 gap report, which is its PREFIX.
    foreach(owner IN ITEMS owned reference)
      set(mode "")
      if(owner STREQUAL "reference")
        set(mode "reference-")
      endif()
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${owner}-graphics-gap-report
        COMMAND warp-compiler-harness "--${mode}graphics-pipeline" gap-report
          "${CMAKE_CURRENT_SOURCE_DIR}/../../docs/WARPW4GapReport.json")
      # gap-report-w5 checks the W5 capability answers, rows and accepted
      # deviations against the checked-in W5 gap report.
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${owner}-graphics-gap-report-w5
        COMMAND warp-compiler-harness "--${mode}graphics-pipeline"
          gap-report-w5
          "${CMAKE_CURRENT_SOURCE_DIR}/../../docs/WARPW5GapReport.json")
      # gap-report-w6 checks the W6 capability answers and the deferrals that
      # remain after W6 against the checked-in W6 gap report.
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${owner}-graphics-gap-report-w6
        COMMAND warp-compiler-harness "--${mode}graphics-pipeline"
          gap-report-w6
          "${CMAKE_CURRENT_SOURCE_DIR}/../../docs/WARPW6GapReport.json")
    endforeach()
    set(graphics_pipeline_corpus_source GraphicsCorpus.hlsl)
    set(graphics_pipeline_corpus_entries MeshVS MeshPS ColorVS ColorPS FlatPS
      TintPS FullVS PointVS SpriteGS SpritePS PatchVS QuadHS QuadDS WirePS
      InstanceVS GBufferVS GBufferPS LightPS)
    # corpus-w4 renders the W4 scenes with shader model 6.5 fixtures.
    set(graphics_pipeline_corpus-w4_source GraphicsCorpusW4.hlsl)
    set(graphics_pipeline_corpus-w4_entries FlatVS FlatPS PlacePS InnerPS
      FullVS ViewVS RovPS SamplesPS TiledPS CellAS CellMS CellPS)
    set(graphics_pipeline_corpus-w4_model 6_5)
    # corpus-w6 renders the W6 scenes with shader model 6.8 fixtures.
    set(graphics_pipeline_corpus-w6_source GraphicsCorpusW6.hlsl)
    set(graphics_pipeline_corpus-w6_entries FlatVS FlatPS FullVS DisplayPS
      GBufferPS FilterCS MaterialPS VisibilityPS SampleTintCS ReceiverVS
      ReceiverPS DerivAS DerivMS)
    set(graphics_pipeline_corpus-w6_model 6_8)
    # The shader-model modes compile GraphicsShaderModel.hlsl at shader model
    # 6.5 and compare each operation family with an analytic model.
    set(graphics_shader_model_modes sm61-view-id sm61-barycentrics
      sm62-native16 sm62-min-precision sm62-denorm sm60-int64-double sm64-dot
      sm65-wave-match sm65-rays)
    set(graphics_pipeline_sm61-view-id_entries ViewVS ViewPS)
    set(graphics_pipeline_sm61-barycentrics_entries BaryVS BaryPS
      BaryLinearPS)
    set(graphics_pipeline_sm62-native16_entries HalfCS)
    set(graphics_pipeline_sm62-min-precision_entries MinCS)
    set(graphics_pipeline_sm62-denorm_entries PreserveCS FtzCS AnyCS)
    set(graphics_pipeline_sm60-int64-double_entries WideCS)
    set(graphics_pipeline_sm64-dot_entries HalfDotCS)
    set(graphics_pipeline_sm65-wave-match_entries WaveCS)
    # FeMe accepts DXR and inline ray tracing like stock since W5 (row A2).
    set(graphics_pipeline_sm65-rays_entries RayQueryCS RayLIB)
    foreach(sm_mode IN LISTS graphics_shader_model_modes)
      set(graphics_pipeline_${sm_mode}_source GraphicsShaderModel.hlsl)
      set(graphics_pipeline_${sm_mode}_model 6_5)
    endforeach()
    # The raster-feature modes check group C of the W4 acceptance list.
    set(graphics_raster_feature_modes conservative depth-bounds rov
      stencil-ref view-instancing vrs stencil-faces triangle-fan dynamic-state
      narrow-lines sampler-flags guarantees castable-formats null-buffer-views)
    foreach(feature_mode IN LISTS graphics_raster_feature_modes)
      set(graphics_pipeline_${feature_mode}_source GraphicsRasterFeatures.hlsl)
      set(graphics_pipeline_${feature_mode}_model 6_5)
    endforeach()
    set(graphics_pipeline_conservative_entries DepthVS ConservativePS
      InnerCoveragePS)
    set(graphics_pipeline_depth-bounds_entries DepthVS ColorPS)
    set(graphics_pipeline_rov_entries DepthVS RovPS)
    set(graphics_pipeline_stencil-ref_entries DepthVS StencilRefPS)
    set(graphics_pipeline_view-instancing_entries ViewVS ViewPS ViewIndexVS
      ViewIndexPS ViewGS ViewHS ViewDS)
    set(graphics_pipeline_vrs_entries DepthVS VrsPS VrsDepthPS)
    set(graphics_pipeline_stencil-faces_entries DepthVS ColorPS)
    set(graphics_pipeline_triangle-fan_entries FlatVS FlatPS)
    set(graphics_pipeline_dynamic-state_entries DepthVS ColorPS)
    set(graphics_pipeline_narrow-lines_entries DepthVS ColorPS)
    set(graphics_pipeline_sampler-flags_entries SamplerCS)
    set(graphics_pipeline_guarantees_entries DepthVS TwoTargetPS PointCS
      AnisoCS)
    set(graphics_pipeline_castable-formats_entries CastWriteCS CastReadCS
      BlockWriteCS BlockReadCS)
    set(graphics_pipeline_null-buffer-views_entries NullViewsCS)
    # The tiled modes check group D of the W4 acceptance list.
    set(graphics_tiled_modes tiled-caps tiled-resources tiled-layout
      tiled-mappings tiled-copy-tiles tiled-swizzle tiled-msaa tiled-shader
      tiled-residency)
    set(graphics_pipeline_tiled-shader_entries FillCS ReadCS TexLoadCS VolLoadCS
      TexWriteCS SampleCS QuadVS ClampPS PlainPS)
    set(graphics_pipeline_tiled-msaa_entries MsLoadCS)
    foreach(tiled_mode IN LISTS graphics_tiled_modes)
      set(graphics_pipeline_${tiled_mode}_source GraphicsTiled.hlsl)
      set(graphics_pipeline_${tiled_mode}_model 6_5)
    endforeach()
    set(graphics_pipeline_tiled-residency_source GraphicsResidency.hlsl)
    set(graphics_pipeline_tiled-residency_entries ResidencyCS ResidencyCmpCS)
    # tiled-residency-dxbc compiles GraphicsResidency.hlsl with cs_5_0 at run
    # time, so PREFIX is the source itself.
    foreach(owner IN ITEMS owned reference)
      set(mode "")
      if(owner STREQUAL "reference")
        set(mode "reference-")
      endif()
      feme_add_probe_test(
        NAME os-routed-warp-compiler-${owner}-graphics-tiled-residency-dxbc
        COMMAND warp-compiler-harness "--${mode}graphics-pipeline"
          tiled-residency-dxbc
          "${CMAKE_CURRENT_SOURCE_DIR}/GraphicsResidency.hlsl")
    endforeach()
    # The mesh modes check group E of the W4 acceptance list.
    set(graphics_mesh_modes mesh-basic mesh-amplification mesh-attributes
      mesh-indirect mesh-statistics mesh-limits mesh-library mesh-admission)
    # Stock WARP has no memory budget to deny the mesh storage reservation.
    list(APPEND graphics_owned_only_modes mesh-admission)
    set(graphics_pipeline_mesh-basic_entries RectMS OrderMS GridMS LineMS
      ColorPS)
    set(graphics_pipeline_mesh-amplification_entries CellAS CellMS BigAS BigMS
      ColorPS)
    set(graphics_pipeline_mesh-attributes_entries AttrMS AttrPS ViewMS ColorPS)
    set(graphics_pipeline_mesh-indirect_entries RectMS ColorPS)
    set(graphics_pipeline_mesh-statistics_entries RectMS CellAS CellMS CullMS
      EmptyMS ColorPS)
    set(graphics_pipeline_mesh-limits_entries CullMS EmptyMS RangeMS CountMS
      ColorPS)
    set(graphics_pipeline_mesh-library_entries RectMS CellAS CellMS ColorPS)
    set(graphics_pipeline_mesh-admission_entries BigAS BigMS ColorPS)
    foreach(mesh_mode IN LISTS graphics_mesh_modes)
      set(graphics_pipeline_${mesh_mode}_source GraphicsMesh.hlsl)
      set(graphics_pipeline_${mesh_mode}_model 6_5)
    endforeach()
    # The feedback modes check group F of the W4 acceptance list.
    set(graphics_feedback_modes feedback-caps feedback-resources
      feedback-write feedback-resolve feedback-clear feedback-tiled)
    set(graphics_feedback_shaders LevelCS GradCS GradClampCS ArrayLevelCS
      ArrayGradCS LevelVS QuadVS ImplicitPS ClampPS BiasPS ArrayPS)
    set(graphics_pipeline_feedback-write_entries ${graphics_feedback_shaders})
    set(graphics_pipeline_feedback-tiled_entries LevelCS QuadVS ImplicitPS)
    foreach(feedback_mode IN LISTS graphics_feedback_modes)
      set(graphics_pipeline_${feedback_mode}_source GraphicsSamplerFeedback.hlsl)
      set(graphics_pipeline_${feedback_mode}_model 6_5)
    endforeach()
    # The enhanced-barrier modes check group B of the W6 acceptance list.
    set(graphics_barrier_modes enhanced-barriers enhanced-layouts enhanced-queues)
    foreach(barrier_mode IN LISTS graphics_barrier_modes)
      set(graphics_pipeline_${barrier_mode}_source GraphicsEnhancedBarriers.hlsl)
      set(graphics_pipeline_${barrier_mode}_entries FillCS ReadCS StepCS)
    endforeach()
    # The presentation modes check group A of the W6 acceptance list in a real
    # window on the interactive desktop.
    set(graphics_present_modes present-flip present-resize present-blt
      present-queries)
    foreach(present_mode IN LISTS graphics_present_modes)
      set(graphics_pipeline_${present_mode}_source GraphicsPresent.hlsl)
      set(graphics_pipeline_${present_mode}_entries TriVS TriPS)
    endforeach()
    # The shader-model 6.6 modes check group C of the W6 acceptance list.
    set(graphics_sm66_feature_modes sm66-handles sm66-heap sm66-atomic64
      sm66-pack sm66-helper sm66-wave-size sm66-derivatives sm66-float-atomics)
    set(graphics_pipeline_sm66-handles_entries HandlesCS HandlesVS HandlesPS)
    set(graphics_pipeline_sm66-heap_entries HeapCS HeapVS HeapPS)
    set(graphics_pipeline_sm66-atomic64_entries Atomic64CS)
    set(graphics_pipeline_sm66-pack_entries PackCS HalfPackCS)
    set(graphics_pipeline_sm66-helper_entries HelperVS HelperPS HelperCS)
    set(graphics_pipeline_sm66-wave-size_entries Wave4CS Wave8CS Wave16CS
      Wave32CS Wave64CS Wave128CS)
    set(graphics_pipeline_sm66-derivatives_entries DerivCS DerivLinearCS
      DerivMS DerivAS PayloadMS)
    set(graphics_pipeline_sm66-float-atomics_entries FloatAtomicCS)
    foreach(sm_mode IN LISTS graphics_sm66_feature_modes)
      set(graphics_pipeline_${sm_mode}_source GraphicsSM66.hlsl)
      set(graphics_pipeline_${sm_mode}_model 6_6)
    endforeach()
    set(graphics_sm67_feature_modes sm67-texture-ops sm67-msaa-uav
      sm67-quad-vote sm67-helper-lanes)
    set(graphics_pipeline_sm67-texture-ops_entries TexOpsCS HalfRawCS)
    set(graphics_pipeline_sm67-msaa-uav_entries MSAAWriteCS MSAAReadCS)
    set(graphics_pipeline_sm67-quad-vote_entries QuadVoteCS FullVS QuadVotePS
      HelperVS QuadHelperPS)
    set(graphics_pipeline_sm67-helper-lanes_entries HelperVS ExcludePS
      IncludePS)
    foreach(sm_mode IN LISTS graphics_sm67_feature_modes)
      set(graphics_pipeline_${sm_mode}_source GraphicsSM67.hlsl)
      set(graphics_pipeline_${sm_mode}_model 6_7)
    endforeach()
    # The shader-model 6.8 modes check group E of the W6 acceptance list.
    set(graphics_sm68_feature_modes sm68-sample-cmp sm68-start-location
      sm68-wave-size-range sm68-barriers)
    set(graphics_pipeline_sm68-sample-cmp_entries CmpVS CmpBiasPS CmpGradCS)
    set(graphics_pipeline_sm68-start-location_entries StartVS)
    set(graphics_pipeline_sm68-wave-size-range_entries Range4To16CS
      Range4To64CS Range8To16CS Range16To128CS)
    set(graphics_pipeline_sm68-barriers_entries BarrierCS)
    foreach(sm_mode IN LISTS graphics_sm68_feature_modes)
      set(graphics_pipeline_${sm_mode}_source GraphicsSM68.hlsl)
      set(graphics_pipeline_${sm_mode}_model 6_8)
    endforeach()
    # The shader-model 6.9/6.10 modes check the W8 rows. Their fixtures need
    # a dxc that compiles cs_6_10: FEME_DXC_SM610, else FEME_DXC_EXECUTABLE
    # when it can; without one the modes are not registered.
    set(FEME_DXC_SM610 "" CACHE FILEPATH
      "Path to a dxc.exe able to compile Shader Model 6.10 (optional)")
    set(sm610_dxc "${FEME_DXC_SM610}")
    if(NOT sm610_dxc)
      set(sm610_dxc "${FEME_DXC_EXECUTABLE}")
    endif()
    execute_process(
      COMMAND "${sm610_dxc}" -T cs_6_10 -E WaveIndexCS
        -Fo "${CMAKE_CURRENT_BINARY_DIR}/dxc-sm610-check.dxil"
        "${CMAKE_CURRENT_SOURCE_DIR}/GraphicsSM610.hlsl"
      RESULT_VARIABLE sm610_dxc_result OUTPUT_QUIET ERROR_QUIET)
    set(graphics_sm610_modes)
    if(sm610_dxc_result EQUAL 0)
      set(graphics_sm610_modes sm610-caps sm610-long-vectors sm610-group-wave)
      set(graphics_pipeline_sm610-long-vectors_entries LongVecCS)
      set(graphics_pipeline_sm610-long-vectors_model 6_9)
      set(graphics_pipeline_sm610-group-wave_entries WaveIndexCS)
      set(graphics_pipeline_sm610-group-wave_model 6_10)
      foreach(sm_mode IN LISTS graphics_sm610_modes)
        set(graphics_pipeline_${sm_mode}_source GraphicsSM610.hlsl)
        set(graphics_pipeline_${sm_mode}_dxc "${sm610_dxc}")
      endforeach()
      # sm610-rt-omm (W8 row D3) traces opacity micromaps through
      # RayTracingPipeline.hlsl's lib_6_3 library and the pipeline's
      # ALLOW_OPACITY_MICROMAPS flag.
      list(APPEND graphics_sm610_modes sm610-rt-omm)
      set(graphics_pipeline_sm610-rt-omm_source RayTracingPipeline.hlsl)
      set(graphics_pipeline_sm610-rt-omm_entries Pipeline65LIB Pipeline63LIB
        Paq67LIB)
    else()
      message(STATUS "No dxc compiles Shader Model 6.10; skipping the "
        "sm610 graphics modes (set FEME_DXC_SM610)")
    endif()
    # W8 F3: FEME_WARP_PREVIEW_REFERENCE (the preview stock d3d10warp.dll)
    # adds preview-reference twins of the sm610 modes. FEME_D3D12_PREVIEW_SDK
    # (the preview Agility SDK's bin\x64 directory, version
    # FEME_D3D12_PREVIEW_SDK_VERSION) runs those twins and preview-owned
    # copies of the modes on that runtime, which needs Developer Mode.
    set(FEME_WARP_PREVIEW_REFERENCE "" CACHE FILEPATH
      "Preview stock d3d10warp.dll for the W8 twins (optional)")
    set(FEME_D3D12_PREVIEW_SDK "" CACHE PATH
      "Preview Agility SDK D3D12Core.dll directory for the W8 twins (optional)")
    set(FEME_D3D12_PREVIEW_SDK_VERSION "721" CACHE STRING
      "D3D12SDKVersion of FEME_D3D12_PREVIEW_SDK")
    set(sm610_preview_env)
    if(FEME_D3D12_PREVIEW_SDK)
      file(TO_NATIVE_PATH "${FEME_D3D12_PREVIEW_SDK}/" sm610_preview_sdk)
      set(sm610_preview_env "FEME_D3D12_SDK_PATH=${sm610_preview_sdk}"
        "FEME_D3D12_SDK_VERSION=${FEME_D3D12_PREVIEW_SDK_VERSION}")
    endif()
    # The acceleration-structure modes check W5 rows A4 and B1 to B14.
    # rt-as-traverse reads FeMe's built bytes back (white box). The rt-query
    # modes run RayTracingQuery.hlsl's inline queries (rows F1 to F6) over
    # the same scenes and every RayQuery getter. The rt-pipeline modes run
    # RayTracingPipeline.hlsl's libraries (lib_6_5, lib_6_3 and a
    # PAQ-annotated lib_6_7) through state objects and DispatchRays (rows C,
    # D, E and G). rt-corpus renders RayTracingCorpus.hlsl's scenes through
    # a pipeline and inline queries and compares them with stock golden
    # hashes (row H2).
    set(graphics_raytracing_modes rt-as-build rt-as-update rt-as-copy
      rt-as-views rt-as-traverse rt-query-traverse rt-query-fields
      rt-pipeline-trace rt-pipeline-objects rt-corpus)
    list(APPEND graphics_owned_only_modes rt-as-traverse)
    foreach(rt_mode IN ITEMS rt-query-traverse rt-query-fields)
      set(graphics_pipeline_${rt_mode}_source RayTracingQuery.hlsl)
      set(graphics_pipeline_${rt_mode}_entries TraceCS TraceCullCS TraceVS
        FullVS TracePS TraceMS TraceAS EmptyMS)
      set(graphics_pipeline_${rt_mode}_model 6_5)
    endforeach()
    foreach(rt_mode IN ITEMS rt-pipeline-trace rt-pipeline-objects)
      set(graphics_pipeline_${rt_mode}_source RayTracingPipeline.hlsl)
      set(graphics_pipeline_${rt_mode}_entries Pipeline65LIB Pipeline63LIB
        Paq67LIB)
    endforeach()
    set(graphics_pipeline_rt-corpus_source RayTracingCorpus.hlsl)
    set(graphics_pipeline_rt-corpus_entries Corpus65LIB QueryCS FullVS QueryPS)
    set(graphics_pipeline_rt-corpus_model 6_5)
    # Strict IEEE math: DXC's default fast-math flags let each compiler
    # reassociate the camera and sphere math differently, which moves edge
    # pixels between FeMe and stock.
    set(graphics_pipeline_rt-corpus_flags -Gis)
    # ExtCall65LIB calls a function that ExtHelper65LIB defines.
    list(APPEND graphics_pipeline_rt-pipeline-objects_entries ExtCall65LIB
      ExtHelper65LIB)
    # The work-graph modes check W6 row E6 (WorkGraph.hlsl's lib_6_8 node
    # shaders, WarpWorkGraphProbe.cpp).
    set(graphics_workgraph_modes wg-caps wg-launch wg-inputs wg-bundle)
    foreach(wg_mode IN LISTS graphics_workgraph_modes)
      set(graphics_pipeline_${wg_mode}_source WorkGraph.hlsl)
      set(graphics_pipeline_${wg_mode}_entries Graph68LIB)
      set(graphics_pipeline_${wg_mode}_flags -enable-16bit-types)
    endforeach()
    # The limit and invalid-input modes (rows G1 to G3, G5 and G6) link
    # WorkGraphLimits.hlsl's nodes into named graphs, one case per mode.
    set(graphics_workgraph_limit_modes wg-limits wg-backing-large
      wg-backing-small wg-backing-zero wg-grid-above-max wg-bad-cpu-entry
      wg-bad-gpu-entry wg-over-alloc wg-over-index wg-ray-program
      wg-state-objects wg-generic-program)
    foreach(wg_mode IN LISTS graphics_workgraph_limit_modes)
      set(graphics_pipeline_${wg_mode}_source WorkGraphLimits.hlsl)
      set(graphics_pipeline_${wg_mode}_entries Graph68LIB)
    endforeach()
    # wg-corpus (row H2) renders WorkGraphCorpus.hlsl's scenes and compares
    # them with an analytic render and with stock golden hashes.
    set(graphics_pipeline_wg-corpus_source WorkGraphCorpus.hlsl)
    set(graphics_pipeline_wg-corpus_entries Graph68LIB)
    list(APPEND graphics_workgraph_limit_modes wg-corpus)
    # wg-state-objects (rows B5 and B6) adds nodes from a second library.
    list(APPEND graphics_pipeline_wg-state-objects_entries Addition68LIB)
    # wg-generic-program (row B9) offers a compute export to a generic
    # program, which the released runtimes refuse.
    list(APPEND graphics_pipeline_wg-generic-program_entries Generic68LIB)
    # Stock crashes the process on a bad entrypoint or array index and
    # removes the device past MaxRecords, so these run on FeMe only.
    list(APPEND graphics_owned_only_modes wg-bad-cpu-entry wg-bad-gpu-entry
      wg-over-alloc wg-over-index)
    # MODE-sm65 reruns MODE with its fixtures compiled at shader model 6.5.
    set(graphics_sm65_modes)
    foreach(base_mode IN ITEMS corpus bindings topologies cached-pso)
      set(graphics_pipeline_${base_mode}-sm65_source
        ${graphics_pipeline_${base_mode}_source})
      set(graphics_pipeline_${base_mode}-sm65_entries
        ${graphics_pipeline_${base_mode}_entries})
      set(graphics_pipeline_${base_mode}-sm65_model 6_5)
      list(APPEND graphics_sm65_modes ${base_mode}-sm65)
    endforeach()
    # MODE-sm66 reruns MODE with its fixtures compiled at shader model 6.6,
    # where DXC creates every handle with CreateHandleFromBinding.
    set(graphics_sm66_modes)
    foreach(base_mode IN ITEMS corpus bindings topologies cached-pso)
      set(graphics_pipeline_${base_mode}-sm66_source
        ${graphics_pipeline_${base_mode}_source})
      set(graphics_pipeline_${base_mode}-sm66_entries
        ${graphics_pipeline_${base_mode}_entries})
      set(graphics_pipeline_${base_mode}-sm66_model 6_6)
      list(APPEND graphics_sm66_modes ${base_mode}-sm66)
    endforeach()
    foreach(pipeline_mode IN ITEMS topologies linkage bindings depth stencil
        depth-bias depth-output blend logic-op mrt rt-formats
        ${graphics_raster_modes} ${graphics_msaa_modes}
        ${graphics_geometry_modes} ${graphics_tessellation_modes}
        ${graphics_query_modes} ${graphics_indirect_modes}
        ${graphics_cache_modes} ${graphics_input_modes} caps ddi-caps corpus
        corpus-w4 corpus-w6
        ${graphics_shader_model_modes} ${graphics_sm65_modes}
        ${graphics_sm66_feature_modes} ${graphics_sm66_modes}
        ${graphics_sm67_feature_modes}
        ${graphics_sm68_feature_modes} ${graphics_sm610_modes}
        ${graphics_raytracing_modes}
        ${graphics_raster_feature_modes} ${graphics_tiled_modes}
        ${graphics_mesh_modes} ${graphics_feedback_modes}
        ${graphics_barrier_modes} ${graphics_present_modes}
        ${graphics_workgraph_modes} ${graphics_workgraph_limit_modes})
      set(source
        "${CMAKE_CURRENT_SOURCE_DIR}/${graphics_pipeline_${pipeline_mode}_source}")
      set(prefix "${WARP_COMPILER_OUTPUT_DIR}/graphics-${pipeline_mode}")
      set(model 6_0)
      if(DEFINED graphics_pipeline_${pipeline_mode}_model)
        set(model ${graphics_pipeline_${pipeline_mode}_model})
      endif()
      set(fixtures)
      foreach(entry IN LISTS graphics_pipeline_${pipeline_mode}_entries)
        set(profile vs_${model})
        set(entry_args -E ${entry})
        if(entry MATCHES "66PS$")
          set(profile ps_6_6)
        elseif(entry MATCHES "PS$")
          set(profile ps_${model})
        elseif(entry MATCHES "CS$")
          set(profile cs_${model})
        elseif(entry MATCHES "GS$")
          set(profile gs_${model})
        elseif(entry MATCHES "HS$")
          set(profile hs_${model})
        elseif(entry MATCHES "DS$")
          set(profile ds_${model})
        elseif(entry MATCHES "MS$")
          set(profile ms_${model})
        elseif(entry MATCHES "AS$")
          set(profile as_${model})
        elseif(entry MATCHES "([0-9])([0-9])LIB$")
          # NAME<major><minor>LIB compiles a library at that model; Paq
          # libraries annotate their payloads with access qualifiers.
          set(profile lib_${CMAKE_MATCH_1}_${CMAKE_MATCH_2})
          set(entry_args)
          if(entry MATCHES "^Paq")
            list(APPEND entry_args -DPAQ -enable-payload-qualifiers
              -Wno-payload-access-perf -Wno-payload-access-shader
              -Wno-payload-access-trace)
          elseif(entry MATCHES "^ExtCall")
            list(APPEND entry_args -DEXT_CALL)
          elseif(entry MATCHES "^ExtHelper")
            list(APPEND entry_args -DEXT_HELPER)
          elseif(entry MATCHES "^Addition")
            list(APPEND entry_args -DADDITION)
          elseif(entry MATCHES "^Generic")
            list(APPEND entry_args -DGENERIC)
          endif()
        elseif(entry MATCHES "LIB$")
          # Ray-tracing libraries start at lib_6_3 and export every shader.
          set(profile lib_6_3)
          set(entry_args -DLIB)
        endif()
        list(APPEND entry_args ${graphics_pipeline_${pipeline_mode}_flags})
        set(dxc "${FEME_DXC_EXECUTABLE}")
        if(DEFINED graphics_pipeline_${pipeline_mode}_dxc)
          set(dxc "${graphics_pipeline_${pipeline_mode}_dxc}")
        endif()
        if(entry MATCHES "^Half")
          list(APPEND entry_args -enable-16bit-types)
        elseif(entry MATCHES "^Ftz")
          list(APPEND entry_args -denorm ftz)
        elseif(entry MATCHES "^Preserve")
          list(APPEND entry_args -denorm preserve)
        endif()
        add_custom_command(OUTPUT "${prefix}-${entry}.dxil"
          COMMAND "${dxc}" -T ${profile} ${entry_args}
            -Fo "${prefix}-${entry}.dxil" "${source}"
          DEPENDS "${source}"
          VERBATIM)
        list(APPEND fixtures "${prefix}-${entry}.dxil")
      endforeach()
      add_custom_target(warp-graphics-${pipeline_mode}-fixtures
        DEPENDS ${fixtures})
      add_dependencies(warp-compiler-harness
        warp-graphics-${pipeline_mode}-fixtures)
      if(pipeline_mode IN_LIST graphics_sm610_modes)
        # On the preview runtime nothing may skip.
        set(preview_check)
        if(sm610_preview_env)
          set(preview_check "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
            --required "Graphics pipeline ${pipeline_mode} PASS"
            --forbidden "SKIP")
        endif()
        if(EXISTS "${FEME_WARP_PREVIEW_REFERENCE}")
          file(TO_NATIVE_PATH "${FEME_WARP_PREVIEW_REFERENCE}" preview_module)
          feme_add_probe_test(
            NAME os-routed-warp-compiler-preview-reference-graphics-${pipeline_mode}
            COMMAND ${preview_check} "${CMAKE_COMMAND}" -E env
              ${sm610_preview_env}
              "FEME_WARP_REFERENCE_MODULE=${preview_module}"
              "$<TARGET_FILE:warp-compiler-harness>"
              --reference-graphics-pipeline ${pipeline_mode} "${prefix}")
        endif()
        if(sm610_preview_env)
          feme_add_probe_test(
            NAME os-routed-warp-compiler-preview-owned-graphics-${pipeline_mode}
            COMMAND ${preview_check} "${CMAKE_COMMAND}" -E env
              ${sm610_preview_env}
              "$<TARGET_FILE:warp-compiler-harness>"
              --graphics-pipeline ${pipeline_mode} "${prefix}")
        endif()
      endif()
      foreach(owner IN ITEMS owned reference)
        set(mode "")
        if(owner STREQUAL "reference")
          if(pipeline_mode IN_LIST graphics_owned_only_modes)
            continue()
          endif()
          set(mode "reference-")
        endif()
        if(pipeline_mode MATCHES "^corpus")
          feme_add_probe_test(
            NAME os-routed-warp-compiler-${owner}-graphics-${pipeline_mode}
            COMMAND warp-compiler-harness "--${mode}graphics-corpus"
              "${prefix}")
          continue()
        endif()
        if(pipeline_mode STREQUAL "mesh-admission")
          # As for compute groupshared, the worker route's 64 KiB parent
          # reflection reservations exceed the mesh storage, so only the
          # in-process route can deny inside it.
          set(mesh_admission_site)
          if(NOT FEME_WARP_COMPILER_SERVICE)
            set(mesh_admission_site --required
              "FeMe WARP graphics pipeline: mesh storage admission failed")
          endif()
          feme_add_probe_test(
            NAME os-routed-warp-compiler-owned-graphics-mesh-admission
            COMMAND "${Python3_EXECUTABLE}"
              "${CMAKE_CURRENT_SOURCE_DIR}/../windows-probe-tests/CheckProbeOutput.py"
              ${mesh_admission_site}
              --required "Graphics pipeline mesh-admission PASS"
              "$<TARGET_FILE:warp-compiler-harness>" --graphics-pipeline
              mesh-admission "${prefix}")
          continue()
        endif()
        if(pipeline_mode IN_LIST graphics_present_modes)
          # Each case waits for DWM to compose its frames into the window.
          feme_add_probe_test(
            NAME os-routed-warp-compiler-${owner}-graphics-${pipeline_mode}
            TIMEOUT 120 REQUIRES interactive-desktop
            COMMAND warp-compiler-harness "--${mode}graphics-pipeline"
              ${pipeline_mode} "${prefix}")
          continue()
        endif()
        feme_add_probe_test(
          NAME os-routed-warp-compiler-${owner}-graphics-${pipeline_mode}
          COMMAND warp-compiler-harness "--${mode}graphics-pipeline"
            ${pipeline_mode} "${prefix}")
      endforeach()
    endforeach()
    set(uav_history_source "${CMAKE_CURRENT_SOURCE_DIR}/UAVAliasHistory.hlsl")
    set(uav_history_fixture "${WARP_COMPILER_OUTPUT_DIR}/uav-alias-history.dxil")
    set(texture_history_fixture "${WARP_COMPILER_OUTPUT_DIR}/texture-uav-history.dxil")
    add_custom_command(OUTPUT "${uav_history_fixture}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -Fo "${uav_history_fixture}" "${uav_history_source}"
      DEPENDS "${uav_history_source}"
      VERBATIM)
    add_custom_command(OUTPUT "${texture_history_fixture}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DTEXTURE=1
        -Fo "${texture_history_fixture}" "${uav_history_source}"
      DEPENDS "${uav_history_source}"
      VERBATIM)
    add_custom_target(warp-uav-alias-history-fixture
      DEPENDS "${uav_history_fixture}" "${texture_history_fixture}")
    add_dependencies(warp-compiler-harness warp-uav-alias-history-fixture)
    foreach(mode IN ITEMS "" ordered- reference- reference-ordered-)
      set(owner "owned-${mode}")
      if(mode MATCHES "^reference")
        set(owner "${mode}")
      endif()
      foreach(producer IN ITEMS direct compute)
        foreach(consumer IN ITEMS direct compute)
          foreach(uav IN ITEMS resource global)
            foreach(ir IN ITEMS dxil dxbc)
              set(input "${texture_history_fixture}")
              set(extra)
              if(ir STREQUAL "dxbc")
                set(input "${uav_history_source}")
                set(extra legacy)
              endif()
              set(gate "os-routed-warp-compiler-${owner}${producer}-to-${consumer}-${uav}-texture-uav-history-${ir}")
              feme_add_probe_test(NAME "${gate}"
                COMMAND warp-compiler-harness "--${mode}texture-uav-history"
                  "${input}" "${producer}" "${consumer}" "${uav}" ${extra})
              string(APPEND FEME_WARP_TEXTURE_UAV_HISTORY_GATES "    \"${gate}\",\n")
            endforeach()
            foreach(alias IN ITEMS named global)
              foreach(ir IN ITEMS dxil dxbc)
                set(input "${uav_history_fixture}")
                set(extra)
                if(ir STREQUAL "dxbc")
                  set(input "${uav_history_source}")
                  set(extra legacy)
                endif()
                set(gate "os-routed-warp-compiler-${owner}${producer}-to-${consumer}-${uav}-uav-${alias}-alias-history-${ir}")
                feme_add_probe_test(NAME "${gate}"
                  COMMAND warp-compiler-harness "--${mode}uav-alias-history"
                    "${input}" "${producer}" "${consumer}" "${uav}" "${alias}" ${extra})
                string(APPEND FEME_WARP_UAV_ALIAS_HISTORY_GATES "    \"${gate}\",\n")
                set(input "${texture_history_fixture}")
                if(ir STREQUAL "dxbc")
                  set(input "${uav_history_source}")
                endif()
                set(gate "os-routed-warp-compiler-${owner}${producer}-to-${consumer}-${uav}-uav-${alias}-texture-alias-history-${ir}")
                feme_add_probe_test(NAME "${gate}"
                  COMMAND warp-compiler-harness "--${mode}texture-uav-alias-history"
                    "${input}" "${producer}" "${consumer}" "${uav}" "${alias}" ${extra})
                string(APPEND FEME_WARP_TEXTURE_ALIAS_HISTORY_GATES "    \"${gate}\",\n")
              endforeach()
            endforeach()
          endforeach()
        endforeach()
      endforeach()
    endforeach()
    foreach(kind IN ITEMS raw-structured typed
        raw-structured-contention typed-contention
        raw-structured-publication typed-publication)
      set(atomic_defines)
      set(native_test native-buffer-atomics.test)
      if(kind STREQUAL "typed")
        set(native_test native-typed-buffer-atomics.test)
      endif()
      set(native_test
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/feme-run/HLSL/${native_test}")
      set(source_dir "${WARP_COMPILER_OUTPUT_DIR}/buffer-atomics-${kind}")
      set(source "${source_dir}/shader.hlsl")
      set(fixture "${source_dir}/shader.dxil")
      if(kind MATCHES "(contention|publication)$")
        set(source
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-buffer-contention.hlsl")
        set(atomic_defines -DTYPED=0)
        if(kind MATCHES "^typed")
          set(atomic_defines -DTYPED=1)
        endif()
        if(kind MATCHES "publication$")
          list(APPEND atomic_defines -DPUBLICATION=1)
        endif()
      else()
        add_custom_command(OUTPUT "${source}"
          COMMAND "${CMAKE_COMMAND}" -E make_directory "${source_dir}"
          COMMAND "${FEME_SPLIT_FILE_EXECUTABLE}" "${native_test}" "${source_dir}"
          DEPENDS "${native_test}"
          BYPRODUCTS "${source_dir}/heap.yaml" "${source_dir}/bindings.yaml"
          VERBATIM)
      endif()
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${source_dir}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
          ${atomic_defines} -Fo "${fixture}" "${source}"
        DEPENDS "${source}"
        VERBATIM)
      add_custom_target(warp-buffer-atomics-${kind}-fixture
        DEPENDS "${fixture}")
      add_dependencies(warp-compiler-harness warp-buffer-atomics-${kind}-fixture)
      foreach(mode IN ITEMS "" ordered- compute- ordered-compute-
          reference- reference-ordered- reference-compute- reference-ordered-compute-)
        set(owner "owned-${mode}")
        if(mode MATCHES "^reference")
          set(owner "${mode}")
        endif()
        foreach(ir IN ITEMS dxil dxbc)
          set(input "${fixture}")
          set(extra)
          if(ir STREQUAL "dxbc")
            set(input "${source}")
            set(extra legacy)
          endif()
          set(gate "os-routed-warp-compiler-${owner}buffer-atomics-${kind}-${ir}")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}buffer-atomics"
              "${input}" "${kind}" ${extra})
          string(APPEND FEME_WARP_BUFFER_ATOMIC_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
    endforeach()
    set(WARP_DXIL_COUNTER_FIXTURES)
    foreach(operation IN ITEMS increment decrement append consume)
      set(counter_define)
      if(operation STREQUAL "increment")
        set(counter_operation IncrementCounter)
      elseif(operation STREQUAL "decrement")
        set(counter_operation DecrementCounter)
      elseif(operation STREQUAL "append")
        set(counter_operation Append)
        set(counter_define -DAPPEND_VIEWS=1)
      else()
        set(counter_operation Consume)
        set(counter_define -DCONSUME_VIEWS=1)
      endif()
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-counter-${operation}-compute.dxil")
      list(APPEND WARP_DXIL_COUNTER_FIXTURES "${fixture}")
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
          -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DSTRUCTURED_VIEWS=1
          -DDESCRIPTOR_ARRAYS=1 -DCOUNTER_VIEWS=1
          -DCOUNTER_OPERATION=${counter_operation}
          ${counter_define}
          -DROOT_REGISTER=u3 -Fo "${fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
        DEPENDS ../../test/Tools/warp-compiler-dxil.hlsl
        VERBATIM)
      feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-counter-${operation}-commands
        COMMAND warp-compiler-harness --dxil-counter-${operation}-commands "${fixture}")
      foreach(variant IN ITEMS owned reference)
        set(runtime_fixture "${WARP_COMPILER_OUTPUT_DIR}/${variant}-unbounded-counter-${operation}.dxil")
        set(runtime_fixture_${variant} "${runtime_fixture}")
        set(selection_define)
        if(variant STREQUAL "reference")
          set(selection_define -DBRANCH_COUNTER_SELECTION=1)
        endif()
        list(APPEND WARP_DXIL_COUNTER_FIXTURES "${runtime_fixture}")
        add_custom_command(OUTPUT "${runtime_fixture}"
          COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
            -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DSTRUCTURED_VIEWS=1
            -DDESCRIPTOR_ARRAYS=1 -DCOUNTER_VIEWS=1 -DFAR_COUNTER_INDEX=299
            -DCOUNTER_OPERATION=${counter_operation} ${counter_define} ${selection_define}
            -DROOT_REGISTER=u3 -Fo "${runtime_fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-dxil.hlsl
          VERBATIM)
      endforeach()
      foreach(mode IN ITEMS dxil ordered reference)
        set(runtime_fixture "${runtime_fixture_owned}")
        if(mode STREQUAL "reference")
          set(owner "reference-dxil")
          set(runtime_fixture "${runtime_fixture_reference}")
        elseif(mode STREQUAL "ordered")
          set(owner "owned-ordered-dxil")
        else()
          set(owner "owned-dxil")
        endif()
        set(gate "os-routed-warp-compiler-${owner}-unbounded-counter-${operation}-commands")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "--${mode}-counter-${operation}-commands" "${runtime_fixture}" unbounded)
        string(APPEND FEME_WARP_UNBOUNDED_COUNTER_GATES "    \"${gate}\",\n")
      endforeach()
    endforeach()
    add_custom_target(warp-dxil-counter-fixtures
      DEPENDS ${WARP_DXIL_COUNTER_FIXTURES})
    add_dependencies(warp-compiler-harness warp-dxil-counter-fixtures)
    set(WARP_DXIL_TYPED_FIXTURES)
    foreach(scalar IN LISTS WARP_TYPED_FORMATS)
      set(normalized_define)
      set(half_define)
      set(packed_define)
      if(scalar MATCHES "(16|8)")
        set(packed_define -DPACKED_VIEWS=1)
        if(scalar MATCHES "^(float|unorm)")
          set(shader_scalar float)
        elseif(scalar MATCHES "^sint")
          set(shader_scalar int)
        else()
          set(shader_scalar uint)
        endif()
        if(scalar MATCHES "x([24])$")
          string(APPEND shader_scalar "${CMAKE_MATCH_1}")
        endif()
        if(scalar MATCHES "^unorm")
          set(normalized_define -DTYPED_UNORM=1)
        elseif(scalar MATCHES "^float16")
          set(half_define -DTYPED_HALF=1)
        endif()
      else()
        string(REPLACE "sint" "int" shader_scalar "${scalar}")
      endif()
      string(REGEX REPLACE "[24]$" "" output_scalar "${shader_scalar}")
      set(vector_define)
      if(scalar MATCHES "[24]$")
        set(vector_define -DTYPED_VECTOR=1)
      endif()
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-typed-${scalar}-compute.dxil")
      list(APPEND WARP_DXIL_TYPED_FIXTURES "${fixture}")
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
          -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DTYPED_VIEWS=1
          -DTYPED_SCALAR=${shader_scalar} -DDESCRIPTOR_ARRAYS=1
          -DTYPED_OUTPUT_SCALAR=${output_scalar}
          ${vector_define}
          ${normalized_define}
          ${half_define}
          ${packed_define}
          -DROOT_REGISTER=u3 -Fo "${fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
        DEPENDS ../../test/Tools/warp-compiler-dxil.hlsl
        VERBATIM)
      feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-typed-${scalar}-commands
        COMMAND warp-compiler-harness --dxil-typed-${scalar}-commands "${fixture}")
      feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-mapped-typed-${scalar}-commands
        COMMAND warp-compiler-harness --mapped-dxil-typed-${scalar}-commands "${fixture}")
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-typed-uav-${scalar}-compute.dxil")
      list(APPEND WARP_DXIL_TYPED_FIXTURES "${fixture}")
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
          -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DTYPED_VIEWS=1
          -DTYPED_SCALAR=${shader_scalar} -DDESCRIPTOR_ARRAYS=1
          -DTYPED_OUTPUT_SCALAR=${shader_scalar} -DTYPED_UAV_VIEWS=1
          -DROOT_REGISTER=u3 -Fo "${fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
        DEPENDS ../../test/Tools/warp-compiler-dxil.hlsl
        VERBATIM)
      feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-typed-uav-${scalar}-commands
        COMMAND warp-compiler-harness --dxil-typed-uav-${scalar}-commands "${fixture}")
    endforeach()
    set(WARP_DXIL_FIXTURE "${WARP_COMPILER_OUTPUT_DIR}/owned-compute.dxil")
    set(WARP_DXIL_BUFFER_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-buffer-compute.dxil")
    set(WARP_DXIL_CBV_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-cbv-compute.dxil")
    set(WARP_DXIL_CONSTANT_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-constant-compute.dxil")
    set(WARP_DXIL_INDIRECT_CONSTANT_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-indirect-constant-compute.dxil")
    set(WARP_DXIL_ROOT_PROMISE_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-root-promises.dxil")
    add_custom_command(OUTPUT "${WARP_DXIL_ROOT_PROMISE_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -Fo "${WARP_DXIL_ROOT_PROMISE_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/RootSignaturePromises.hlsl"
      DEPENDS RootSignaturePromises.hlsl
      VERBATIM)
    add_custom_target(warp-root-promise-fixture
      DEPENDS "${WARP_DXIL_ROOT_PROMISE_FIXTURE}")
    add_dependencies(warp-compiler-harness warp-root-promise-fixture)
    set(WARP_DXIL_TABLE_ALIAS_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-table-alias-promises.dxil")
    add_custom_command(OUTPUT "${WARP_DXIL_TABLE_ALIAS_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DTABLE_ALIAS=1
        -Fo "${WARP_DXIL_TABLE_ALIAS_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/RootSignaturePromises.hlsl"
      DEPENDS RootSignaturePromises.hlsl
      VERBATIM)
    add_custom_target(warp-table-alias-fixture
      DEPENDS "${WARP_DXIL_TABLE_ALIAS_FIXTURE}")
    add_dependencies(warp-compiler-harness warp-table-alias-fixture)
    set(WARP_DXIL_RUNTIME_PROMISE_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-runtime-promises.dxil")
    add_custom_command(OUTPUT "${WARP_DXIL_RUNTIME_PROMISE_FIXTURE}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DRUNTIME_ARRAYS=1
        -Fo "${WARP_DXIL_RUNTIME_PROMISE_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/RootSignaturePromises.hlsl"
      DEPENDS RootSignaturePromises.hlsl
      VERBATIM)
    add_custom_target(warp-runtime-promise-fixture
      DEPENDS "${WARP_DXIL_RUNTIME_PROMISE_FIXTURE}")
    add_dependencies(warp-compiler-harness warp-runtime-promise-fixture)
    foreach(view_kind IN ITEMS typed structured image image1d image3d comparison
                               address-sampling filtered-comparison
                               finite-filtered-comparison finite-image finite-image1d
                               finite-image3d finite-address-sampling finite-comparison
                               array1d-srv array2d-srv array1d-uav array2d-uav
                               finite-array1d-uav finite-array2d-uav
                               finite-array1d-srv finite-array2d-srv
                               cube-srv cube-array-srv
                               finite-cube-srv finite-cube-array-srv
                               image1d-srv image3d-srv
                               finite-image1d-srv finite-image3d-srv
                               finite-typed finite-structured)
      set(runtime_fixture
        "${WARP_COMPILER_OUTPUT_DIR}/owned-${view_kind}-runtime-promises.dxil")
      set(WARP_DXIL_RUNTIME_${view_kind}_PROMISE_FIXTURE "${runtime_fixture}")
      string(TOUPPER "${view_kind}" view_define)
      if(view_kind STREQUAL "comparison")
        set(view_defines -DCOMPARISON_SAMPLERS=1)
      elseif(view_kind STREQUAL "address-sampling")
        set(view_defines -DADDRESS_SAMPLERS=1)
      elseif(view_kind STREQUAL "filtered-comparison")
        set(view_defines -DCOMPARISON_SAMPLERS=1 -DFILTERED_COMPARISON=1)
      elseif(view_kind STREQUAL "finite-filtered-comparison")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DCOMPARISON_SAMPLERS=1
                         -DFILTERED_COMPARISON=1)
      elseif(view_kind STREQUAL "finite-image")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1)
      elseif(view_kind STREQUAL "finite-image1d")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DIMAGE1D_BUFFERS=1)
      elseif(view_kind STREQUAL "finite-image3d")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DIMAGE3D_BUFFERS=1)
      elseif(view_kind STREQUAL "finite-address-sampling")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DADDRESS_SAMPLERS=1)
      elseif(view_kind STREQUAL "finite-comparison")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DCOMPARISON_SAMPLERS=1)
      elseif(view_kind STREQUAL "array1d-srv")
        set(view_defines -DARRAY1D_SRV=1)
      elseif(view_kind STREQUAL "array2d-srv")
        set(view_defines -DARRAY2D_SRV=1)
      elseif(view_kind STREQUAL "array1d-uav")
        set(view_defines -DARRAY1D_UAV=1)
      elseif(view_kind STREQUAL "array2d-uav")
        set(view_defines -DARRAY2D_UAV=1)
      elseif(view_kind STREQUAL "finite-array1d-uav")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DARRAY1D_UAV=1)
      elseif(view_kind STREQUAL "finite-array2d-uav")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DARRAY2D_UAV=1)
      elseif(view_kind STREQUAL "finite-array1d-srv")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DARRAY1D_SRV=1)
      elseif(view_kind STREQUAL "finite-array2d-srv")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DARRAY2D_SRV=1)
      elseif(view_kind STREQUAL "cube-srv")
        set(view_defines -DCUBE_SRV=1)
      elseif(view_kind STREQUAL "cube-array-srv")
        set(view_defines -DCUBE_ARRAY_SRV=1)
      elseif(view_kind STREQUAL "finite-cube-srv")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DCUBE_SRV=1)
      elseif(view_kind STREQUAL "finite-cube-array-srv")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DCUBE_ARRAY_SRV=1)
      elseif(view_kind STREQUAL "image1d-srv")
        set(view_defines -DIMAGE1D_SRV=1)
      elseif(view_kind STREQUAL "image3d-srv")
        set(view_defines -DIMAGE3D_SRV=1)
      elseif(view_kind STREQUAL "finite-image1d-srv")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DIMAGE1D_SRV=1)
      elseif(view_kind STREQUAL "finite-image3d-srv")
        set(view_defines -DFINITE_IMAGE_BUFFERS=1 -DIMAGE3D_SRV=1)
      elseif(view_kind STREQUAL "finite-typed")
        set(view_defines -DFINITE_BUFFER_TABLES=1 -DTYPED_BUFFERS=1)
      elseif(view_kind STREQUAL "finite-structured")
        set(view_defines -DFINITE_BUFFER_TABLES=1 -DSTRUCTURED_BUFFERS=1)
      else()
        set(view_defines "-D${view_define}_BUFFERS=1")
      endif()
      add_custom_command(OUTPUT "${runtime_fixture}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DRUNTIME_ARRAYS=1
          ${view_defines} -Fo "${runtime_fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/RootSignaturePromises.hlsl"
        DEPENDS RootSignaturePromises.hlsl
        VERBATIM)
      add_custom_target(warp-${view_kind}-runtime-promise-fixture
        DEPENDS "${runtime_fixture}")
      add_dependencies(warp-compiler-harness
        warp-${view_kind}-runtime-promise-fixture)
      if(view_kind MATCHES "^(finite-)?cube(-array)?-srv$")
        set(reference_fixture
          "${WARP_COMPILER_OUTPUT_DIR}/reference-${view_kind}-runtime-promises.dxil")
        set(WARP_DXIL_RUNTIME_${view_kind}_REFERENCE_PROMISE_FIXTURE "${reference_fixture}")
        add_custom_command(OUTPUT "${reference_fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DRUNTIME_ARRAYS=1
            ${view_defines} -DBRANCH_CUBE_DIMENSIONS=1 -Fo "${reference_fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/RootSignaturePromises.hlsl"
          DEPENDS RootSignaturePromises.hlsl
          VERBATIM)
        add_custom_target(warp-${view_kind}-reference-promise-fixture
          DEPENDS "${reference_fixture}")
        add_dependencies(warp-compiler-harness
          warp-${view_kind}-reference-promise-fixture)
      endif()
    endforeach()
    foreach(binding IN ITEMS root table table-alias finite-image finite-image1d
                             finite-image3d finite-address-sampling finite-comparison
                             finite-filtered-comparison
                             finite-array1d-uav finite-array2d-uav
                             finite-array1d-srv finite-array2d-srv
                             finite-cube-srv finite-cube-array-srv
                             finite-image1d-srv finite-image3d-srv
                             finite-typed finite-structured
                             unbounded unbounded-finite-table unbounded-typed
                             unbounded-structured unbounded-image unbounded-image1d unbounded-image3d
                             unbounded-comparison unbounded-address-sampling
                             unbounded-filtered-comparison
                             unbounded-array1d-srv unbounded-array2d-srv
                             unbounded-cube-srv unbounded-cube-array-srv
                             unbounded-image1d-srv unbounded-image3d-srv
                             unbounded-array1d-uav unbounded-array2d-uav)
      set(policies legacy default volatile static-execute static)
      set(promise_fixture "${WARP_DXIL_ROOT_PROMISE_FIXTURE}")
      if(binding STREQUAL "table")
        list(APPEND policies descriptors-volatile all-volatile
          volatile-static-execute bounds bounds-volatile bounds-static-execute
          bounds-static)
      elseif(binding STREQUAL "table-alias")
        set(policies legacy all-volatile)
        set(promise_fixture "${WARP_DXIL_TABLE_ALIAS_FIXTURE}")
      elseif(binding MATCHES "^finite-")
        set(policies static-execute static)
        set(promise_fixture "${WARP_DXIL_RUNTIME_${binding}_PROMISE_FIXTURE}")
      elseif(binding MATCHES "^unbounded")
        set(policies legacy all-volatile)
        set(promise_fixture "${WARP_DXIL_RUNTIME_PROMISE_FIXTURE}")
        if(NOT binding STREQUAL "unbounded" AND
           NOT binding STREQUAL "unbounded-finite-table")
          string(REPLACE "unbounded-" "" view_kind "${binding}")
          set(promise_fixture "${WARP_DXIL_RUNTIME_${view_kind}_PROMISE_FIXTURE}")
        endif()
      endif()
      foreach(policy IN LISTS policies)
        foreach(mode IN ITEMS "" "ordered-" "reference-" "reference-ordered-")
          set(gate_mode "owned-${mode}")
          if(mode MATCHES "^reference")
            set(gate_mode "${mode}")
          endif()
          set(gate "os-routed-warp-compiler-${gate_mode}${binding}-promises-${policy}")
          set(gate_fixture "${promise_fixture}")
          if(mode MATCHES "^reference" AND binding MATCHES "cube(-array)?-srv$")
            string(REGEX REPLACE "^unbounded-" "" reference_kind "${binding}")
            set(gate_fixture "${WARP_DXIL_RUNTIME_${reference_kind}_REFERENCE_PROMISE_FIXTURE}")
          endif()
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}root-promises"
              "${gate_fixture}" "${binding}" "${policy}")
          string(APPEND FEME_WARP_ROOT_PROMISE_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
      if(binding MATCHES "^unbounded" AND
         NOT binding STREQUAL "unbounded-finite-table")
        foreach(failure IN ITEMS invalid-access invalid-access-held-queue)
          foreach(mode IN ITEMS "" "ordered-")
            set(gate "os-routed-warp-compiler-owned-${mode}${binding}-promises-${failure}")
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "--${mode}root-promises"
                "${promise_fixture}" "${binding}" "${failure}")
            string(APPEND FEME_WARP_ROOT_PROMISE_GATES "    \"${gate}\",\n")
          endforeach()
        endforeach()
      endif()
    endforeach()
    add_custom_command(OUTPUT "${WARP_DXIL_INDIRECT_CONSTANT_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -Fo "${WARP_DXIL_INDIRECT_CONSTANT_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-indirect-constants.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-indirect-constants.hlsl
      VERBATIM)
    add_custom_target(warp-indirect-constant-fixture
      DEPENDS "${WARP_DXIL_INDIRECT_CONSTANT_FIXTURE}")
    add_dependencies(warp-compiler-harness warp-indirect-constant-fixture)
    foreach(mode IN ITEMS "" "ordered-" "reference-" "reference-ordered-")
      set(gate_mode "owned-${mode}")
      if(mode MATCHES "^reference")
        set(gate_mode "${mode}")
      endif()
      set(gate "os-routed-warp-compiler-${gate_mode}indirect-constants")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "--${mode}indirect-constants"
          "${WARP_DXIL_INDIRECT_CONSTANT_FIXTURE}")
      string(APPEND FEME_WARP_INDIRECT_CONSTANT_GATES "    \"${gate}\",\n")
    endforeach()
    set(FEME_WARP_INDIRECT_ROOT_GATES "")
    foreach(root_kind IN ITEMS cbv srv uav)
      set(root_fixture "${WARP_DXIL_INDIRECT_CONSTANT_FIXTURE}")
      if(NOT root_kind STREQUAL "cbv")
        set(root_fixture
          "${WARP_COMPILER_OUTPUT_DIR}/owned-indirect-root-${root_kind}-compute.dxil")
        string(TOUPPER "${root_kind}" root_define)
        add_custom_command(OUTPUT "${root_fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
            "-DINDIRECT_ROOT_${root_define}=1" -Fo "${root_fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-indirect-constants.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-indirect-constants.hlsl
          VERBATIM)
        add_custom_target(warp-indirect-root-${root_kind}-fixture
          DEPENDS "${root_fixture}")
        add_dependencies(warp-compiler-harness
          warp-indirect-root-${root_kind}-fixture)
      endif()
      foreach(mode IN ITEMS "" "ordered-" "reference-" "reference-ordered-")
        set(gate_mode "owned-${mode}")
        if(mode MATCHES "^reference")
          set(gate_mode "${mode}")
        endif()
        set(gate "os-routed-warp-compiler-${gate_mode}indirect-root-${root_kind}")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "--${mode}indirect-root-${root_kind}"
            "${root_fixture}")
        string(APPEND FEME_WARP_INDIRECT_ROOT_GATES "    \"${gate}\",\n")
      endforeach()
    endforeach()
    set(FEME_WARP_STRUCTURED_ROOT_GATES "")
    foreach(root_kind IN ITEMS srv uav)
      string(TOUPPER "${root_kind}" root_define)
      foreach(stride IN ITEMS 20 32 2048)
        set(root_fixture
          "${WARP_COMPILER_OUTPUT_DIR}/owned-structured-root-${root_kind}-${stride}-compute.dxil")
        add_custom_command(OUTPUT "${root_fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
            "-DINDIRECT_ROOT_${root_define}=1" "-DSTRUCTURED_STRIDE=${stride}"
            -Fo "${root_fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-indirect-constants.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-indirect-constants.hlsl
          VERBATIM)
        add_custom_target(warp-structured-root-${root_kind}-${stride}-fixture
          DEPENDS "${root_fixture}")
        add_dependencies(warp-compiler-harness
          warp-structured-root-${root_kind}-${stride}-fixture)
        foreach(mode IN ITEMS "" "ordered-" "reference-" "reference-ordered-")
          set(gate_mode "owned-${mode}")
          if(mode MATCHES "^reference")
            set(gate_mode "${mode}")
          endif()
          set(gate "os-routed-warp-compiler-${gate_mode}indirect-structured-root-${root_kind}-${stride}")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness
              "--${mode}indirect-structured-root-${root_kind}"
              "${root_fixture}" "${stride}")
          string(APPEND FEME_WARP_STRUCTURED_ROOT_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
    endforeach()
    set(WARP_DXIL_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-view-compute.dxil")
    set(WARP_DXIL_STRUCTURED_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-structured-view-compute.dxil")
    set(WARP_DXIL_ARRAY_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-array-compute.dxil")
    set(WARP_DXIL_STRUCTURED_ARRAY_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-structured-array-compute.dxil")
    set(WARP_DXIL_TEXTURE_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-texture-view-compute.dxil")
    set(WARP_DXIL_FULL_TEXTURE_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-full-texture-view-compute.dxil")
    add_custom_command(OUTPUT "${WARP_DXIL_FULL_TEXTURE_VIEW_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DIMAGE_COUNT=128 -DIMAGE_BASE=126
        -Fo "${WARP_DXIL_FULL_TEXTURE_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-texture-views.hlsl
      VERBATIM)
    foreach(format IN ITEMS uint sint)
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${format}-texture-atomics.dxil")
      set(defines -DNATIVE=1)
      if(format STREQUAL "sint")
        list(APPEND defines -DSIGNED=1)
      endif()
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
          -Fo "${fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-image-atomics.hlsl"
        DEPENDS ../../test/Tools/warp-compiler-image-atomics.hlsl
        VERBATIM)
      list(APPEND WARP_DXIL_IMAGE_ATOMIC_FIXTURES "${fixture}")
      foreach(shape IN ITEMS 1d 1d-array 2d-array 3d)
        set(shape_defines ${defines})
        if(shape MATCHES "^1d")
          list(APPEND shape_defines -DONE_DIMENSION=1)
        endif()
        if(shape MATCHES "array$")
          list(APPEND shape_defines -DARRAY_IMAGE=1)
        elseif(shape STREQUAL "3d")
          list(APPEND shape_defines -DVOLUME=1)
        endif()
        set(shape_fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${format}-${shape}-texture-atomics.dxil")
        add_custom_command(OUTPUT "${shape_fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${shape_defines}
            -Fo "${shape_fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-image-atomics.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-image-atomics.hlsl
          VERBATIM)
        list(APPEND WARP_DXIL_IMAGE_ATOMIC_FIXTURES "${shape_fixture}")
        foreach(mode IN ITEMS "" "ordered-" "reference-" "reference-ordered-")
          set(gate_mode "owned-${mode}")
          if(mode MATCHES "^reference")
            set(gate_mode "${mode}")
          endif()
          set(gate "os-routed-warp-compiler-${gate_mode}${format}-${shape}-texture-atomics")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}texture-atomics"
              "${shape_fixture}" "${format}" "${shape}")
          string(APPEND FEME_WARP_IMAGE_ATOMIC_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
      foreach(mode IN ITEMS "" "ordered-" "reference-" "reference-ordered-")
        set(gate_mode "owned-${mode}")
        if(mode MATCHES "^reference")
          set(gate_mode "${mode}")
        endif()
        feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}${format}-texture-atomics
          COMMAND warp-compiler-harness "--${mode}texture-atomics" "${fixture}" "${format}")
      endforeach()
    endforeach()
    set(WARP_DXIL_TEXTURE_UAV_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-texture-uav-view-compute.dxil")
    set(WARP_DXIL_SIGNED_TEXTURE_UAV_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-signed-texture-uav-view-compute.dxil")
    set(WARP_DXIL_FLOAT_TEXTURE_UAV_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-float-texture-uav-view-compute.dxil")
    add_custom_command(OUTPUT "${WARP_DXIL_FLOAT_TEXTURE_UAV_VIEW_FIXTURE}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DFLOATING_IMAGE=1
        -Fo "${WARP_DXIL_FLOAT_TEXTURE_UAV_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-uav-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-texture-uav-views.hlsl
      VERBATIM)
    add_custom_command(OUTPUT "${WARP_DXIL_SIGNED_TEXTURE_UAV_VIEW_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DSIGNED_INTEGER=1
        -Fo "${WARP_DXIL_SIGNED_TEXTURE_UAV_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-uav-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-texture-uav-views.hlsl
      VERBATIM)
    set(WARP_DXIL_TEXTURE_UAV_VOLUME_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-volume-texture-uav-view-compute.dxil")
    add_custom_command(OUTPUT "${WARP_DXIL_TEXTURE_UAV_VOLUME_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DVOLUME=1
        -Fo "${WARP_DXIL_TEXTURE_UAV_VOLUME_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-uav-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-texture-uav-views.hlsl
      VERBATIM)
    add_custom_command(OUTPUT "${WARP_DXIL_TEXTURE_UAV_VIEW_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -Fo "${WARP_DXIL_TEXTURE_UAV_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-uav-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-texture-uav-views.hlsl
      VERBATIM)
    set(WARP_DXIL_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-sampler-view-compute.dxil")
    set(WARP_DXIL_STATIC_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-static-sampler-view-compute.dxil")
    set(WARP_DXIL_SRGB_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-srgb-sampler-view-compute.dxil")
    set(WARP_DXIL_MIRROR_SRGB_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-mirror-srgb-sampler-view-compute.dxil")
    set(WARP_DXIL_STATIC_MIRROR_SRGB_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-static-mirror-srgb-sampler-view-compute.dxil")
    set(WARP_DXIL_MIRROR_FLOAT_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-mirror-float-sampler-view-compute.dxil")
    set(WARP_DXIL_STATIC_MIRROR_FLOAT_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-static-mirror-float-sampler-view-compute.dxil")
    set(WARP_DXIL_STATIC_SRGB_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-static-srgb-sampler-view-compute.dxil")
    set(WARP_DXIL_FLOAT_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-float-sampler-view-compute.dxil")
    set(WARP_DXIL_STATIC_FLOAT_SAMPLER_VIEW_FIXTURE
      "${WARP_COMPILER_OUTPUT_DIR}/owned-static-float-sampler-view-compute.dxil")
    foreach(sampling IN ITEMS srgb static-srgb float static-float mirror-srgb
        static-mirror-srgb mirror-float static-mirror-float)
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${sampling}-sampler-view-compute.dxil")
      if(sampling MATCHES "srgb$")
        set(defines -DSRGB=1)
      else()
        set(defines -DFLOAT_SAMPLES=1)
      endif()
      if(sampling MATCHES "^static-")
        list(APPEND defines -DSTATIC_SAMPLERS=1)
      endif()
      if(sampling MATCHES "mirror-")
        list(APPEND defines -DMIRROR_SAMPLERS=1)
      endif()
      if(sampling MATCHES "mirror-srgb$")
        list(APPEND defines -DMIRROR_ROWS=1)
      endif()
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
          -Fo "${fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
        DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
        VERBATIM)
    endforeach()
    foreach(shape IN ITEMS 1d 1d-array 2d 2d-array 3d cube cube-array)
      set(shape_defines -DFLOAT_SAMPLES=1)
      if(shape MATCHES "1d")
        list(APPEND shape_defines -DONE_DIMENSION=1)
      endif()
      if(shape MATCHES "cube")
        list(APPEND shape_defines -DCUBE=1)
        if(shape STREQUAL "cube-array")
          list(APPEND shape_defines -DCUBE_ARRAY=1)
        endif()
      elseif(shape STREQUAL "3d")
        list(APPEND shape_defines -DVOLUME=1)
      elseif(NOT shape MATCHES "array")
        list(APPEND shape_defines -DSCALAR_VIEW=1)
      endif()
      foreach(sampling IN ITEMS float static-float mirror-float static-mirror-float)
        if(shape STREQUAL "2d-array" AND NOT sampling MATCHES "mirror-")
          continue()
        endif()
        if(shape MATCHES "^cube" AND sampling MATCHES "mirror-")
          continue()
        endif()
        set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${sampling}-sampler-view-compute.dxil")
        set(defines ${shape_defines})
        if(sampling MATCHES "^static-")
          list(APPEND defines -DSTATIC_SAMPLERS=1)
        endif()
        if(sampling MATCHES "mirror-")
          list(APPEND defines -DMIRROR_SAMPLERS=1)
          if(shape STREQUAL "2d-array")
            list(APPEND defines -DMIRROR_ROWS=1)
          endif()
        endif()
        add_custom_command(OUTPUT "${fixture}"
          COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
            -Fo "${fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
          VERBATIM)
        list(APPEND WARP_DXIL_DIMENSION_SAMPLER_FIXTURES "${fixture}")
      endforeach()
    endforeach()
    foreach(shape IN ITEMS 2d 2d-array)
      foreach(sampling IN ITEMS anisotropic static-anisotropic)
        set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${sampling}-sampler-view-compute.dxil")
        set(defines -DFLOAT_SAMPLES=1 -DANISOTROPIC_SAMPLERS=1)
        if(shape STREQUAL "2d")
          list(APPEND defines -DSCALAR_VIEW=1)
        endif()
        if(sampling MATCHES "^static-")
          list(APPEND defines -DSTATIC_SAMPLERS=1)
        endif()
        add_custom_command(OUTPUT "${fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
            -Fo "${fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
          VERBATIM)
        list(APPEND WARP_DXIL_DIMENSION_SAMPLER_FIXTURES "${fixture}")
      endforeach()
    endforeach()
    foreach(mode IN ITEMS comparison static-comparison)
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${mode}-sampler-view-compute.dxil")
      set(defines -DCOMPARISON=1)
      if(mode STREQUAL "static-comparison")
        list(APPEND defines -DSTATIC_SAMPLERS=1)
      endif()
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
          -Fo "${fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
        DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
        VERBATIM)
      list(APPEND WARP_DXIL_COMPARISON_SAMPLER_FIXTURES "${fixture}")
    endforeach()
    add_custom_command(OUTPUT "${WARP_DXIL_STATIC_SAMPLER_VIEW_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main -DSTATIC_SAMPLERS=1
        -Fo "${WARP_DXIL_STATIC_SAMPLER_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
      VERBATIM)
    add_custom_command(OUTPUT "${WARP_DXIL_SAMPLER_VIEW_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -Fo "${WARP_DXIL_SAMPLER_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
      VERBATIM)
    add_custom_command(OUTPUT "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -Fo "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-views.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-texture-views.hlsl
      VERBATIM)
    foreach(shape IN ITEMS 1d 1d-array 2d 2d-array 3d)
      foreach(numeric IN ITEMS float uint sint)
        set(defines -DLOAD_BOUNDS=1)
        if(shape MATCHES "^1d")
          list(APPEND defines -DONE_DIMENSION=1)
        endif()
        if(shape STREQUAL "3d")
          list(APPEND defines -DVOLUME=1)
        endif()
        if(numeric STREQUAL "float")
          list(APPEND defines -DFLOATING_IMAGE=1)
        elseif(numeric STREQUAL "sint")
          list(APPEND defines -DSIGNED_INTEGER=1)
        endif()
        if(shape STREQUAL "1d" OR shape STREQUAL "2d")
          list(APPEND defines -DSCALAR_VIEW=1)
        endif()
        set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${numeric}-texture-view-compute.dxil")
        list(APPEND WARP_DXIL_DIMENSION_FIXTURES "${fixture}")
        add_custom_command(OUTPUT "${fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
            -Fo "${fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-views.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-texture-views.hlsl
          VERBATIM)
      endforeach()
    endforeach()
    foreach(shape IN ITEMS 1d 1d-array 2d 3d)
      set(shape_defines)
      if(shape MATCHES "1d")
        list(APPEND shape_defines -DONE_DIMENSION=1)
      endif()
      if(shape STREQUAL "3d")
        list(APPEND shape_defines -DVOLUME=1)
      elseif(NOT shape MATCHES "array")
        list(APPEND shape_defines -DSCALAR_VIEW=1)
      endif()
      foreach(view IN ITEMS "" "uav-")
        if(shape STREQUAL "3d" AND view)
          continue()
        endif()
        set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-texture-${view}view-compute.dxil")
        set(WARP_DXIL_DIMENSION_${shape}_${view}_FIXTURE "${fixture}")
        list(APPEND WARP_DXIL_DIMENSION_FIXTURES "${fixture}")
        add_custom_command(OUTPUT "${fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${shape_defines}
            -Fo "${fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-${view}views.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-texture-${view}views.hlsl
          VERBATIM)
      endforeach()
      foreach(numeric IN ITEMS uint sint float)
        set(defines ${shape_defines})
        if(numeric STREQUAL "sint")
          list(APPEND defines -DSIGNED_INTEGER=1)
        elseif(numeric STREQUAL "float")
          list(APPEND defines -DFLOATING_IMAGE=1)
        endif()
        set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${numeric}-texture-uav-view-compute.dxil")
        add_custom_command(OUTPUT "${fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
            -Fo "${fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-texture-uav-views.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-texture-uav-views.hlsl
          VERBATIM)
        list(APPEND WARP_DXIL_MAPPED_DIMENSION_UAV_FIXTURES "${fixture}")
      endforeach()
    endforeach()
    foreach(shape IN ITEMS cube cube-array)
      set(shape_defines -DCUBE=1)
      if(shape STREQUAL "cube-array")
        list(APPEND shape_defines -DCUBE_ARRAY=1)
      endif()
      set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-sampler-view-compute.dxil")
      set(WARP_DXIL_DIMENSION_${shape}_FIXTURE "${fixture}")
      list(APPEND WARP_DXIL_DIMENSION_FIXTURES "${fixture}")
      add_custom_command(OUTPUT "${fixture}"
        COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${shape_defines}
          -Fo "${fixture}"
          "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
        DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
        VERBATIM)
      foreach(sampling IN ITEMS "" "static-")
        set(defines ${shape_defines} -DFLOAT_SAMPLES=1 -DCUBE_SEAMS=1)
        if(sampling)
          list(APPEND defines -DSTATIC_SAMPLERS=1)
        endif()
        set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${sampling}seam-float-sampler-view-compute.dxil")
        list(APPEND WARP_DXIL_DIMENSION_FIXTURES "${fixture}")
        add_custom_command(OUTPUT "${fixture}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
            -Fo "${fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
          VERBATIM)
      endforeach()
    endforeach()
    foreach(shape IN ITEMS 2d 2d-array)
      foreach(sampling IN ITEMS "" "static-")
        set(defines -DFLOAT_SAMPLES=1 -DMIP_LOD=1)
        if(shape STREQUAL "2d")
          list(APPEND defines -DSCALAR_VIEW=1)
        endif()
        if(sampling)
          list(APPEND defines -DSTATIC_SAMPLERS=1)
        endif()
        set(fixture "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${sampling}mip-sampler-view-compute.dxil")
        list(APPEND WARP_DXIL_DIMENSION_FIXTURES "${fixture}")
        add_custom_command(OUTPUT "${fixture}"
          COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
          COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main ${defines}
            -Fo "${fixture}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-sampler-views.hlsl"
          DEPENDS ../../test/Tools/warp-compiler-sampler-views.hlsl
          VERBATIM)
      endforeach()
    endforeach()
    foreach(mode IN ITEMS "" "ordered-" "reference-" "reference-ordered-")
      set(gate_mode "${mode}")
      if(NOT mode MATCHES "^reference")
        set(gate_mode "owned-${mode}")
      endif()
      foreach(shape IN ITEMS 2d 2d-array)
        foreach(sampling IN ITEMS "" "static-")
          foreach(clamp IN ITEMS "" "clamped-")
            foreach(pattern IN ITEMS uniform mixed swapped mixed-swapped)
              foreach(storage IN ITEMS typed typeless)
                set(storage_args "")
                if(storage STREQUAL "typeless")
                  set(storage_args typeless)
                endif()
                set(gate "os-routed-warp-compiler-${gate_mode}${storage}-${shape}-${sampling}${clamp}mip-${pattern}-sampler-views")
                feme_add_probe_test(NAME "${gate}"
                  COMMAND warp-compiler-harness "--${mode}${sampling}${clamp}mip-${pattern}-narrow-sampler-views"
                    "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${sampling}mip-sampler-view-compute.dxil"
                    float32x4 "${shape}" ${storage_args})
                string(APPEND FEME_WARP_FLOAT_SAMPLER_GATES "    \"${gate}\",\n")
              endforeach()
            endforeach()
          endforeach()
        endforeach()
      endforeach()
      foreach(shape IN ITEMS cube cube-array)
        set(gate "os-routed-warp-compiler-${gate_mode}${shape}-texture-views")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "--${mode}${shape}-texture-views"
            "${WARP_DXIL_DIMENSION_${shape}_FIXTURE}")
        string(APPEND FEME_WARP_DIMENSION_IMAGE_GATES "    \"${gate}\",\n")
        foreach(sampling IN ITEMS "" "static-")
          foreach(format IN ITEMS float32x4 float32 float32x2
              float16 float16x2 float16x4 unorm8 unorm8x2 unorm8x4
              unorm16 unorm16x2 srgb
              bc1 bc1-srgb bc2 bc2-srgb bc3 bc3-srgb
              bc4 bc4-snorm bc5 bc5-snorm bc6 bc6-sfloat bc7 bc7-srgb)
            foreach(storage IN ITEMS typed typeless)
              set(storage_args "")
              if(storage STREQUAL "typeless")
                set(storage_args typeless)
              endif()
              set(gate "os-routed-warp-compiler-${gate_mode}${storage}-${shape}-${sampling}seam-${format}-sampler-views")
              feme_add_probe_test(NAME "${gate}"
                COMMAND warp-compiler-harness "--${mode}${sampling}seam-narrow-sampler-views"
                  "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${sampling}seam-float-sampler-view-compute.dxil"
                  "${format}" "${shape}" ${storage_args})
              string(APPEND FEME_WARP_DIMENSION_IMAGE_GATES "    \"${gate}\",\n")
            endforeach()
          endforeach()
        endforeach()
      endforeach()
      foreach(shape IN ITEMS 1d 1d-array single-layer-1d-array 2d 3d)
        string(REPLACE "single-layer-" "" fixture_shape "${shape}")
        foreach(view IN ITEMS "" "uav-")
          if(shape STREQUAL "3d" AND view)
            continue()
          endif()
          set(gate "os-routed-warp-compiler-${gate_mode}${shape}-texture-${view}views")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}${shape}-texture-${view}views"
              "${WARP_DXIL_DIMENSION_${fixture_shape}_${view}_FIXTURE}")
          string(APPEND FEME_WARP_DIMENSION_IMAGE_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
      set(gate "os-routed-warp-compiler-${gate_mode}single-layer-2d-array-texture-uav-views")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "--${mode}single-layer-2d-array-texture-uav-views"
          "${WARP_DXIL_TEXTURE_UAV_VIEW_FIXTURE}")
      string(APPEND FEME_WARP_DIMENSION_IMAGE_GATES "    \"${gate}\",\n")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}texture-views
        COMMAND warp-compiler-harness "--${mode}texture-views"
          "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}wide-texture-views
        COMMAND warp-compiler-harness "--${mode}wide-texture-views"
          "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}full-wide-texture-views
        COMMAND warp-compiler-harness "--${mode}full-wide-texture-views"
          "${WARP_DXIL_FULL_TEXTURE_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}split-texture-views
        COMMAND warp-compiler-harness "--${mode}split-texture-views"
          "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}cross-list-split-texture-views
        COMMAND warp-compiler-harness "--${mode}cross-list-split-texture-views"
          "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}batch-split-texture-views
        COMMAND warp-compiler-harness "--${mode}batch-split-texture-views"
          "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}compute-batch-split-texture-views
        COMMAND warp-compiler-harness "--${mode}batch-split-texture-views"
          "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}" compute)
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}texture-uav-views
        COMMAND warp-compiler-harness "--${mode}texture-uav-views"
          "${WARP_DXIL_TEXTURE_UAV_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}volume-texture-uav-views
        COMMAND warp-compiler-harness "--${mode}volume-texture-uav-views"
          "${WARP_DXIL_TEXTURE_UAV_VOLUME_FIXTURE}")
      foreach(format IN LISTS WARP_TYPED_IMAGE_FORMATS)
        set(fixture "${WARP_DXIL_TEXTURE_UAV_VIEW_FIXTURE}")
        if(format MATCHES "^sint")
          set(fixture "${WARP_DXIL_SIGNED_TEXTURE_UAV_VIEW_FIXTURE}")
        elseif(format MATCHES "^(float|unorm)")
          set(fixture "${WARP_DXIL_FLOAT_TEXTURE_UAV_VIEW_FIXTURE}")
        endif()
        if(NOT format STREQUAL "uint32x4")
          set(gate "os-routed-warp-compiler-${gate_mode}narrow-${format}-texture-uav-views")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}narrow-texture-uav-views"
              "${fixture}" "${format}")
          string(APPEND FEME_WARP_NARROW_IMAGE_GATES "    \"${gate}\",\n")
        endif()
        set(gate "os-routed-warp-compiler-${gate_mode}typeless-${format}-texture-uav-views")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "--${mode}narrow-texture-uav-views"
            "${fixture}" "${format}" "typeless")
        string(APPEND FEME_WARP_TYPELESS_UAV_GATES "    \"${gate}\",\n")
        set(numeric uint)
        if(format MATCHES "^sint")
          set(numeric sint)
        elseif(format MATCHES "^(float|unorm)")
          set(numeric float)
        endif()
        foreach(shape IN ITEMS 1d 1d-array 2d 3d)
          foreach(storage IN ITEMS typed typeless)
            set(storage_args "")
            if(storage STREQUAL "typeless")
              set(storage_args typeless)
            endif()
            set(gate "os-routed-warp-compiler-${gate_mode}${storage}-${shape}-${format}-texture-uav-views")
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "--${mode}narrow-texture-uav-views"
                "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${numeric}-texture-uav-view-compute.dxil"
                "${format}" "${shape}" ${storage_args})
            string(APPEND FEME_WARP_DIMENSION_FORMAT_UAV_GATES "    \"${gate}\",\n")
          endforeach()
        endforeach()
      endforeach()
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}single-layer-texture-views
        COMMAND warp-compiler-harness "--${mode}single-layer-texture-views"
          "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}")
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}sampler-views
        COMMAND warp-compiler-harness "--${mode}sampler-views"
          "${WARP_DXIL_SAMPLER_VIEW_FIXTURE}")
      foreach(shape IN ITEMS 2d 2d-array)
        foreach(sampling IN ITEMS anisotropic static-anisotropic)
          foreach(storage IN ITEMS typed typeless)
            set(storage_args "")
            if(storage STREQUAL "typeless")
              set(storage_args typeless)
            endif()
            set(gate "os-routed-warp-compiler-${gate_mode}${storage}-${shape}-${sampling}-float32x4-sampler-views")
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "--${mode}${sampling}-narrow-sampler-views"
                "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${sampling}-sampler-view-compute.dxil"
                float32x4 "${shape}" ${storage_args})
            string(APPEND FEME_WARP_FLOAT_SAMPLER_GATES "    \"${gate}\",\n")
          endforeach()
        endforeach()
      endforeach()
      foreach(sampling IN ITEMS srgb static-srgb mirror-srgb static-mirror-srgb)
        set(gate "os-routed-warp-compiler-${gate_mode}${sampling}-sampler-views")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "--${mode}${sampling}-sampler-views"
            "${WARP_COMPILER_OUTPUT_DIR}/owned-${sampling}-sampler-view-compute.dxil")
        string(APPEND FEME_WARP_SRGB_SAMPLER_GATES "    \"${gate}\",\n")
      endforeach()
      foreach(format IN ITEMS bc1 bc1-srgb bc2 bc2-srgb bc3 bc3-srgb
          bc4 bc4-snorm bc5 bc5-snorm bc6 bc6-sfloat bc7 bc7-srgb)
        foreach(sampling IN ITEMS mirror-float static-mirror-float)
          set(selector mirror-narrow-sampler-views)
          if(sampling MATCHES "^static-")
            set(selector static-mirror-narrow-sampler-views)
          endif()
          set(gate "os-routed-warp-compiler-${gate_mode}${sampling}-${format}-sampler-views")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}${selector}"
              "${WARP_COMPILER_OUTPUT_DIR}/owned-2d-array-${sampling}-sampler-view-compute.dxil"
              "${format}")
          string(APPEND FEME_WARP_BC_SAMPLER_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
      foreach(sampling IN ITEMS mirror-float static-mirror-float)
        set(selector mirror-narrow-sampler-views)
        if(sampling MATCHES "^static-")
          set(selector static-mirror-narrow-sampler-views)
        endif()
        foreach(shape IN ITEMS 1d 1d-array 2d 2d-array 3d)
          set(shape_prefix "${shape}-")
          foreach(format IN ITEMS float32 float32x2 float32x4
              float16 float16x2 float16x4 unorm8 unorm8x2 unorm8x4
              unorm16 unorm16x2 srgb)
            foreach(storage IN ITEMS typed typeless)
              if(shape STREQUAL "2d-array" AND format STREQUAL "srgb"
                  AND storage STREQUAL "typed")
                continue()
              endif()
              set(storage_args "")
              if(storage STREQUAL "typeless")
                set(storage_args typeless)
              endif()
              set(gate "os-routed-warp-compiler-${gate_mode}${storage}-${shape}-${sampling}-${format}-sampler-views")
              feme_add_probe_test(NAME "${gate}"
                COMMAND warp-compiler-harness "--${mode}${selector}"
                  "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape_prefix}${sampling}-sampler-view-compute.dxil"
                  "${format}" "${shape}" ${storage_args})
              string(APPEND FEME_WARP_MIRRORED_FLOAT_SAMPLER_GATES "    \"${gate}\",\n")
            endforeach()
          endforeach()
        endforeach()
      endforeach()
      foreach(sampling IN ITEMS float static-float)
        set(selector "narrow-sampler-views")
        if(sampling STREQUAL "static-float")
          set(selector "static-narrow-sampler-views")
        endif()
        foreach(format IN ITEMS bc1 bc1-srgb bc2 bc2-srgb bc3 bc3-srgb
            bc4 bc4-snorm bc5 bc5-snorm bc6 bc6-sfloat bc7 bc7-srgb)
          foreach(shape IN ITEMS 2d 2d-array cube cube-array)
            set(shape_prefix "")
            if(NOT shape STREQUAL "2d-array")
              set(shape_prefix "${shape}-")
            endif()
            foreach(storage IN ITEMS typed typeless)
              set(storage_args "")
              if(storage STREQUAL "typeless")
                set(storage_args typeless)
              endif()
              set(gate "os-routed-warp-compiler-${gate_mode}${storage}-${shape}-${sampling}-${format}-sampler-views")
              feme_add_probe_test(NAME "${gate}"
                COMMAND warp-compiler-harness "--${mode}${selector}"
                  "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape_prefix}${sampling}-sampler-view-compute.dxil"
                  "${format}" "${shape}" ${storage_args})
              string(APPEND FEME_WARP_BC_SAMPLER_GATES "    \"${gate}\",\n")
            endforeach()
          endforeach()
        endforeach()
        foreach(format IN ITEMS float32 float32x2 float32x4 float16 float16x2 float16x4
            unorm8 unorm8x2 unorm8x4 unorm16 unorm16x2 srgb)
          set(gate "os-routed-warp-compiler-${gate_mode}typeless-${sampling}-${format}-sampler-views")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}${selector}"
              "${WARP_COMPILER_OUTPUT_DIR}/owned-2d-${sampling}-sampler-view-compute.dxil"
              "${format}" "2d" "typeless")
          string(APPEND FEME_WARP_TYPELESS_SAMPLER_GATES "    \"${gate}\",\n")
          foreach(shape IN ITEMS 2d-array 1d 1d-array 3d cube cube-array)
            set(shape_prefix "${shape}-")
            if(shape STREQUAL "2d-array")
              set(shape_prefix "")
            endif()
            set(gate "os-routed-warp-compiler-${gate_mode}typeless-${shape}-${sampling}-${format}-sampler-views")
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "--${mode}${selector}"
                "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape_prefix}${sampling}-sampler-view-compute.dxil"
                "${format}" "${shape}" "typeless")
            string(APPEND FEME_WARP_TYPELESS_SAMPLER_GATES "    \"${gate}\",\n")
          endforeach()
        endforeach()
        foreach(shape IN ITEMS 2d-array 1d 1d-array 2d 3d cube cube-array)
          set(formats float32 float32x2 float32x4 float16 float16x2 float16x4
            unorm8 unorm8x2 unorm8x4 unorm16 unorm16x2)
          set(shape_prefix "")
          set(shape_args "")
          if(NOT shape STREQUAL "2d-array")
            list(APPEND formats srgb)
            set(shape_prefix "${shape}-")
            set(shape_args "${shape}")
          endif()
          foreach(format IN LISTS formats)
            set(gate "os-routed-warp-compiler-${gate_mode}${shape_prefix}${sampling}-${format}-sampler-views")
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "--${mode}${selector}"
                "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape_prefix}${sampling}-sampler-view-compute.dxil"
                "${format}" ${shape_args})
            string(APPEND FEME_WARP_FLOAT_SAMPLER_GATES "    \"${gate}\",\n")
          endforeach()
        endforeach()
      endforeach()
      foreach(format IN ITEMS float32 float32x2 float32x4 float16 float16x2 float16x4
          uint8 sint8 uint8x2 sint8x2 uint8x4 sint8x4
          uint16 sint16 uint16x2 sint16x2 uint16x4 sint16x4
          uint32 sint32 uint32x2 sint32x2 uint32x4 sint32x4
          unorm8 unorm8x4 srgb bc1 bc1-srgb bc2 bc2-srgb bc3 bc3-srgb
          bc4 bc4-snorm bc5 bc5-snorm bc6 bc6-sfloat bc7 bc7-srgb)
        set(load_numeric float)
        set(load_shapes 1d 1d-array 2d 2d-array 3d)
        if(format MATCHES "^bc")
          set(load_shapes 2d 2d-array)
          set(load_selector bc-texture-views)
          set(load_scope FEME_WARP_BC_LOAD_GATES)
        elseif(format MATCHES "^(uint|sint)")
          set(load_numeric "${CMAKE_MATCH_1}")
          set(load_selector integer-texture-views)
          set(load_scope FEME_WARP_INTEGER_LOAD_GATES)
        else()
          set(load_selector float-texture-views)
          set(load_scope FEME_WARP_FLOAT_LOAD_GATES)
        endif()
        foreach(shape IN LISTS load_shapes)
          foreach(storage IN ITEMS typed typeless)
            set(storage_args "")
            if(storage STREQUAL "typeless")
              set(storage_args typeless)
            endif()
            set(gate "os-routed-warp-compiler-${gate_mode}${storage}-${shape}-${format}-texture-load-views")
            feme_add_probe_test(NAME "${gate}"
              COMMAND warp-compiler-harness "--${mode}${load_selector}"
                "${WARP_COMPILER_OUTPUT_DIR}/owned-${shape}-${load_numeric}-texture-view-compute.dxil"
                "${format}" "${shape}" ${storage_args})
            string(APPEND ${load_scope} "    \"${gate}\",\n")
          endforeach()
        endforeach()
      endforeach()
      feme_add_probe_test(NAME os-routed-warp-compiler-${gate_mode}static-sampler-views
        COMMAND warp-compiler-harness "--${mode}static-sampler-views"
          "${WARP_DXIL_STATIC_SAMPLER_VIEW_FIXTURE}")
      set(gate "os-routed-warp-compiler-${gate_mode}large-static-sampler-views")
      feme_add_probe_test(NAME "${gate}"
        COMMAND warp-compiler-harness "--${mode}large-static-sampler-views"
          "${WARP_DXIL_STATIC_SAMPLER_VIEW_FIXTURE}")
      string(APPEND FEME_WARP_LARGE_STATIC_SAMPLER_GATES "    \"${gate}\",\n")
      foreach(sampling IN ITEMS comparison static-comparison)
        set(gate "os-routed-warp-compiler-${gate_mode}${sampling}-sampler-views")
        feme_add_probe_test(NAME "${gate}"
          COMMAND warp-compiler-harness "--${mode}${sampling}-sampler-views"
            "${WARP_COMPILER_OUTPUT_DIR}/owned-${sampling}-sampler-view-compute.dxil")
        string(APPEND FEME_WARP_COMPARISON_SAMPLER_GATES "    \"${gate}\",\n")
        foreach(function IN ITEMS never less equal less-equal greater not-equal greater-equal always)
          set(gate "os-routed-warp-compiler-${gate_mode}${function}-${sampling}-sampler-views")
          feme_add_probe_test(NAME "${gate}"
            COMMAND warp-compiler-harness "--${mode}${sampling}-sampler-views"
              "${WARP_COMPILER_OUTPUT_DIR}/owned-${sampling}-sampler-view-compute.dxil"
              "${function}")
          string(APPEND FEME_WARP_COMPARISON_SAMPLER_GATES "    \"${gate}\",\n")
        endforeach()
      endforeach()
    endforeach()
    add_custom_command(OUTPUT "${WARP_DXIL_FIXTURE}" "${WARP_DXIL_BUFFER_FIXTURE}"
        "${WARP_DXIL_CBV_FIXTURE}"
        "${WARP_DXIL_CONSTANT_FIXTURE}"
        "${WARP_DXIL_VIEW_FIXTURE}" "${WARP_DXIL_STRUCTURED_VIEW_FIXTURE}"
        "${WARP_DXIL_ARRAY_FIXTURE}" "${WARP_DXIL_STRUCTURED_ARRAY_FIXTURE}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${WARP_COMPILER_OUTPUT_DIR}"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -Fo "${WARP_DXIL_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DBUFFER=1 -DROOT_REGISTER=u3 -Fo "${WARP_DXIL_BUFFER_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DBUFFER=1 -DCBV=1 -DROOT_REGISTER=u3 -Fo "${WARP_DXIL_CBV_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DBUFFER=1 -DCBV=1 -DINLINE_CONSTANTS=1 -DROOT_REGISTER=u3
        -Fo "${WARP_DXIL_CONSTANT_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DROOT_REGISTER=u3
        -Fo "${WARP_DXIL_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DSTRUCTURED_VIEWS=1 -DROOT_REGISTER=u3
        -Fo "${WARP_DXIL_STRUCTURED_VIEW_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DDESCRIPTOR_ARRAYS=1 -DROOT_REGISTER=u3
        -Fo "${WARP_DXIL_ARRAY_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      COMMAND "${FEME_DXC_EXECUTABLE}" -T cs_6_0 -E main
        -DBUFFER=1 -DCBV=1 -DBUFFER_VIEWS=1 -DSTRUCTURED_VIEWS=1
        -DDESCRIPTOR_ARRAYS=1 -DROOT_REGISTER=u3
        -Fo "${WARP_DXIL_STRUCTURED_ARRAY_FIXTURE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../test/Tools/warp-compiler-dxil.hlsl"
      DEPENDS ../../test/Tools/warp-compiler-dxil.hlsl
      VERBATIM)
    add_custom_target(warp-owned-dxil-fixture
      DEPENDS ${WARP_DXIL_TYPED_FIXTURES} ${WARP_DXIL_DIMENSION_FIXTURES}
        ${WARP_DXIL_MAPPED_DIMENSION_UAV_FIXTURES}
        ${WARP_DXIL_IMAGE_ATOMIC_FIXTURES}
        "${WARP_DXIL_TEXTURE_UAV_VIEW_FIXTURE}"
        "${WARP_DXIL_SIGNED_TEXTURE_UAV_VIEW_FIXTURE}"
        "${WARP_DXIL_FLOAT_TEXTURE_UAV_VIEW_FIXTURE}"
        "${WARP_DXIL_TEXTURE_UAV_VOLUME_FIXTURE}"
        "${WARP_DXIL_TEXTURE_VIEW_FIXTURE}"
        "${WARP_DXIL_FULL_TEXTURE_VIEW_FIXTURE}"
        "${WARP_DXIL_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_SRGB_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_MIRROR_SRGB_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_STATIC_MIRROR_SRGB_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_MIRROR_FLOAT_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_STATIC_MIRROR_FLOAT_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_STATIC_SRGB_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_FLOAT_SAMPLER_VIEW_FIXTURE}"
        "${WARP_DXIL_STATIC_FLOAT_SAMPLER_VIEW_FIXTURE}"
        ${WARP_DXIL_DIMENSION_SAMPLER_FIXTURES}
        "${WARP_DXIL_STATIC_SAMPLER_VIEW_FIXTURE}"
        ${WARP_DXIL_COMPARISON_SAMPLER_FIXTURES}
        "${WARP_DXIL_FIXTURE}" "${WARP_DXIL_BUFFER_FIXTURE}"
        "${WARP_DXIL_CBV_FIXTURE}"
        "${WARP_DXIL_CONSTANT_FIXTURE}" "${WARP_DXIL_VIEW_FIXTURE}"
        "${WARP_DXIL_STRUCTURED_VIEW_FIXTURE}" "${WARP_DXIL_ARRAY_FIXTURE}"
        "${WARP_DXIL_STRUCTURED_ARRAY_FIXTURE}")
    add_dependencies(warp-compiler-harness warp-owned-dxil-fixture)
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-commands
      COMMAND warp-compiler-harness --dxil-commands "${WARP_DXIL_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-buffer-commands
      COMMAND warp-compiler-harness --dxil-buffer-commands
        "${WARP_DXIL_BUFFER_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-indirect-commands
      COMMAND warp-compiler-harness --dxil-indirect-commands
        "${WARP_DXIL_BUFFER_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-predicate-commands
      COMMAND warp-compiler-harness --dxil-predicate-commands
        "${WARP_DXIL_BUFFER_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-predicate-indirect-commands
      COMMAND warp-compiler-harness --dxil-predicate-indirect-commands
        "${WARP_DXIL_BUFFER_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-cbv-commands
      COMMAND warp-compiler-harness --dxil-cbv-commands
        "${WARP_DXIL_CBV_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-constant-commands
      COMMAND warp-compiler-harness --dxil-constant-commands
        "${WARP_DXIL_CONSTANT_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-visibility-commands
      COMMAND warp-compiler-harness --dxil-visibility-commands
        "${WARP_DXIL_CONSTANT_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-table-commands
      COMMAND warp-compiler-harness --dxil-table-commands
        "${WARP_DXIL_CBV_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-view-commands
      COMMAND warp-compiler-harness --dxil-view-commands
        "${WARP_DXIL_VIEW_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-structured-view-commands
      COMMAND warp-compiler-harness --dxil-structured-view-commands
        "${WARP_DXIL_STRUCTURED_VIEW_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-array-commands
      COMMAND warp-compiler-harness --dxil-array-commands
        "${WARP_DXIL_ARRAY_FIXTURE}")
    feme_add_probe_test(NAME os-routed-warp-compiler-owned-dxil-structured-array-commands
      COMMAND warp-compiler-harness --dxil-structured-array-commands
        "${WARP_DXIL_STRUCTURED_ARRAY_FIXTURE}")
    get_filename_component(FEME_DXC_DIRECTORY "${FEME_DXC_EXECUTABLE}" DIRECTORY)
    find_file(FEME_DXCOMPILER_DLL NAMES dxcompiler.dll
      HINTS "${FEME_DXC_DIRECTORY}")
    find_path(FEME_VULKAN_HEADERS NAMES vulkan/vulkan.h
      HINTS "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/include")
    get_filename_component(FEME_COMPILER_DIRECTORY
      "${FEME_WARP_COMPILER_DLL}" DIRECTORY)
    set(FEME_WARP_COEXIST_VULKAN_DLL
      "${FEME_COMPILER_DIRECTORY}/libfeme_vulkan.dll" CACHE FILEPATH
      "FeMe Vulkan ICD for the same-process WARP coexistence gate")
    if(FEME_DXCOMPILER_DLL AND FEME_VULKAN_HEADERS AND
       EXISTS "${FEME_WARP_COEXIST_VULKAN_DLL}")
      set(FEME_WARP_PROFILE_COEXIST_EVIDENCE true)
      target_compile_definitions(warp-compiler-harness PRIVATE
        FEME_WARP_COEXIST=1)
      target_include_directories(warp-compiler-harness PRIVATE
        "${FEME_VULKAN_HEADERS}")
      feme_add_probe_test(NAME os-routed-warp-compiler-owned-coexistence
        COMMAND warp-compiler-harness --coexist "${FEME_DXCOMPILER_DLL}"
          "${FEME_WARP_COEXIST_VULKAN_DLL}")
    endif()
  endif()
  configure_file(WARPHeadlessCapabilities.json.in
    "${WARP_COMPILER_OUTPUT_DIR}/warp-headless-capabilities.json" @ONLY)
  feme_add_probe_test(NAME os-routed-warp-compiler-reference-buffer
    COMMAND warp-compiler-harness --reference)
  feme_add_probe_test(NAME os-routed-warp-compiler-not-shader-rejection
    WILL_FAIL COMMAND warp-compiler-harness --expect-shader-rejection)
endif()
