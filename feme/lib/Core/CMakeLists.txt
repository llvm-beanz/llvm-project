add_feme_library(FeMeSignatureRuntime
  PARTIAL_SOURCES_INTENDED
  Signature.cpp
  SignatureParse.cpp
  SignatureView.cpp

  LINK_COMPONENTS
  Support
  )

add_feme_library(FeMeCore
  PARTIAL_SOURCES_INTENDED
  Context.cpp
  FormatRegistry.cpp
  Module.cpp
  RaisedIRVerifier.cpp
  ShaderStage.cpp
  StageOps.cpp

  LINK_COMPONENTS
  Core
  Support
  TargetParser

  LINK_LIBS PUBLIC
  FeMeSignatureRuntime
  MLIRIR
  )
