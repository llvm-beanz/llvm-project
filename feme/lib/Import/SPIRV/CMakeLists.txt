add_feme_library(FeMeImportSPIRV
  SPIRVImporter.cpp
  SPIRVRayLowering.cpp
  TranslateRegistration.cpp

  LINK_COMPONENTS
  Support

  LINK_LIBS PUBLIC
  FeMeCore
  MLIRIR
  MLIRSPIRVDialect
  MLIRSPIRVDeserialization
  MLIRTranslateLib
  )
