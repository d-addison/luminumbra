# cmake/shader-tools.cmake
#
# Offline host shader tools (glslang, SPIRV-Tools, SPIRV-Headers, SPIRV-Cross).
#
# Build-only: the sources come from four hash-pinned archives named by
# vendor/shader-tools.lock.json and supplied in an explicit input directory. Nothing is fetched,
# and the tools are not linked into the client, the server or any export. The sub-builds run as
# separate CMake projects, so their targets cannot collide with the Diligent third-party tree.
#
#   cmake -DLUMINUMBRA_SHADER_TOOLS=ON -DLUMINUMBRA_SHADER_TOOLS_INPUT_DIR=<dir> ...
#   cmake --build <build> --target luminumbra_shader_tools
#
# Off by default. Disabled, this file defines nothing and reads no archive.
option(LUMINUMBRA_SHADER_TOOLS "Build the offline host shader tools (build-only, never linked into the product)" OFF)
set(LUMINUMBRA_SHADER_TOOLS_INPUT_DIR "" CACHE PATH "Directory holding <project>-<commit>.tar.gz for each pinned shader tool source")

if(LUMINUMBRA_SHADER_TOOLS)
  if(LUMINUMBRA_SHADER_TOOLS_INPUT_DIR STREQUAL "")
    message(FATAL_ERROR "LUMINUMBRA_SHADER_TOOLS needs LUMINUMBRA_SHADER_TOOLS_INPUT_DIR: the directory holding the pinned source archives")
  endif()
  find_package(Python3 COMPONENTS Interpreter REQUIRED)

  set(_shader_tools_lock "${CMAKE_SOURCE_DIR}/vendor/shader-tools.lock.json")
  set(_shader_tools_stager "${CMAKE_SOURCE_DIR}/tools/ci/stage_shader_tools.py")
  set(_shader_tools_root "${CMAKE_BINARY_DIR}/shader-tools")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_shader_tools_lock}" "${_shader_tools_stager}")

  # Verify every archive against the lock, then extract. A missing archive, a changed hash or a
  # moving reference stops configure here, before any sub-build is declared.
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/ci/stage_shader_tools.py"
            --lock "${_shader_tools_lock}"
            --input-dir "${LUMINUMBRA_SHADER_TOOLS_INPUT_DIR}"
            --stage-dir "${_shader_tools_root}"
    COMMAND_ERROR_IS_FATAL ANY)

  include(ExternalProject)
  set(_shader_tools_host "${_shader_tools_root}/host")
  set(_shader_tools_exe "${CMAKE_EXECUTABLE_SUFFIX}")
  set(_shader_tools_common_args
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
    -DCMAKE_INSTALL_PREFIX=${_shader_tools_host}
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5
    -DPython3_EXECUTABLE=${Python3_EXECUTABLE}
    -DPYTHON_EXECUTABLE=${Python3_EXECUTABLE})

  # glslang with SPIRV-Tools (and the SPIRV-Headers inside it) beside it in External/.
  ExternalProject_Add(luminumbra_shader_tools_glslang
    SOURCE_DIR "${_shader_tools_root}/src/glslang"
    BINARY_DIR "${_shader_tools_root}/build/glslang"
    DOWNLOAD_COMMAND ""
    UPDATE_COMMAND ""
    PATCH_COMMAND ""
    EXCLUDE_FROM_ALL TRUE
    CMAKE_ARGS ${_shader_tools_common_args}
      -DENABLE_GLSLANG_BINARIES=ON
      -DENABLE_SPVREMAPPER=OFF
      -DENABLE_HLSL=ON
      -DENABLE_OPT=ON
      -DENABLE_CTEST=OFF
      -DBUILD_EXTERNAL=ON
      -DALLOW_EXTERNAL_SPIRV_TOOLS=OFF
      -DSPIRV_SKIP_TESTS=ON
      -DSPIRV_WERROR=OFF
      -DBUILD_SHARED_LIBS=OFF
    BUILD_BYPRODUCTS
      "${_shader_tools_host}/bin/glslangValidator${_shader_tools_exe}"
      "${_shader_tools_host}/bin/spirv-val${_shader_tools_exe}"
      "${_shader_tools_host}/bin/spirv-opt${_shader_tools_exe}")

  # The Cross CLI is its own project, built separately from the glslang pair.
  ExternalProject_Add(luminumbra_shader_tools_cross
    SOURCE_DIR "${_shader_tools_root}/src/spirv-cross"
    BINARY_DIR "${_shader_tools_root}/build/spirv-cross"
    DOWNLOAD_COMMAND ""
    UPDATE_COMMAND ""
    PATCH_COMMAND ""
    EXCLUDE_FROM_ALL TRUE
    CMAKE_ARGS ${_shader_tools_common_args}
      -DSPIRV_CROSS_CLI=ON
      -DSPIRV_CROSS_STATIC=ON
      -DSPIRV_CROSS_SHARED=OFF
      -DSPIRV_CROSS_ENABLE_TESTS=OFF
      -DSPIRV_CROSS_WERROR=OFF
    BUILD_BYPRODUCTS "${_shader_tools_host}/bin/spirv-cross${_shader_tools_exe}")

  # Validator, reflector and the version report. EXCLUDE_FROM_ALL: nothing depends on it.
  add_custom_target(luminumbra_shader_tools
    COMMAND "${Python3_EXECUTABLE}" -B "${_shader_tools_stager}"
            --lock "${_shader_tools_lock}"
            --report --bin-dir "${_shader_tools_host}/bin"
            --out "${_shader_tools_root}/shader-tools-report.json"
    COMMENT "Host shader tools: validator, reflector and version report"
    VERBATIM)
  set_property(TARGET luminumbra_shader_tools PROPERTY EXCLUDE_FROM_ALL TRUE)
  add_dependencies(luminumbra_shader_tools luminumbra_shader_tools_glslang luminumbra_shader_tools_cross)
endif()
