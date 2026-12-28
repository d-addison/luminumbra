# Include the list of source files for this library.
include("${CMAKE_CURRENT_LIST_DIR}/sources.cmake")

# Discovery is shared by the engine, standalone directory and headless tests.
add_library(luminumbra_discovery STATIC
    net/ServerDiscovery.cpp
    net/DirectoryService.cpp
    net/DirectoryExchange.cpp
    net/DiscoveryHost.cpp
    net/DiscoverySocket.cpp
    net/ServerBrowser.cpp
)
target_include_directories(luminumbra_discovery PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
set_target_properties(luminumbra_discovery PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(WIN32)
    target_link_libraries(luminumbra_discovery PUBLIC ws2_32)
endif()
luminumbra_configure_first_party_target(luminumbra_discovery)

add_executable(luminumbra_directory net/DirectoryMain.cpp)
target_link_libraries(luminumbra_directory PRIVATE luminumbra_discovery)
luminumbra_configure_first_party_target(luminumbra_directory)

# Path containment and SHA-256 digests shared by the engine and standalone format libraries.
add_library(luminumbra_file_support STATIC
    authoring/PrefabDigest.cpp
    core/FilesystemPath.cpp
)
target_include_directories(luminumbra_file_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
set_target_properties(luminumbra_file_support PROPERTIES POSITION_INDEPENDENT_CODE ON)
luminumbra_configure_first_party_target(luminumbra_file_support)
luminumbra_pin_fp_determinism(luminumbra_file_support)

# Ed25519 for mod package signatures and returning players; see vendor/monocypher/README.md.
set(_monocypher "${CMAKE_SOURCE_DIR}/vendor/monocypher")
add_library(luminumbra_monocypher OBJECT
    "${_monocypher}/monocypher.c" "${_monocypher}/monocypher-ed25519.c")
target_include_directories(luminumbra_monocypher SYSTEM PUBLIC "${_monocypher}")
set_target_properties(luminumbra_monocypher PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The engine compiles once, as objects. The composed archive and the engine-only
# host hold the same object files, so neither can drift from the other.
add_library(luminumbra_engine OBJECT ${COMMON_ENGINE_SOURCES})
set_target_properties(luminumbra_engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
set_property(SOURCE mods/ModSignature.cpp net/SessionLink.cpp net/SessionProof.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${_monocypher}")
# Composed hosts use the same implementations that standalone hosts import.
target_link_libraries(luminumbra_engine PRIVATE
    Luminumbra::Runtime Luminumbra::SimulationClock Luminumbra::Commands Luminumbra::Fields)

if(NOT LUMINUMBRA_ENGINE_ONLY)
# Engine plus game policy: what the client, the server, tools and tests link.
# Object files do not travel through a second library, so both users name monocypher's.
add_library(luminumbra_common STATIC ${COMMON_GAME_SOURCES}
    $<TARGET_OBJECTS:luminumbra_monocypher>)
set_target_properties(luminumbra_common PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(luminumbra_common PUBLIC luminumbra_engine)
target_link_libraries(luminumbra_common PRIVATE
    Luminumbra::Runtime Luminumbra::SimulationClock Luminumbra::Commands Luminumbra::Fields)
endif()

# Engine without a game. Linking the object library places every engine object in this
# program, used or not, so a leaked game reference is an undefined symbol at link time.
add_executable(luminumbra_engine_headless
    "${CMAKE_SOURCE_DIR}/src/luminumbra_engine_host/HeadlessHost.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_engine_host/EngineHost.cpp"
    ${COMMON_ENGINE_ONLY_SOURCES}
    $<TARGET_OBJECTS:luminumbra_monocypher>)
target_include_directories(luminumbra_engine_headless PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(luminumbra_engine_headless PRIVATE luminumbra_engine)
target_compile_definitions(luminumbra_engine_headless PRIVATE LUMINUMBRA_ENGINE_HOST_BUILD)

# The same host as an SDK component. Its dependencies stay inside the shared library, so
# a consumer needs only the package and one header.
add_library(luminumbra_engine_host SHARED
    "${CMAKE_SOURCE_DIR}/src/luminumbra_engine_host/EngineHost.cpp"
    ${COMMON_ENGINE_ONLY_SOURCES}
    $<TARGET_OBJECTS:luminumbra_monocypher>)
add_library(Luminumbra::EngineHost ALIAS luminumbra_engine_host)
set_target_properties(luminumbra_engine_host PROPERTIES EXPORT_NAME EngineHost
    DEFINE_SYMBOL LUMINUMBRA_ENGINE_HOST_BUILD)
target_compile_features(luminumbra_engine_host PUBLIC cxx_std_20)
target_link_libraries(luminumbra_engine_host PRIVATE luminumbra_engine)
# The shared hosts (this one and the game's session host) hold these static libraries.
foreach(dependency IN ITEMS Jolt Luau.VM Luau.Compiler Luau.Common Luau.Ast Luau.Bytecode
                            spdlog lz4_static FastNoise TracyClient)
    if(TARGET ${dependency})
        get_target_property(kind ${dependency} TYPE)
        if(kind STREQUAL "STATIC_LIBRARY")
            set_property(TARGET ${dependency} PROPERTY POSITION_INDEPENDENT_CODE ON)
        endif()
    endif()
endforeach()
target_include_directories(luminumbra_engine_host PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_include_directories(luminumbra_engine_host PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>" "$<INSTALL_INTERFACE:include>")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Engine objects link directly, so --exclude-libs cannot hide them.
    set(_engine_exports "${CMAKE_SOURCE_DIR}/src/luminumbra_engine_host/exports.map")
    target_link_options(luminumbra_engine_host PRIVATE "LINKER:--version-script=${_engine_exports}")
    set_property(TARGET luminumbra_engine_host APPEND PROPERTY LINK_DEPENDS "${_engine_exports}")
endif()
set(_engine_header "include/luminumbra/engine/EngineHost.h")
configure_file("${CMAKE_SOURCE_DIR}/${_engine_header}" "${CMAKE_CURRENT_BINARY_DIR}/${_engine_header}"
    COPYONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${_engine_header}" DESTINATION include/luminumbra/engine
    COMPONENT SDK)
install(TARGETS luminumbra_engine_host EXPORT LuminumbraTargets
    LIBRARY DESTINATION lib COMPONENT SDK
    RUNTIME DESTINATION bin COMPONENT SDK
    ARCHIVE DESTINATION lib COMPONENT SDK)
install(DIRECTORY "${CMAKE_SOURCE_DIR}/src/luminumbra_engine_host/content/"
    DESTINATION share/luminumbra/engine COMPONENT SDK)

# config-schema drift gate (compile/CI). SystemConfig.h/.cpp GENERATE the
# SysKey/SysParam enums + kKeys/kParams registries by expanding the X-macro tables in
# core/SystemConfigRegistry.gen.h, whose single authored home is core/ConfigSchema.json. If the
# committed generated header is stale vs the schema (someone edited the schema but forgot to
# re-emit), the compiled registry would silently drift. `config_codegen.py --check` proves the
# header is byte-fresh; run it at configure time and HARD-FAIL on drift. ConfigSchema.json and the
# generated header are registered as configure dependencies so editing either re-triggers the
# check. Skipped (with a warning, never a hard fail) when no Python interpreter is available, so
# the engine still builds on a Python-less box; the engine-frontier gate also enforces --check.
set(_config_schema "${CMAKE_CURRENT_SOURCE_DIR}/core/ConfigSchema.json")
set(_config_gen_header "${CMAKE_CURRENT_SOURCE_DIR}/core/SystemConfigRegistry.gen.h")
set(_config_codegen "${CMAKE_SOURCE_DIR}/tools/config_codegen.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_config_schema}" "${_config_gen_header}" "${_config_codegen}")
find_package(Python3 COMPONENTS Interpreter QUIET)
set(_config_python "")
if(Python3_FOUND)
    set(_config_python "${Python3_EXECUTABLE}")
else()
    foreach(_pyname python python3 py)
        find_program(_config_py_${_pyname} ${_pyname})
        if(_config_py_${_pyname})
            set(_config_python "${_config_py_${_pyname}}")
            break()
        endif()
    endforeach()
endif()
if(_config_python)
    execute_process(
        COMMAND "${_config_python}" "${_config_codegen}" --check
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        RESULT_VARIABLE _config_check_rc
        OUTPUT_VARIABLE _config_check_out
        ERROR_VARIABLE _config_check_err)
    if(NOT _config_check_rc EQUAL 0)
        message(FATAL_ERROR
            "SystemConfig schema drift (config_codegen.py --check failed):\n"
            "${_config_check_out}${_config_check_err}\n"
            "Edit core/ConfigSchema.json then regenerate: "
            "python tools/config_codegen.py --emit src/luminumbra_common/core/SystemConfigRegistry.gen.h")
    endif()
    message(STATUS "SystemConfig schema drift check passed (config_codegen.py --check) via ${_config_python}")
else()
    message(WARNING "No Python interpreter found: SystemConfig schema drift check (config_codegen.py --check) NOT run at configure time; the engine-frontier gate still enforces it.")
endif()

# GameSession.cpp drives the whole fixed-tick system roster, instantiating ~16 entt component
# storages in one TU. Under GCC 15 at -O0 that tips the compiler into EXTERNALIZING the inline
# std helpers entt's paged storage needs (std::__advance / ranges::iter_move on the page-pointer
# vectors), producing undefined references at link time. Compiling just this file at -O1 emits
# the needed inline helpers out-of-line. Determinism is preserved: -ffp-contract=off stays on
# (no FMA) and GCC does NOT reorder IEEE float ops without -ffast-math, so results are bit-
# identical to -O0; verified by the NetworkStateHash run==replay gate.
#
# T-transcendental: the opt level of THIS one TU is asymmetric with the rest
# of the (-O0 debug) library, which is exactly how FMA/opt drift sneaks in. The
# Test-SimOptLevelParity gate builds a second tree with LUMINUMBRA_SIM_O0_PARITY=ON
# (overriding this file to - -- a link-safe MORE-optimized level, since plain -O0
# reintroduces the vague-linkage link error above) and asserts the headless
# world_hash is identical, proving opt-level invariance.
option(LUMINUMBRA_SIM_O0_PARITY
       "Build GameSession.cpp at a GCC sim-parity opt level for world-hash invariance" OFF)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(LUMINUMBRA_SIM_O0_PARITY)
        # - (not -O0): -O0 reintroduces the entt vague-linkage undefined-reference link
        # error this override exists to dodge. - is link-safe and a STRONGER opt level
        # than the normal -O1, so world_hash parity across -O1 vs - is a stricter proof
        # of opt-level invariance than -O0 vs -O1 would have been.
        set_source_files_properties(world/GameSession.cpp PROPERTIES COMPILE_OPTIONS "-")
    else()
        set_source_files_properties(world/GameSession.cpp PROPERTIES COMPILE_OPTIONS "-O1")
    endif()
elseif(MSVC)
    # The same roster exceeds the default COFF section limit under MSVC (error C1128).
    set_source_files_properties(world/GameSession.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()

target_include_directories(luminumbra_engine PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/include"
)
target_include_directories(luminumbra_engine SYSTEM PUBLIC
    "${CMAKE_SOURCE_DIR}/vendor"
)

target_link_libraries(luminumbra_engine PUBLIC
    luminumbra_profiler
    luminumbra_discovery
    entt
    Jolt
    nlohmann_json
    Luau.VM
    Luau.Compiler
    spdlog
    lz4
    glm
    FastNoise
)

target_link_libraries(luminumbra_engine PUBLIC ${CMAKE_DL_LIBS})
target_link_libraries(luminumbra_engine PUBLIC luminumbra_file_support)

# the TcpTransport (net/LockstepSession.cpp) uses winsock2 under _WIN32; link
# ws2_32 where (and only where) the platform needs it. The gates/tests drive
# LoopbackTransport (no sockets), so this link is for the real loopback/LAN session path.
# bcrypt gives net/SessionProof.cpp its random bytes.
if(WIN32)
    target_link_libraries(luminumbra_engine PUBLIC ws2_32 bcrypt)
endif()

# The shared socket implementation uses one backend's headers and accessors.
# GNS serves local/LAN play; Steamworks serves Steam qualification.
option(LUMINUMBRA_ENABLE_GNS "Build the standalone GameNetworkingSockets UDP transport" OFF)
option(LUMINUMBRA_ENABLE_STEAM "Build the Steamworks ISteamNetworkingSockets transport" OFF)
if(LUMINUMBRA_ENABLE_GNS AND LUMINUMBRA_ENABLE_STEAM)
    message(FATAL_ERROR "Select either LUMINUMBRA_ENABLE_GNS or LUMINUMBRA_ENABLE_STEAM; dual-backend support is future work")
endif()

# Steamworks SDK transport (SteamNetworkingTransport -> ISteamNetworkingSockets:
# real UDP + reliability + encryption + SDR). OFF by default; the SDK is owner-provided
# and NOT redistributable (vendor/steamworks/ is gitignored). When ON, link steam_api64
# + expose the headers + define LUMINUMBRA_ENABLE_STEAM so the transport body compiles.
set(LUMINUMBRA_STEAM_SDK_DIR "${CMAKE_SOURCE_DIR}/vendor/steamworks/sdk" CACHE PATH "Steamworks SDK root")
if(LUMINUMBRA_ENABLE_STEAM)
    if(NOT EXISTS "${LUMINUMBRA_STEAM_SDK_DIR}/public/steam/steam_api.h")
        message(FATAL_ERROR "LUMINUMBRA_ENABLE_STEAM=ON but Steamworks SDK headers were not found at ${LUMINUMBRA_STEAM_SDK_DIR}")
    endif()
    target_include_directories(luminumbra_engine SYSTEM PUBLIC "${LUMINUMBRA_STEAM_SDK_DIR}/public")
    target_compile_definitions(luminumbra_engine PUBLIC LUMINUMBRA_ENABLE_STEAM)
    if(WIN32)
        set(_steam_implib "${LUMINUMBRA_STEAM_SDK_DIR}/redistributable_bin/win64/steam_api64.lib")
        set(_steam_dll "${LUMINUMBRA_STEAM_SDK_DIR}/redistributable_bin/win64/steam_api64.dll")
        foreach(_steam_file IN ITEMS "${_steam_implib}" "${_steam_dll}")
            if(NOT EXISTS "${_steam_file}" OR IS_DIRECTORY "${_steam_file}")
                message(FATAL_ERROR "LUMINUMBRA_ENABLE_STEAM=ON requires the Steamworks win64 import library and runtime DLL; missing file: ${_steam_file}")
            endif()
        endforeach()
        add_library(luminumbra_steam_api SHARED IMPORTED GLOBAL)
        set_target_properties(luminumbra_steam_api PROPERTIES
            IMPORTED_IMPLIB "${_steam_implib}"
            IMPORTED_LOCATION "${_steam_dll}")
        target_link_libraries(luminumbra_engine PUBLIC luminumbra_steam_api)
    elseif(UNIX AND NOT APPLE)
        # the linux64 redistributable is a shared object; the server loads it from
        # its own directory at runtime (mirror of the win64 steam_api64.dll copy).
        target_link_libraries(luminumbra_engine PUBLIC
            "${LUMINUMBRA_STEAM_SDK_DIR}/redistributable_bin/linux64/libsteam_api.so")
    else()
        message(FATAL_ERROR "LUMINUMBRA_ENABLE_STEAM=ON is wired for Windows and Linux only")
    endif()
    message(STATUS "Steamworks transport ENABLED (SDK: ${LUMINUMBRA_STEAM_SDK_DIR})")
endif()

# standalone GameNetworkingSockets transport (GnsTransport). Valve's
# open-source UDP networking, Steam-INDEPENDENT -- so two processes can connect on
# ONE machine (the Steam SDK can't, one-instance-per-app), which is exactly what
# local dev/testing needs. OFF by default (FetchContent + a multi-minute GNS build);
# when ON, fetch a PINNED GNS release, link the static lib, and define
# LUMINUMBRA_ENABLE_GNS so the transport body compiles. Both crypto selections
# default to OpenSSL without overriding an explicit cache choice.
# Requires protobuf + abseil + protoc on PATH (ucrt64 packages on Windows;
# libprotobuf-dev + libssl-dev on Linux).
# Function scope keeps package preferences and compatibility variables local
# to GNS, including its fetched subdirectory.
function(luminumbra_configure_gns)
    include(FetchContent)
    set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)
    set(protobuf_MODULE_COMPATIBLE TRUE)
    find_package(absl CONFIG REQUIRED)
    if(WIN32)
        find_package(Protobuf CONFIG REQUIRED)
    else()
        # Distribution protobuf packages used by the Linux compile probe may
        # ship only headers/libraries. Prefer CONFIG, with the module as fallback.
        find_package(Protobuf CONFIG QUIET)
        if(NOT Protobuf_FOUND)
            find_package(Protobuf MODULE REQUIRED)
        endif()
    endif()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    set(USE_CRYPTO OpenSSL CACHE STRING "Networking crypto backend")
    set(USE_CRYPTO25519 OpenSSL CACHE STRING "Networking Curve25519 backend")
    # These generic upstream options belong only to the fetched subdirectory.
    # CMP0077 keeps option() from replacing these normal variables with cache
    # entries, including when the dependency resets its policy version.
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(BUILD_STATIC_LIB ON)
    set(BUILD_SHARED_LIB OFF)
    set(BUILD_TESTS OFF)
    set(BUILD_EXAMPLES OFF)
    # Retain the existing prefixed controls alongside the upstream controls.
    set(GAMENETWORKINGSOCKETS_BUILD_TESTS OFF)
    set(GAMENETWORKINGSOCKETS_BUILD_EXAMPLES OFF)
    FetchContent_Declare(
        GameNetworkingSockets
        GIT_REPOSITORY https://github.com/ValveSoftware/GameNetworkingSockets.git
        # v1.6.0, pinned to the immutable commit (same discipline as the
        # SHA-pinned GitHub Actions): a moving `master` cannot silently change
        # what an enabled build links.
        GIT_TAG 2cb93a06350bb065db53abdb0d87cf297e0bfd34
    )
    FetchContent_MakeAvailable(GameNetworkingSockets)
    # Preserve protobuf's transitive absl links and PROTOBUF_USE_DLLS definition.
    target_link_libraries(GameNetworkingSockets_s PUBLIC protobuf::libprotobuf)
    target_link_libraries(luminumbra_engine PUBLIC GameNetworkingSockets_s)
    target_compile_definitions(luminumbra_engine PUBLIC LUMINUMBRA_ENABLE_GNS)
    if(WIN32)
        include("${CMAKE_SOURCE_DIR}/cmake/networking_runtime.cmake")
        luminumbra_collect_gns_runtime_search_dirs()
        if(MINGW)
            luminumbra_collect_gns_mingw_runtime()
        endif()
    endif()
    message(STATUS "Standalone GameNetworkingSockets transport ENABLED (v1.6.0 pinned)")
endfunction()

if(LUMINUMBRA_ENABLE_GNS)
    luminumbra_configure_gns()
endif()
