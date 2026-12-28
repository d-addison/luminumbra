include_guard(GLOBAL)

# Derive arity from the shipping parsers rather than maintaining another option list.
function(luminumbra_cli_value_options output)
    set(_options)
    set(_parsers)
    if(NOT LUMINUMBRA_ENGINE_ONLY)
        list(APPEND _parsers
            src/luminumbra_server/main_server.cpp
            src/luminumbra_client/main_client.cpp
            src/luminumbra_client/app/HearthCapture.cpp
            src/luminumbra_client/app/BodyShot.cpp)
    endif()
    list(APPEND _parsers
        src/luminumbra_client/core/RuntimeScenarioConfig.cpp
        src/luminumbra_client/app/ProfileFlight.h
        src/luminumbra_client/app/RenderMeasurement.h
        src/luminumbra_client/rendering/DiagnosticCapture.cpp)
    foreach(_parser IN LISTS _parsers)
        set(_path "${CMAKE_SOURCE_DIR}/${_parser}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_path}")
        file(READ "${_path}" _source)
        # The server's option branch consumes a value through next_value(i).
        string(REGEX MATCHALL "std::strcmp\\(arg, \"--[A-Za-z0-9_-]+\"\\) == 0" _branches "${_source}")
        foreach(_branch IN LISTS _branches)
            string(FIND "${_source}" "${_branch}" _start)
            string(LENGTH "${_branch}" _length)
            math(EXPR _start "${_start} + ${_length}")
            string(SUBSTRING "${_source}" ${_start} -1 _body)
            string(FIND "${_body}" "std::strcmp(arg," _end)
            if(NOT _end EQUAL -1)
                string(SUBSTRING "${_body}" 0 ${_end} _body)
            endif()
            if(_body MATCHES "next_value\\(i\\)")
                string(REGEX MATCH "--[A-Za-z0-9_-]+" _option "${_branch}")
                list(APPEND _options "${_option}")
            endif()
        endforeach()
        # Literal calls to the client's string/integer value helpers.
        string(REGEX MATCHALL "GetCommandLine[A-Za-z0-9_]*Option\\([ \r\n]*argc,[ \r\n]*argv,[ \r\n]*\"--[A-Za-z0-9_-]+\"" _calls "${_source}")
        foreach(_call IN LISTS _calls)
            string(REGEX MATCH "--[A-Za-z0-9_-]+" _option "${_call}")
            list(APPEND _options "${_option}")
        endforeach()
        # Some helper consumers pass the name from a value-option table.
        string(REGEX MATCHALL "for \\(const auto\\* [A-Za-z_][A-Za-z0-9_]* : \\{[^}]+\\}\\) \\{[ \r\n]*if \\(!GetCommandLine[A-Za-z0-9_]*Option\\([ \r\n]*argc,[ \r\n]*argv,[ \r\n]*[A-Za-z_][A-Za-z0-9_]*," _table_calls "${_source}")
        foreach(_call IN LISTS _table_calls)
            string(REGEX MATCHALL "--[A-Za-z0-9_-]+" _table_options "${_call}")
            list(APPEND _options ${_table_options})
        endforeach()
        # Custom value parsers declare their flag or iterate a value-option table.
        string(REGEX MATCHALL "constexpr std::string_view flag = \"--[A-Za-z0-9_-]+\"|for \\(const (char\\*|auto) flag : \\{[^}]+\\}|constexpr std::array<std::string_view, [0-9]+> flags = \\{[^}]+\\}" _tables "${_source}")
        foreach(_table IN LISTS _tables)
            string(REGEX MATCHALL "--[A-Za-z0-9_-]+" _table_options "${_table}")
            list(APPEND _options ${_table_options})
        endforeach()
        # The diagnostic span parser advances before reading its separate value.
        string(REGEX MATCHALL "if \\(argument == \"--[A-Za-z0-9_-]+\"\\) \\{[ \r\n]*if \\(\\+\\+index" _span_calls "${_source}")
        foreach(_call IN LISTS _span_calls)
            string(REGEX MATCH "--[A-Za-z0-9_-]+" _option "${_call}")
            list(APPEND _options "${_option}")
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES _options)
    list(SORT _options)
    set(${output} "${_options}" PARENT_SCOPE)
endfunction()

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
    luminumbra_cli_value_options(_value_options)
    list(LENGTH _value_options LUMINUMBRA_CLI_VALUE_OPTION_COUNT)
    set(LUMINUMBRA_CLI_VALUE_OPTIONS "")
    foreach(_option IN LISTS _value_options)
        string(APPEND LUMINUMBRA_CLI_VALUE_OPTIONS "        std::string_view(\"${_option}\"),\n")
    endforeach()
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

    set(_template "${CMAKE_SOURCE_DIR}/src/luminumbra_common/core/EngineVersion.h.in")
    file(SHA256 "${_template}" _template_digest)
    configure_file("${_template}" "${LUMINUMBRA_ENGINE_VERSION_HEADER}" @ONLY)
    # The strict ratchet replays compile commands without running Ninja's
    # regeneration rule. Record the exact input and output of this configure.
    file(SHA256 "${LUMINUMBRA_ENGINE_VERSION_HEADER}" _header_digest)
    file(WRITE "${LUMINUMBRA_ENGINE_VERSION_HEADER}.sha256" "${_template_digest}\n${_header_digest}\n")
    set(LUMINUMBRA_ENGINE_VERSION_INCLUDE_DIR "${LUMINUMBRA_ENGINE_VERSION_INCLUDE_DIR}" PARENT_SCOPE)
    set(LUMINUMBRA_ENGINE_VERSION_HEADER "${LUMINUMBRA_ENGINE_VERSION_HEADER}" PARENT_SCOPE)
endfunction()
