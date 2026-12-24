# Optional Steam Audio 4.8.1 release binary and SADIE II filters (#2433).
#
# Off by default: with no root the client builds without it, pans and uses a simple
# reverb. Prepare a root with tools/audio/stage_steam_audio.py. Configuring
# never downloads. Both Windows toolchains use Valve's phonon.dll through its C API;
# a MinGW-compiled copy risks misaligned AVX spills (GCC bug 54412).
set(LUMINUMBRA_STEAM_AUDIO_ROOT "" CACHE PATH "Directory written by tools/audio/stage_steam_audio.py")

set(LUMINUMBRA_STEAM_AUDIO_RECORD "${CMAKE_CURRENT_LIST_DIR}/../vendor/audio-dependencies.json")

# Defines luminumbra_steam_audio. Link it unconditionally; LUMINUMBRA_HAS_STEAM_AUDIO is
# defined to 1 only when the verified files are present.
function(luminumbra_configure_steam_audio)
    add_library(luminumbra_steam_audio INTERFACE)
    if(NOT LUMINUMBRA_STEAM_AUDIO_ROOT)
        message(STATUS "Steam Audio: not configured, sounds are panned with a simple reverb")
        return()
    endif()

    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        message(FATAL_ERROR "The pinned Steam Audio binary is x86-64 only")
    elseif(WIN32)
        set(platform windows-x64)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(platform linux-x64)
    else()
        message(FATAL_ERROR "No pinned Steam Audio binary for ${CMAKE_SYSTEM_NAME}")
    endif()

    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LUMINUMBRA_STEAM_AUDIO_RECORD}")
    file(READ "${LUMINUMBRA_STEAM_AUDIO_RECORD}" record)
    foreach(list IN ITEMS libraries data)
        string(JSON count LENGTH "${record}" ${list})
        math(EXPR last "${count} - 1")
        foreach(index RANGE ${last})
            string(JSON obtained ERROR_VARIABLE none GET "${record}" ${list} ${index} obtained)
            if(NOT obtained STREQUAL "release")
                continue()
            endif()
            foreach(section IN ITEMS any ${platform})
                string(JSON files ERROR_VARIABLE missing LENGTH "${record}" ${list} ${index} platforms ${section})
                if(missing)
                    continue()
                endif()
                math(EXPR last_file "${files} - 1")
                foreach(file_index RANGE ${last_file})
                    string(JSON name MEMBER "${record}" ${list} ${index} platforms ${section} ${file_index})
                    string(JSON expected GET "${record}" ${list} ${index} platforms ${section} "${name}" sha256)
                    set(path "${LUMINUMBRA_STEAM_AUDIO_ROOT}/${name}")
                    if(NOT EXISTS "${path}")
                        message(FATAL_ERROR "Steam Audio: ${path} is missing. "
                            "Run tools/audio/stage_steam_audio.py, or clear LUMINUMBRA_STEAM_AUDIO_ROOT.")
                    endif()
                    file(SHA256 "${path}" actual)
                    if(NOT actual STREQUAL expected)
                        message(FATAL_ERROR "Steam Audio: ${path} does not match its recorded sha256")
                    endif()
                endforeach()
            endforeach()
        endforeach()
    endforeach()

    add_library(luminumbra_phonon SHARED IMPORTED GLOBAL)
    if(WIN32)
        set_target_properties(luminumbra_phonon PROPERTIES
            IMPORTED_LOCATION "${LUMINUMBRA_STEAM_AUDIO_ROOT}/bin/phonon.dll"
            IMPORTED_IMPLIB "${LUMINUMBRA_STEAM_AUDIO_ROOT}/lib/phonon.lib")
    else()
        set_target_properties(luminumbra_phonon PROPERTIES
            IMPORTED_LOCATION "${LUMINUMBRA_STEAM_AUDIO_ROOT}/lib/libphonon.so"
            IMPORTED_SONAME libphonon.so)
    endif()
    target_include_directories(luminumbra_steam_audio SYSTEM INTERFACE "${LUMINUMBRA_STEAM_AUDIO_ROOT}/include")
    target_link_libraries(luminumbra_steam_audio INTERFACE luminumbra_phonon)
    target_compile_definitions(luminumbra_steam_audio INTERFACE LUMINUMBRA_HAS_STEAM_AUDIO=1)
    message(STATUS "Steam Audio: verified ${platform} files at ${LUMINUMBRA_STEAM_AUDIO_ROOT}")
endfunction()

# Puts the library, the filters and their notices beside an executable.
function(luminumbra_deploy_steam_audio target)
    if(NOT TARGET luminumbra_phonon)
        return()
    endif()
    if(NOT WIN32)
        set_property(TARGET ${target} APPEND PROPERTY BUILD_RPATH "$ORIGIN")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:luminumbra_phonon>" "$<TARGET_FILE_DIR:${target}>"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${target}>/steam-audio"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${LUMINUMBRA_STEAM_AUDIO_ROOT}/hrtf/sadie_ii_d1_48k.sofa" "$<TARGET_FILE_DIR:${target}>/steam-audio"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${LUMINUMBRA_STEAM_AUDIO_ROOT}/notices" "$<TARGET_FILE_DIR:${target}>/steam-audio/notices"
        VERBATIM)
endfunction()
