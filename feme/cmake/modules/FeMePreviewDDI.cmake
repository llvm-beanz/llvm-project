# Optional preview-WDK D3D12 DDI headers.
#
# The installed Windows SDK's d3d12umddi.h stops at DDI 0119: it lacks the
# Shader Model 6.9/6.10 release tokens (0120), the 0121+ types and the linear
# algebra types. A preview WDK NuGet package carries newer headers; when one
# is configured, the D3D driver pieces compile with FEME_WARP_PREVIEW_DDI=1 and
# its um directory searched ahead of the SDK's. The headers are never copied
# into the tree. Without them the 0111+ negotiation, tables and caps compile out
# and SM 6.9/6.10 stay unreported.

if(NOT DEFINED FEME_WARP_PREVIEW_DDI_INCLUDE_DIR)
  set(FEME_PREVIEW_DDI_DEFAULT "")
  if(DEFINED ENV{USERPROFILE})
    file(TO_CMAKE_PATH "$ENV{USERPROFILE}" FEME_PREVIEW_DDI_HOME)
    file(GLOB FEME_PREVIEW_DDI_CANDIDATES LIST_DIRECTORIES true
      "${FEME_PREVIEW_DDI_HOME}/.nuget/packages/microsoft.windows.wdk.x64/*/c/Include/*")
    list(SORT FEME_PREVIEW_DDI_CANDIDATES COMPARE NATURAL ORDER DESCENDING)
    foreach(CANDIDATE IN LISTS FEME_PREVIEW_DDI_CANDIDATES)
      if(EXISTS "${CANDIDATE}/um/d3d12umddi.h")
        file(STRINGS "${CANDIDATE}/um/d3d12umddi.h" FEME_PREVIEW_DDI_HAS_0120
          REGEX "D3D12DDI_SHADER_MODEL_6_10_RELEASE_0120" LIMIT_COUNT 1)
        if(FEME_PREVIEW_DDI_HAS_0120)
          set(FEME_PREVIEW_DDI_DEFAULT "${CANDIDATE}")
          break()
        endif()
      endif()
    endforeach()
  endif()
  set(FEME_WARP_PREVIEW_DDI_INCLUDE_DIR "${FEME_PREVIEW_DDI_DEFAULT}" CACHE PATH
    "Preview WDK include root (containing um/d3d12umddi.h) for DDI 0111-0122; empty uses the installed SDK only")
endif()

set(FEME_WARP_PREVIEW_DDI OFF)
if(FEME_WARP_PREVIEW_DDI_INCLUDE_DIR)
  if(NOT EXISTS "${FEME_WARP_PREVIEW_DDI_INCLUDE_DIR}/um/d3d12umddi.h")
    message(FATAL_ERROR "FEME_WARP_PREVIEW_DDI_INCLUDE_DIR has no um/d3d12umddi.h: "
      "${FEME_WARP_PREVIEW_DDI_INCLUDE_DIR}")
  endif()
  set(FEME_WARP_PREVIEW_DDI ON)
  message(STATUS "FeMe preview D3D12 DDI headers: ${FEME_WARP_PREVIEW_DDI_INCLUDE_DIR}")
endif()

# Only the preview um directory is layered: its shared directory carries
# kernel-mode headers that conflict with the user-mode SDK set.
function(feme_use_preview_ddi)
  if(NOT FEME_WARP_PREVIEW_DDI)
    return()
  endif()
  foreach(TARGET_NAME IN LISTS ARGN)
    target_include_directories(${TARGET_NAME} SYSTEM BEFORE PRIVATE
      "${FEME_WARP_PREVIEW_DDI_INCLUDE_DIR}/um")
    target_compile_definitions(${TARGET_NAME} PRIVATE FEME_WARP_PREVIEW_DDI=1)
  endforeach()
endfunction()
