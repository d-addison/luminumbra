include_guard(GLOBAL)

# Shared by the engine and the dependency-free standalone SDK configure.
function(luminumbra_read_version)
    set(_version_path "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../VERSION")
    file(READ "${_version_path}" _version)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_version_path}")
    # CMake's regex engine stops at NUL even though file(READ) preserves it.
    string(HEX "${_version}" _version_hex)
    if(_version_hex MATCHES "^([0-9a-f][0-9a-f])*00")
        message(FATAL_ERROR "VERSION must contain strict SemVer without NUL bytes")
    endif()
    # file(READ) already drops a lone trailing CR; strip every single line ending
    # explicitly so the accepted forms do not depend on that.
    string(REGEX REPLACE "(\r\n|\n|\r)$" "" _version "${_version}")
    if(NOT _version MATCHES "^([0-9]+\\.[0-9]+\\.[0-9]+)(-([0-9A-Za-z-]+(\\.[0-9A-Za-z-]+)*))?(\\+[0-9A-Za-z-]+(\\.[0-9A-Za-z-]+)*)?$")
        message(FATAL_ERROR "VERSION must contain one strict SemVer MAJOR.MINOR.PATCH[-prerelease][+build]: '${_version}'")
    endif()
    set(_numeric "${CMAKE_MATCH_1}")
    set(_prerelease "${CMAKE_MATCH_3}")
    string(REPLACE "." ";" _identifiers "${_numeric}.${_prerelease}")
    foreach(_identifier IN LISTS _identifiers)
        if(_identifier MATCHES "^0[0-9]+$")
            message(FATAL_ERROR "VERSION must contain strict SemVer without leading zeroes in numeric identifiers: '${_version}'")
        endif()
    endforeach()
    set(LUMINUMBRA_VERSION "${_version}" PARENT_SCOPE)
    set(LUMINUMBRA_VERSION_NUMERIC "${_numeric}" PARENT_SCOPE)
    set(LUMINUMBRA_VERSION_PRERELEASE "${_prerelease}" PARENT_SCOPE)
endfunction()

function(luminumbra_configure_engine_version)
    set(LUMINUMBRA_ENGINE_VERSION "${LUMINUMBRA_VERSION}")
    set(LUMINUMBRA_ENGINE_VERSION_NUMERIC "${LUMINUMBRA_VERSION_NUMERIC}")
    set(LUMINUMBRA_ENGINE_VERSION_PRERELEASE "${LUMINUMBRA_VERSION_PRERELEASE}")
    set(LUMINUMBRA_ENGINE_GIT_SHA "unknown")
    set(LUMINUMBRA_ENGINE_IS_RELEASE_TAG OFF)

    find_package(Git QUIET)
    if(Git_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            OUTPUT_VARIABLE _git_sha
            RESULT_VARIABLE _git_sha_exit_code
            ERROR_QUIET
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if(_git_sha_exit_code EQUAL 0 AND _git_sha MATCHES "^[0-9a-f]+$")
            string(LENGTH "${_git_sha}" _git_sha_length)
            if(_git_sha_length GREATER_EQUAL 12)
                string(SUBSTRING "${_git_sha}" 0 12 LUMINUMBRA_ENGINE_GIT_SHA)
            endif()
        endif()
        # Resolve the literal full tag, including any pre-release identifiers.
        # Comparing commits also handles multiple tags on HEAD deterministically.
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse --verify "refs/tags/v${LUMINUMBRA_VERSION}^0"
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            OUTPUT_VARIABLE _tag_sha
            RESULT_VARIABLE _tag_exit_code
            ERROR_QUIET
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        if(NOT LUMINUMBRA_ENGINE_GIT_SHA STREQUAL "unknown"
           AND _git_sha_exit_code EQUAL 0 AND _tag_exit_code EQUAL 0 AND _tag_sha STREQUAL _git_sha)
            set(LUMINUMBRA_ENGINE_IS_RELEASE_TAG ON)
        endif()
    endif()

    if(LUMINUMBRA_ENGINE_IS_RELEASE_TAG)
        set(LUMINUMBRA_ENGINE_VERSION_STRING "${LUMINUMBRA_ENGINE_VERSION}")
    else()
        if(LUMINUMBRA_ENGINE_VERSION_PRERELEASE STREQUAL "")
            set(LUMINUMBRA_ENGINE_VERSION_PRERELEASE "dev")
        endif()
        set(LUMINUMBRA_ENGINE_VERSION_STRING
            "${LUMINUMBRA_ENGINE_VERSION_NUMERIC}-${LUMINUMBRA_ENGINE_VERSION_PRERELEASE}+${LUMINUMBRA_ENGINE_GIT_SHA}")
    endif()
    set(LUMINUMBRA_ENGINE_VERSION_INCLUDE_DIR "${CMAKE_BINARY_DIR}/generated/luminumbra_common")
    set(LUMINUMBRA_ENGINE_VERSION_HEADER "${LUMINUMBRA_ENGINE_VERSION_INCLUDE_DIR}/core/EngineVersion.h")

    configure_file(
        "${CMAKE_SOURCE_DIR}/src/luminumbra_common/core/EngineVersion.h.in"
        "${LUMINUMBRA_ENGINE_VERSION_HEADER}"
        @ONLY
    )
    set(LUMINUMBRA_ENGINE_VERSION_INCLUDE_DIR "${LUMINUMBRA_ENGINE_VERSION_INCLUDE_DIR}" PARENT_SCOPE)
    set(LUMINUMBRA_ENGINE_VERSION_HEADER "${LUMINUMBRA_ENGINE_VERSION_HEADER}" PARENT_SCOPE)
endfunction()
