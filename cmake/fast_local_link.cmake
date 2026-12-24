# Link with mold when a local preset asks for it and the compiler can use it.
# Release packages, CI and capture builds leave this off and keep their linker.
option(LUMINUMBRA_PREFER_MOLD "Link with mold on Linux when it is available" OFF)

function(luminumbra_prefer_mold)
  if(NOT LUMINUMBRA_PREFER_MOLD OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    return()
  endif()
  # An explicit linker wins. CMake copies LDFLAGS into CMAKE_EXE_LINKER_FLAGS.
  if(CMAKE_LINKER_TYPE OR "${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_SHARED_LINKER_FLAGS} ${CMAKE_C_FLAGS} ${CMAKE_CXX_FLAGS}"
     MATCHES "-fuse-ld|--ld-path")
    return()
  endif()
  # Jolt's LTO option defaults to ON and acts on these configurations. mold
  # relinks its LTO objects slower than GNU ld does.
  if(CMAKE_BUILD_TYPE MATCHES "^(Release|Distribution)$"
     AND (NOT DEFINED INTERPROCEDURAL_OPTIMIZATION OR INTERPROCEDURAL_OPTIMIZATION))
    message(STATUS "mold not used: Jolt link-time optimization is on")
    return()
  endif()
  include(CheckLinkerFlag)
  # Check on every configure, so removing mold cannot leave a stale success.
  unset(LUMINUMBRA_MOLD_WORKS CACHE)
  check_linker_flag(CXX "-fuse-ld=mold" LUMINUMBRA_MOLD_WORKS)
  if(LUMINUMBRA_MOLD_WORKS)
    add_link_options(-fuse-ld=mold)
  else()
    message(STATUS "mold not available: using the default linker")
  endif()
endfunction()

luminumbra_prefer_mold()
