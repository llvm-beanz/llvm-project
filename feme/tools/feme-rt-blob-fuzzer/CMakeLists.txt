set(LLVM_LINK_COMPONENTS
  FuzzerCLI
  Support
  )

add_llvm_fuzzer(feme-rt-blob-fuzzer
  feme-rt-blob-fuzzer.cpp
  DUMMY_MAIN DummyRTBlobFuzzer.cpp
  )

target_link_libraries(feme-rt-blob-fuzzer PRIVATE FeMeRayTracing)
