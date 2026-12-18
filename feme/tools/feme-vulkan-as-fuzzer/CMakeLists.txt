set(LLVM_LINK_COMPONENTS
  FuzzerCLI
  Support
  )

add_llvm_fuzzer(feme-vulkan-as-fuzzer
  feme-vulkan-as-fuzzer.cpp
  DUMMY_MAIN DummyASFuzzer.cpp
  )

target_include_directories(feme-vulkan-as-fuzzer PRIVATE
  ${FEME_SOURCE_DIR}/lib/Vulkan)
target_link_libraries(feme-vulkan-as-fuzzer PRIVATE FeMeVulkanCore)