# Optional PIX markers for Windows timing captures. Included after tracy.cmake.
#
# OFF (the default) adds nothing: no define, source, link or package. ON sends the
# Profiler.h scopes to WinPixEventRuntime. CMake never downloads the package: extract
# it yourself and pass its folder. See docs/gpu-capture-recipe.md.
option(LUMINUMBRA_ENABLE_PIX_MARKERS "Send Profiler.h scopes to PIX timing captures (Windows/MSVC)" OFF)

if(LUMINUMBRA_ENABLE_PIX_MARKERS)
    set(LUMINUMBRA_PIX_ROOT "" CACHE PATH "Extracted WinPixEventRuntime 1.0.240308001 NuGet package")
    if(NOT WIN32 OR NOT MSVC)
        message(FATAL_ERROR "LUMINUMBRA_ENABLE_PIX_MARKERS requires a Windows MSVC build")
    endif()
    if(LUMINUMBRA_ENABLE_TRACY)
        message(FATAL_ERROR "Enable either LUMINUMBRA_ENABLE_PIX_MARKERS or LUMINUMBRA_ENABLE_TRACY, not both")
    endif()

    set(_pix_include "${LUMINUMBRA_PIX_ROOT}/Include")
    set(_pix_lib "${LUMINUMBRA_PIX_ROOT}/bin/x64/WinPixEventRuntime.lib")
    set(_pix_dll "${LUMINUMBRA_PIX_ROOT}/bin/x64/WinPixEventRuntime.dll")
    foreach(_pix_file IN ITEMS "${_pix_include}/WinPixEventRuntime/pix3.h" "${_pix_lib}" "${_pix_dll}")
        if(NOT LUMINUMBRA_PIX_ROOT OR NOT EXISTS "${_pix_file}")
            message(FATAL_ERROR "Missing ${_pix_file}. Set LUMINUMBRA_PIX_ROOT to the extracted WinPixEventRuntime 1.0.240308001 NuGet package")
        endif()
    endforeach()

    add_library(luminumbra_pix_markers STATIC
        "${CMAKE_SOURCE_DIR}/src/luminumbra_common/core/PixProfiler.cpp")
    target_include_directories(luminumbra_pix_markers PRIVATE "${CMAKE_SOURCE_DIR}/src/luminumbra_common")
    target_include_directories(luminumbra_pix_markers SYSTEM PRIVATE "${_pix_include}")
    target_link_libraries(luminumbra_pix_markers PUBLIC "${_pix_lib}")
    # The executables import the DLL, so it has to sit beside them.
    add_custom_command(TARGET luminumbra_pix_markers POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_pix_dll}" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_pix_dll}" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>"
        VERBATIM)

    target_link_libraries(luminumbra_profiler INTERFACE luminumbra_pix_markers)
    target_compile_definitions(luminumbra_profiler INTERFACE LUMINUMBRA_ENABLE_PIX_MARKERS)
endif()
