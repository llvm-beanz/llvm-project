set(LLVM_LINK_COMPONENTS
  Support
  TestingSupport
  )

add_feme_unittest(FeMeRayTracingTests
  BlobTest.cpp
  BuilderTest.cpp
  BuildInputTest.cpp
  OpacityMicromapTest.cpp
  TraversalTest.cpp
  )
target_link_libraries(FeMeRayTracingTests
  PRIVATE
  FeMeRayTracing
  )
