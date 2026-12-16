add_feme_library(FeMeGraphicsRuntime
  PARTIAL_SOURCES_INTENDED
  ImageFixture.cpp
  Pipeline.cpp

  LINK_COMPONENTS
  Support

  LINK_LIBS PUBLIC
  FeMeTargetCPURuntime
  )

add_feme_library(FeMeGraphics
  PARTIAL_SOURCES_INTENDED
  AmplificationDispatch.cpp
  D3DTessellator.cpp
  DomainInvocations.cpp
  Executor.cpp
  Geometry.cpp
  GeometryInputs.cpp
  GeometryStream.cpp
  GeometryStreamCollection.cpp
  LayeredRendering.cpp
  LineRasterization.cpp
  Mesh.cpp
  Meshlet.cpp
  MeshOutput.cpp
  Patch.cpp
  PatchPipeline.cpp
  Scene.cpp
  StageLink.cpp
  StageStorage.cpp
  TaskPayload.cpp
  Tessellation.cpp
  Tessellator.cpp
  TriangleRasterization.cpp

  LINK_COMPONENTS
  Core
  Support

  LINK_LIBS PUBLIC
  FeMeCore
  FeMeGraphicsRuntime
  FeMeTargetCPURuntime
  )
