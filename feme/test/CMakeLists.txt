include(FeMePreviewDDI)
# Tests driving the 0110+ DDIs through the preview headers use
# `REQUIRES: feme-warp-preview-ddi`.
llvm_canonicalize_cmake_booleans(FEME_WARP_PREVIEW_DDI)

# The system dxc predates Shader Model 6.10. SM 6.9/6.10 DXIL raising tests use
# `REQUIRES: dxc-sm610` and `%dxc_sm610`; the FEME_DXC_SM610 environment
# variable overrides this at lit time.
set(FEME_DXC_SM610 "" CACHE FILEPATH
  "Path to a dxc.exe able to compile Shader Model 6.10 (optional)")

# No released dxc compiles work-graph mesh nodes (NodeLaunch("mesh")). Tests
# needing one use `REQUIRES: dxc-mesh-nodes` and `%dxc_mesh_nodes`, such as
# the v1.8.2405-mesh-nodes-preview release; FEME_DXC_MESH_NODES in the
# environment overrides this at lit time.
set(FEME_DXC_MESH_NODES "" CACHE FILEPATH
  "Path to a dxc.exe able to compile work-graph mesh nodes (optional)")

configure_lit_site_cfg(
  ${CMAKE_CURRENT_SOURCE_DIR}/lit.site.cfg.py.in
  ${CMAKE_CURRENT_BINARY_DIR}/lit.site.cfg.py
  MAIN_CONFIG
  ${CMAKE_CURRENT_SOURCE_DIR}/lit.cfg.py
  )

configure_lit_site_cfg(
  ${CMAKE_CURRENT_SOURCE_DIR}/Unit/lit.site.cfg.py.in
  ${CMAKE_CURRENT_BINARY_DIR}/Unit/lit.site.cfg.py
  MAIN_CONFIG
  ${CMAKE_CURRENT_SOURCE_DIR}/Unit/lit.cfg.py
  )

set(FEME_TEST_DEPENDS
  FileCheck count not
  clang
  dxbc-as
  dxbc-as-fuzzer
  feme
  feme-opt
  feme-translate
  feme-run
  feme-render
  feme-cfg-gen
  feme-dxil-import-fuzzer
  feme-dxbc-import-fuzzer
  feme-spirv-import-fuzzer
  feme-cpu-restructure-fuzzer
  feme-rt-blob-fuzzer
  FeMeUnitTests
  FeMeRuntimeCPU
  llc
  mlir-translate
  llvm-as
  llvm-nm
  llvm-readobj
  opt
  llvm-objcopy
  llvm-nm
  obj2yaml
  split-file
  yaml2obj
  )
if(FEME_HAVE_VULKAN_HEADERS)
  list(APPEND FEME_TEST_DEPENDS FeMeVulkanTests
    feme-vulkan-pipeline-cache-fuzzer feme-vulkan-as-fuzzer
    feme-vulkan-sbt-fuzzer)
endif()
if(WIN32)
  list(APPEND FEME_TEST_DEPENDS feme-warp-compiler-test
    feme-warp-stage-ownership-test feme-warp-compiler-isolation-test
    feme-warp-compiler-worker feme-warp-runtime-test feme-warp-native-service-test
    feme-warp-window-test)
endif()
if(FEME_HAVE_VULKAN_LOADER)
  # The loader-smoke and two-ICD-coexistence tests load `feme_vulkan`
  # through the real Vulkan loader via its build-tree manifest rather than
  # linking it directly, so it must be listed explicitly here to be built
  # before they run.
  list(APPEND FEME_TEST_DEPENDS feme_vulkan feme-vulkan-loader-smoke
    feme-vulkan-storage-buffer-diff feme-vulkan-image-loader-smoke
    feme-vulkan-sampled-image-smoke feme-vulkan-graphics-smoke)
  if(FEME_HAVE_XCB)
    # Roadmap H10a's xcb-backed smoke test only builds (and its lit test
    # only runs, gated by `system-xcb` -- see lit.cfg.py) in a build that
    # found `libxcb`; see lib/Vulkan/CMakeLists.txt's `FEME_HAVE_XCB`.
    # `feme-vulkan-xcb-surface-lost-smoke` (Vulkan/xcb-surface-lost-smoke.
    # test) is built by the same `feme/tools/CMakeLists.txt` guard as
    # `feme-vulkan-xcb-smoke` but was missing from this dependency list,
    # so `check-feme` would fail that test with "No such file or
    # directory" unless something else happened to build it first.
    list(APPEND FEME_TEST_DEPENDS feme-vulkan-xcb-smoke
      feme-vulkan-xcb-surface-lost-smoke)
  endif()
endif()

add_custom_target(feme-test-depends DEPENDS ${FEME_TEST_DEPENDS})

add_lit_testsuite(check-feme "Running the feme regression tests"
  ${CMAKE_CURRENT_BINARY_DIR}
  DEPENDS ${FEME_TEST_DEPENDS}
  )
set_target_properties(check-feme PROPERTIES FOLDER "Tests")

add_lit_testsuites(FEME ${CMAKE_CURRENT_SOURCE_DIR}
  DEPENDS ${FEME_TEST_DEPENDS}
  SKIP "^Fuzz$"
  )

# Roadmap step R6 (see feme/docs/Roadmap.md's §1.7 P0): a bounded,
# seed-corpus-only run of every fuzz target, so a fuzzer that stops
# compiling or regresses to crashing on one of its own checked-in seeds is
# caught by `ninja check-feme-fuzz` (a few seconds of test time) rather
# than only by an actual, unbounded fuzzing campaign that nothing today
# runs in CI.
set(FEME_FUZZ_TARGETS
  feme-dxil-import-fuzzer
  feme-dxbc-import-fuzzer
  feme-spirv-import-fuzzer
  dxbc-as-fuzzer
  feme-cpu-restructure-fuzzer
  feme-rt-blob-fuzzer
  )
if(FEME_HAVE_VULKAN_HEADERS)
  list(APPEND FEME_FUZZ_TARGETS feme-vulkan-pipeline-cache-fuzzer
    feme-vulkan-as-fuzzer feme-vulkan-sbt-fuzzer)
endif()

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/Fuzz")
add_lit_testsuite(check-feme-fuzz "Running bounded seed-corpus fuzz checks"
  "${CMAKE_CURRENT_BINARY_DIR}/Fuzz"
  DEPENDS ${FEME_FUZZ_TARGETS}
  )
set_target_properties(check-feme-fuzz PROPERTIES FOLDER "Tests")

# WARP roadmap WS3: a fast, named-failure regression gate scoped to
# FeMe's shared-core, API-neutral libraries (`FeMeImage`, `FeMeExecution`,
# ...) -- built up incrementally by `WS0`-`WS2`'s own extractions, each
# of which added its portable logic's tests directly to one of these
# binaries. Unlike `check-feme` (which discovers thousands of unrelated
# tests across the whole project via lit), this runs only the listed
# gtest binaries through LIT's GoogleTest format and reports named failures, for
# a quick local check after a shared-core-only change before paying for
# a full `check-feme`/CTS run.
set(FEME_SHARED_CORE_TEST_TARGETS
  FeMeExecutionTests
  FeMeImageTests
  )

add_lit_testsuite(check-feme-shared-core
  "Running FeMe shared-core library regression tests"
  "${CMAKE_CURRENT_BINARY_DIR}/Unit"
  ARGS "\"--filter=FeMe(Image|Execution)Tests\""
  DEPENDS ${FEME_SHARED_CORE_TEST_TARGETS}
  )
set_target_properties(check-feme-shared-core PROPERTIES FOLDER "Tests")
