add_feme_library(FeMeDXILBindingRuntime
  PARTIAL_SOURCES_INTENDED
  RootBindingView.cpp
  RootSignatureView.cpp

  LINK_COMPONENTS
  BinaryFormat
  Support
  )

add_feme_library(FeMeTransformsDXIL
  PARTIAL_SOURCES_INTENDED
  IntrinsicExpansion.cpp
  MetadataRaising.cpp
  NodeRaising.cpp
  OpRaising.cpp
  ResourceMetadata.cpp
  RootBindingPlan.cpp
  SignatureImport.cpp
  SPIRVRaising.cpp

  LINK_COMPONENTS
  Core
  Object
  Support
  TargetParser

  LINK_LIBS PUBLIC
  FeMeDXILBindingRuntime
  FeMeCore
  )
