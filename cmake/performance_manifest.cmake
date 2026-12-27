# Records, beside a program just linked, its hash and the revision it was built at. The
# measurements in tools/qualify refuse a program whose stamp is not the requested revision.
set(_luminumbra_link_stamp_script "${CMAKE_CURRENT_LIST_DIR}/performance_link_stamp.cmake")
function(luminumbra_stamp_performance_executable target)
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND "${CMAKE_COMMAND}" "-DEXECUTABLE=$<TARGET_FILE:${target}>" "-DTARGET=${target}"
            "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}" -P "${_luminumbra_link_stamp_script}"
    VERBATIM)
endfunction()

if(NOT CMAKE_CXX_COMPILER_ID OR NOT CMAKE_CXX_COMPILER_VERSION)
  return()
endif()

set(_luminumbra_compiler_target "${CMAKE_CXX_COMPILER_TARGET}")
if(NOT _luminumbra_compiler_target)
  set(_luminumbra_compiler_target "${CMAKE_SYSTEM_PROCESSOR}")
endif()

string(TOUPPER "${CMAKE_BUILD_TYPE}" _luminumbra_build_type_upper)
set(_luminumbra_effective_flags
  "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_luminumbra_build_type_upper}}")
string(SHA256 _luminumbra_flags_sha256 "${_luminumbra_effective_flags}")

foreach(_luminumbra_option IN ITEMS
    LUMINUMBRA_ENABLE_ASAN
    LUMINUMBRA_ENABLE_COVERAGE
    LUMINUMBRA_ENABLE_DILIGENT
    LUMINUMBRA_ENABLE_FRAME_POINTERS
    LUMINUMBRA_ENABLE_TRACY
    LUMINUMBRA_WARNINGS_AS_ERRORS)
  if(NOT DEFINED ${_luminumbra_option})
    set(${_luminumbra_option} OFF)
  endif()
endforeach()

execute_process(COMMAND git rev-parse HEAD
  WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
  OUTPUT_VARIABLE _luminumbra_source_sha OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT _luminumbra_source_sha MATCHES "^[0-9a-f]+$")
  set(_luminumbra_source_sha "unknown")
endif()

file(WRITE "${CMAKE_BINARY_DIR}/performance-build.json"
  "{\n"
  "  \"schema\": \"luminumbra.performance_build.v1\",\n"
  "  \"source_sha\": \"${_luminumbra_source_sha}\",\n"
  "  \"compiler\": {\n"
  "    \"id\": \"${CMAKE_CXX_COMPILER_ID}\",\n"
  "    \"version\": \"${CMAKE_CXX_COMPILER_VERSION}\",\n"
  "    \"target\": \"${_luminumbra_compiler_target}\"\n"
  "  },\n"
  "  \"configuration\": {\n"
  "    \"build_type\": \"${CMAKE_BUILD_TYPE}\",\n"
  "    \"effective_flags_sha256\": \"${_luminumbra_flags_sha256}\",\n"
  "    \"asan\": \"${LUMINUMBRA_ENABLE_ASAN}\",\n"
  "    \"coverage\": \"${LUMINUMBRA_ENABLE_COVERAGE}\",\n"
  "    \"diligent\": \"${LUMINUMBRA_ENABLE_DILIGENT}\",\n"
  "    \"frame_pointers\": \"${LUMINUMBRA_ENABLE_FRAME_POINTERS}\",\n"
  "    \"tracy\": \"${LUMINUMBRA_ENABLE_TRACY}\",\n"
  "    \"warnings_as_errors\": \"${LUMINUMBRA_WARNINGS_AS_ERRORS}\"\n"
  "  },\n"
  "  \"system\": {\n"
  "    \"name\": \"${CMAKE_SYSTEM_NAME}\",\n"
  "    \"processor\": \"${CMAKE_SYSTEM_PROCESSOR}\"\n"
  "  }\n"
  "}\n")
