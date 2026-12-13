set(LLVM_LINK_COMPONENTS
  AsmParser
  BitReader
  Core
  IRReader
  Support
  native
  )

add_llvm_executable(feme-run feme-run.cpp)

if(WIN32 AND LLVM_HOST_TRIPLE MATCHES "^x86_64")
  get_host_tool_path(clang CLANG clang_exe clang_target)
  set(feme_builtins_dir ${LLVM_MAIN_SRC_DIR}/../compiler-rt/lib/builtins)
  foreach(builtin extendhfsf2 truncsfhf2)
    set(builtin_obj ${CMAKE_CURRENT_BINARY_DIR}/${builtin}.obj)
    add_custom_command(
      OUTPUT ${builtin_obj}
      COMMAND ${clang_exe} --target=${LLVM_HOST_TRIPLE}
              -c -O2 -ffreestanding -DCOMPILER_RT_HAS_FLOAT16
              -MD -MF ${builtin_obj}.d
              ${feme_builtins_dir}/${builtin}.c -o ${builtin_obj}
      DEPENDS ${clang_target} ${feme_builtins_dir}/${builtin}.c
      DEPFILE ${builtin_obj}.d
      VERBATIM)
    set_source_files_properties(${builtin_obj} PROPERTIES
      GENERATED TRUE EXTERNAL_OBJECT TRUE)
    target_sources(feme-run PRIVATE ${builtin_obj})
  endforeach()
  target_compile_definitions(feme-run PRIVATE FEME_RUN_HAS_FP16_BUILTINS)
endif()

llvm_update_compile_flags(feme-run)
target_link_libraries(feme-run PRIVATE FeMeCore FeMeImportDXBC FeMeImportDXIL FeMeImportSPIRV
                                        FeMeTargetCPU FeMeTransformsDXIL
                                        FeMeTranslateDXSA FeMeTranslateSPIRV)
