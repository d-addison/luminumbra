# The public Microsoft.GameInput 4.1.327 package includes the MIT loader source.
# Build it with the client's toolchain (the prebuilt .lib uses the MSVC runtime).
# This resolves GameInput at startup, without an import dependency on its DLL.
set(LUMINUMBRA_GAMEINPUT_ROOT "" CACHE PATH "Extracted Microsoft.GameInput 4.1.327 NuGet package")

function(luminumbra_configure_gameinput)
    set(headers "${LUMINUMBRA_GAMEINPUT_ROOT}/native/include")
    set(loader "${LUMINUMBRA_GAMEINPUT_ROOT}/native/src/GameInput.cpp")
    set(guidance "Set LUMINUMBRA_GAMEINPUT_ROOT to the extracted Microsoft.GameInput 4.1.327 NuGet package")
    if(NOT LUMINUMBRA_GAMEINPUT_ROOT OR NOT EXISTS "${headers}/v4/GameInput.h" OR NOT EXISTS "${loader}")
        message(FATAL_ERROR "Missing GameInput v4 header or loader source. ${guidance}")
    endif()
    file(SHA256 "${headers}/v4/GameInput.h" header_hash)
    file(SHA256 "${loader}" loader_hash)
    if(NOT header_hash STREQUAL "09b43db68763d29cacbfedcd4674ed7ef443ed2380a0bf20b2c8b452545d49a0"
       OR NOT loader_hash STREQUAL "ca5579b2c6b36c52049f72ce69695d7bc71dc4755787b20acec5fe226209bf72")
        message(FATAL_ERROR "Unexpected GameInput header or loader source. ${guidance}")
    endif()

    add_library(luminumbra_gameinput STATIC EXCLUDE_FROM_ALL "${loader}")
    target_include_directories(luminumbra_gameinput SYSTEM INTERFACE "${headers}")
    target_compile_definitions(luminumbra_gameinput INTERFACE LUMINUMBRA_ENABLE_GAMEINPUT=1)
endfunction()

luminumbra_configure_gameinput()
