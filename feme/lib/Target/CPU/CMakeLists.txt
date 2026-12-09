add_feme_library(FeMeTargetCPURuntime
  PARTIAL_SOURCES_INTENDED
  ExecutableStage.cpp
  ResourceHeap.cpp

  LINK_COMPONENTS
  Support
  )

add_feme_library(FeMeTargetCPU
  PARTIAL_SOURCES_INTENDED
  CompiledStage.cpp
  JITEngine.cpp
  Pipeline.cpp
  ResourceInfo.cpp
  WaveSize.cpp

  LINK_COMPONENTS
  BitReader
  BitWriter
  Core
  ExecutionEngine
  Linker
  OrcDebugging
  OrcJIT
  Passes
  Support
  native

  LINK_LIBS PUBLIC
  FeMeTargetCPURuntime
  FeMeAnalysisCPU
  FeMeCore
  FeMeOptimizer
  FeMeRuntimeCPU
  FeMeTransformsCPU
  FeMeTransformsDXIL
  FeMeTransformsGraphics
  )
