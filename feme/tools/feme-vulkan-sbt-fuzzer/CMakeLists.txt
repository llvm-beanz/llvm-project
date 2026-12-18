set(LLVM_LINK_COMPONENTS
  FuzzerCLI
  Support
  )

add_llvm_fuzzer(feme-vulkan-sbt-fuzzer
  feme-vulkan-sbt-fuzzer.cpp
  DUMMY_MAIN DummySBTFuzzer.cpp
  )

# RayTracingTestShaders.inc is shared with the Vulkan unit tests.
target_include_directories(feme-vulkan-sbt-fuzzer PRIVATE
  ${FEME_SOURCE_DIR}/lib/Vulkan
  ${FEME_SOURCE_DIR}/unittests/Vulkan)
target_link_libraries(feme-vulkan-sbt-fuzzer PRIVATE FeMeVulkanCore)
