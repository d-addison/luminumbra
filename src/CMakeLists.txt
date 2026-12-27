# src/CMakeLists.txt

luminumbra_baseline_startup("${CMAKE_CURRENT_SOURCE_DIR}/startup/RuntimeEntry.cpp")

# --- Common Library (Core Engine Logic) ---
add_subdirectory(luminumbra_common)

# Shared device-free DSP for both the client and offline renders.
add_library(steam_audio_reverb STATIC ../vendor/steam-audio/reverb_effect.cpp)
target_include_directories(steam_audio_reverb SYSTEM PUBLIC ../vendor)
add_library(luminumbra_reverb STATIC luminumbra_client/audio/DiffuseReverb.cpp)
target_include_directories(luminumbra_reverb PUBLIC luminumbra_client)
target_link_libraries(luminumbra_reverb PRIVATE steam_audio_reverb)
luminumbra_configure_first_party_target(luminumbra_reverb)
luminumbra_pin_fp_determinism(luminumbra_reverb)
luminumbra_pin_fp_determinism(steam_audio_reverb)

# Shared audio engine, mixer and acoustics for both the client and headless tests.
add_library(luminumbra_audio STATIC
    luminumbra_client/audio/AcousticGrid.cpp
    luminumbra_client/audio/AcousticMaterialTable.cpp
    luminumbra_client/audio/AcousticOcclusion.cpp
    luminumbra_client/audio/AcousticPaths.cpp
    luminumbra_client/audio/AcousticSpatializer.cpp
    luminumbra_client/audio/AcousticTerrain.cpp
    luminumbra_client/audio/AudioDeviceRecovery.cpp
    luminumbra_client/audio/AudioManagerFactory.cpp
    luminumbra_client/audio/AudioOutput.cpp
    luminumbra_client/audio/AudioSpatialCluster.cpp
    luminumbra_client/audio/MiniaudioManager.cpp
    luminumbra_client/audio/MiniaudioOutputDevice.cpp
    luminumbra_client/audio/SoundClips.cpp
    luminumbra_client/audio/SoundEvents.cpp
    luminumbra_client/audio/SoundFileDecoder.cpp
    luminumbra_client/audio/SoundMixer.cpp
    luminumbra_client/audio/SteamAudioBackend.cpp
    luminumbra_client/audio/ThunderPropagation.cpp
)
target_include_directories(luminumbra_audio PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/luminumbra_client
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(luminumbra_audio PUBLIC
    luminumbra_engine
    luminumbra_reverb
    luminumbra_steam_audio
    miniaudio
    nlohmann_json
    glm
    spdlog
    ${CMAKE_DL_LIBS}
)
luminumbra_configure_first_party_target(luminumbra_audio)

# --- Client Library (Rendering, UI, Input) ---
# The shared manifest includes the developer registry and widget adapters in every
# client build configuration, including Release and the QA client.
include("${CMAKE_CURRENT_LIST_DIR}/luminumbra_client/sources.cmake")

add_library(luminumbra_rhi_startup STATIC ${CLIENT_RHI_STARTUP_SOURCES})
luminumbra_configure_first_party_target(luminumbra_rhi_startup)
if(LUMINUMBRA_ENABLE_DILIGENT)
    target_compile_definitions(luminumbra_rhi_startup PRIVATE LUMINUMBRA_VULKAN_CLIENT)
endif()

add_library(luminumbra_rhi_vulkan_rules STATIC ${CLIENT_RHI_VULKAN_RULES_SOURCES})
target_include_directories(luminumbra_rhi_vulkan_rules PUBLIC
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/luminumbra_client
    ${CMAKE_CURRENT_SOURCE_DIR}/luminumbra_common
)
target_link_libraries(luminumbra_rhi_vulkan_rules PUBLIC entt glm)

# The renderer, audio, input and UI. This target links the engine only; the boundary
# check refuses a game include, source or link here.
add_library(luminumbra_client_engine OBJECT
    ${CLIENT_ENGINE_SOURCES}
    ${CLIENT_VENDOR_SOURCES}
)

# Bake only the finish defaults into the client. Packaged games do not need Blender tools.
set(_finish_file "${CMAKE_CURRENT_SOURCE_DIR}/../tools/blender/kit_finish.json")
# tools/CMakeLists.txt already registers this file as a configure dependency.
file(READ "${_finish_file}" _finish_contract)
foreach(_finish IN ITEMS matte_dielectric painted_worn_metal glass)
    string(JSON _retention GET "${_finish_contract}" water_retention "${_finish}")
    set_property(SOURCE luminumbra_client/rendering/RenderPipeline.cpp APPEND PROPERTY
        COMPILE_DEFINITIONS "LUMINUMBRA_RETENTION_${_finish}=${_retention}")
endforeach()

# Set up include directories for the client
target_include_directories(luminumbra_client_engine PUBLIC
    # The client's own root directory
    ${CMAKE_CURRENT_SOURCE_DIR}/luminumbra_client

    # The 'src' directory, which is the root for includes like "luminumbra_common/..."
    ${CMAKE_CURRENT_SOURCE_DIR}

)
target_include_directories(luminumbra_client_engine SYSTEM PUBLIC
    # vendor root, for single-header vendor libs included as "<lib>/<header>.h"
    # (e.g. renderdoc/renderdoc_app.h -- the  in-app capture API).
    ${CMAKE_SOURCE_DIR}/vendor
)

target_link_libraries(luminumbra_client_engine PUBLIC
    luminumbra_matlib
    meshoptimizer
    luminumbra_engine
    # Empty in default builds; profiling builds opt in through the interface.
    luminumbra_profiler
    rmlui
    glfw
    miniaudio
    soil2
    glad
    Jolt::Jolt
    spdlog
    glm
    nlohmann_json
    imgui
    stb_headers
    PRIVATE
    luminumbra_rhi_startup
    luminumbra_audio
    luminumbra_reverb
    luminumbra_steam_audio
    kit_texture
    lod_deviation
)

if(WIN32)
    # SteadyFrameTiming pairs the coarse fallback's timer-resolution request.
    target_link_libraries(luminumbra_client_engine PUBLIC winmm)
endif()

if(LUMINUMBRA_ENABLE_GAMEINPUT)
    target_sources(luminumbra_client_engine PRIVATE luminumbra_client/input/GameInputGamepadBackend.cpp)
    target_link_libraries(luminumbra_client_engine PRIVATE luminumbra_gameinput)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/luminumbra_server/sources.cmake")

if(NOT LUMINUMBRA_ENGINE_ONLY)
# A world that several players share. It has no graphics, like everything in luminumbra_server.
add_library(luminumbra_session_world STATIC
    ${SESSION_WORLD_SOURCES}
)
target_include_directories(luminumbra_session_world PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(luminumbra_session_world PUBLIC luminumbra_common)
luminumbra_configure_first_party_target(luminumbra_session_world)

# The composed client: the engine objects above plus the game's presentation.
add_library(luminumbra_client STATIC
    ${CLIENT_GAME_SOURCES}
    ${CLIENT_ENGINE_OBJECTS}
)
target_link_libraries(luminumbra_client PUBLIC
    luminumbra_client_engine
    luminumbra_session_world
    luminumbra_common
)
endif()

# The Vulkan backend of the client. OpenGL stays the default; LUMIN_RHI=vulkan selects this.
if(LUMINUMBRA_ENABLE_DILIGENT)
    add_library(luminumbra_rhi_vulkan STATIC ${CLIENT_RHI_VULKAN_SOURCES})
    target_include_directories(luminumbra_rhi_vulkan SYSTEM PUBLIC
        "${diligentcore_SOURCE_DIR}/Common/interface"
        "${diligentcore_SOURCE_DIR}/Platforms/interface"
        "${diligentcore_SOURCE_DIR}/Platforms/Basic/interface"
        "${diligentcore_SOURCE_DIR}/Graphics/GraphicsAccessories/interface"
    )
    target_link_libraries(luminumbra_rhi_vulkan PUBLIC
        luminumbra_rhi_vulkan_rules
        luminumbra_client
        Diligent-GraphicsEngineVk-static
        Vulkan::Headers
        volk::volk_headers
    )
endif()

# The renderer without a game. Linking the object libraries places every engine object in
# this program, used or not, so a leaked game reference is an undefined symbol at link time.
add_executable(luminumbra_engine_graphical
    luminumbra_engine_host/GraphicalHost.cpp
    luminumbra_common/persistence/EngineOnlyAuthority.cpp
    luminumbra_common/world/EngineOnlySession.cpp
    ${CLIENT_ENGINE_OBJECTS}
    $<TARGET_OBJECTS:luminumbra_monocypher>
)
target_link_libraries(luminumbra_engine_graphical PRIVATE luminumbra_client_engine luminumbra_engine)

if(NOT LUMINUMBRA_ENGINE_ONLY)
# --- Client QA Library (RuntimeScenarioHarness) ---
# The QA scenario harness (the gate/scenario driver behind
# `luminumbra_client_qa_app --scenario <name>`) lives in its own static library
# so interactive-client code and QA-harness code stop sharing one target. It
# links luminumbra_client PUBLIC for the include dirs + engine/render
# dependencies. The dependency is strictly one-way: the harness drives
# RenderPipeline/GameSession from luminumbra_client, while the helpers the
# client once pulled back out of the harness (WritePixelBufferPpm,
# FoliageSurfaceQuery, the GL debug counters) now live in luminumbra_client
# itself (rendering/PixelIo, rendering/FoliageSurface,
# core/RuntimeScenarioConfig), so no client TU references a harness symbol.
add_library(luminumbra_client_qa STATIC
    ${CLIENT_QA_SOURCES}
)

target_link_libraries(luminumbra_client_qa PUBLIC
    luminumbra_client
)
endif()

# --- Headless Server Executable ---
# Simulation authority only: links luminumbra_common and NOTHING client-side
# (no OpenGL, GLFW, miniaudio, imgui, RmlUi). The ServerHeadlessHygiene ctest
# and the HeadlessServerTick validator mode enforce the include boundary.
# The server modes that start no game session. This target links the engine only;
# the boundary check refuses a game include, source or link here.
add_library(luminumbra_server_engine OBJECT
    ${SERVER_ENGINE_SOURCES}
)
target_include_directories(luminumbra_server_engine PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(luminumbra_server_engine PUBLIC luminumbra_engine PRIVATE luminumbra_profiler)
luminumbra_configure_first_party_target(luminumbra_server_engine)

if(NOT LUMINUMBRA_ENGINE_ONLY)
add_executable(luminumbra_server_app
    ${SERVER_APP_SOURCES}
)

target_include_directories(luminumbra_server_app PRIVATE
    # The 'src' directory, the root for includes like "luminumbra_common/...".
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(luminumbra_server_app PRIVATE
    luminumbra_server_engine
    luminumbra_session_world
    luminumbra_common
    # Tracy seam: empty INTERFACE when LUMINUMBRA_ENABLE_TRACY=OFF (default) -> zero
    # effect, byte-identical --smoke. Carries the define + TracyClient when ON.
    luminumbra_profiler
)

# First-party hygiene (warnings-as-errors per the build preset).
luminumbra_configure_first_party_target(luminumbra_server_app)

# --- Client Executables ---
# Compile the main body once. Each executable keeps the baseline startup wrapper
# and selects scenario availability through its linked factory implementation.
add_library(luminumbra_client_main OBJECT
    ${CLIENT_APP_SOURCES}
)
target_link_libraries(luminumbra_client_main PUBLIC luminumbra_client)
if(LUMINUMBRA_ENABLE_DILIGENT)
    target_compile_definitions(luminumbra_client_main PRIVATE LUMINUMBRA_VULKAN_CLIENT)
    target_link_libraries(luminumbra_client_main PUBLIC luminumbra_rhi_vulkan)
endif()

# Shipping links the unavailable factory; QA links the scenario harness factory.
add_library(luminumbra_client_shipping STATIC
    ${CLIENT_SHIPPING_SOURCES}
)
target_link_libraries(luminumbra_client_shipping PUBLIC luminumbra_client)

add_executable(luminumbra_client_app
    ${CLIENT_ENTRY_SOURCES}
)

target_link_libraries(luminumbra_client_app PRIVATE
    luminumbra_client_main
    luminumbra_client_shipping
)

add_executable(luminumbra_client_qa_app
    ${CLIENT_ENTRY_SOURCES}
)

target_link_libraries(luminumbra_client_qa_app PRIVATE
    luminumbra_client_main
    luminumbra_client_qa
    luminumbra_client
)

# Link OpenGL (both client executables)
foreach(CLIENT_EXE_TARGET IN ITEMS luminumbra_client_app luminumbra_client_qa_app)
    luminumbra_deploy_steam_audio(${CLIENT_EXE_TARGET})
    if(WIN32)
        target_link_libraries(${CLIENT_EXE_TARGET} PRIVATE opengl32 DbgHelp Psapi)
    elseif(APPLE)
        find_package(OpenGL REQUIRED)
        target_link_libraries(${CLIENT_EXE_TARGET} PRIVATE ${OPENGL_LIBRARIES})
    else()
        find_package(OpenGL REQUIRED)
        target_link_libraries(${CLIENT_EXE_TARGET} PRIVATE OpenGL::GL)
    endif()
endforeach()

# One target owns the shared runtime directory; applications only verify imports.
if(LUMINUMBRA_ENABLE_GNS OR LUMINUMBRA_ENABLE_STEAM)
    include("${CMAKE_SOURCE_DIR}/cmake/networking_runtime.cmake")
    luminumbra_stage_networking_runtime(
        luminumbra_server_app luminumbra_client_app luminumbra_client_qa_app)
endif()
endif()
