# Standalone build of the acoustics subset and its probes, for the four-toolchain
# qualification workflow (#2433). It skips the engine's other dependencies, so it
# does not stand in for an engine build.
cmake_minimum_required(VERSION 3.24)
project(luminumbra_audio_qualification LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
include("${ROOT}/cmake/performance_manifest.cmake")

file(READ "${ROOT}/tools/ci/deps-lock.json" lock)
string(JSON gtest_repository GET "${lock}" dependencies googletest repository)
string(JSON gtest_revision GET "${lock}" dependencies googletest revision)
include(FetchContent)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(googletest
    GIT_REPOSITORY "${gtest_repository}"
    GIT_TAG "${gtest_revision}")
string(JSON glm_repository GET "${lock}" dependencies glm repository)
string(JSON glm_revision GET "${lock}" dependencies glm revision)
string(JSON json_repository GET "${lock}" dependencies nlohmann_json repository)
string(JSON json_revision GET "${lock}" dependencies nlohmann_json revision)
FetchContent_Declare(glm GIT_REPOSITORY "${glm_repository}" GIT_TAG "${glm_revision}")
FetchContent_Declare(nlohmann_json GIT_REPOSITORY "${json_repository}" GIT_TAG "${json_revision}")
FetchContent_MakeAvailable(googletest glm nlohmann_json)

add_library(steam_audio_reverb STATIC "${ROOT}/vendor/steam-audio/reverb_effect.cpp")
target_include_directories(steam_audio_reverb SYSTEM PUBLIC "${ROOT}/vendor")
add_library(luminumbra_reverb STATIC "${ROOT}/src/luminumbra_client/audio/DiffuseReverb.cpp")
target_include_directories(luminumbra_reverb PUBLIC "${ROOT}/src/luminumbra_client")
target_link_libraries(luminumbra_reverb PRIVATE steam_audio_reverb)

enable_testing()

add_executable(diffuse_reverb_test "${ROOT}/test/audio/diffuse_reverb_test.cpp")
target_include_directories(diffuse_reverb_test PRIVATE "${ROOT}/src")
target_compile_definitions(diffuse_reverb_test PRIVATE
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts/audio")
target_link_libraries(diffuse_reverb_test PRIVATE gtest_main luminumbra_reverb)
add_test(NAME DiffuseReverb COMMAND diffuse_reverb_test)

add_executable(diffuse_reverb_hygiene_test
    "${ROOT}/test/audio/diffuse_reverb_hygiene_test.cpp"
    "${ROOT}/test/support/AllocationScope.cpp")
target_link_libraries(diffuse_reverb_hygiene_test PRIVATE gtest_main luminumbra_reverb)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(diffuse_reverb_hygiene_test PRIVATE LUMINUMBRA_WRAP_AUDIO_CALLS)
    foreach(symbol malloc calloc realloc pthread_mutex_lock pthread_mutex_trylock)
        target_link_options(diffuse_reverb_hygiene_test PRIVATE "LINKER:--wrap=${symbol}")
    endforeach()
endif()
add_test(NAME DiffuseReverbHygiene COMMAND diffuse_reverb_hygiene_test)

# Head filters, terrain paths and traced reverb, with and without the pinned
# Steam Audio release (LUMINUMBRA_STEAM_AUDIO_ROOT).
if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
endif()
include("${ROOT}/cmake/steam-audio.cmake")
luminumbra_configure_steam_audio()
find_package(Threads REQUIRED)
foreach(variant IN ITEMS steam fallback)
    add_library(acoustic_space_${variant} STATIC
        "${ROOT}/src/luminumbra_client/audio/AcousticGrid.cpp"
        "${ROOT}/src/luminumbra_client/audio/AcousticMaterialTable.cpp"
        "${ROOT}/src/luminumbra_client/audio/AcousticPaths.cpp"
        "${ROOT}/src/luminumbra_client/audio/AcousticSpatializer.cpp"
        "${ROOT}/src/luminumbra_client/audio/SteamAudioBackend.cpp")
    target_include_directories(acoustic_space_${variant} PUBLIC
        "${ROOT}/include" "${ROOT}/src" "${ROOT}/src/luminumbra_client/audio")
    target_link_libraries(acoustic_space_${variant} PUBLIC
        glm::glm nlohmann_json::nlohmann_json luminumbra_reverb Threads::Threads ${CMAKE_DL_LIBS})
endforeach()
target_link_libraries(acoustic_space_steam PUBLIC luminumbra_steam_audio)
add_executable(acoustic_paths_test "${ROOT}/test/audio/acoustic_paths_test.cpp")
target_link_libraries(acoustic_paths_test PRIVATE acoustic_space_fallback)
add_executable(acoustic_spatializer_test "${ROOT}/test/audio/acoustic_spatializer_test.cpp")
target_link_libraries(acoustic_spatializer_test PRIVATE acoustic_space_steam)
luminumbra_deploy_steam_audio(acoustic_spatializer_test)
luminumbra_stamp_performance_executable(acoustic_spatializer_test)
add_executable(acoustic_spatializer_fallback_test "${ROOT}/test/audio/acoustic_spatializer_test.cpp")
target_link_libraries(acoustic_spatializer_fallback_test PRIVATE acoustic_space_fallback)
foreach(target IN ITEMS
        acoustic_paths_test acoustic_spatializer_test acoustic_spatializer_fallback_test)
    target_link_libraries(${target} PRIVATE gtest_main)
    target_compile_definitions(${target} PRIVATE
        LUMINUMBRA_ACOUSTIC_MATERIALS="${ROOT}/data/audio/acoustic_materials.json"
        LUMINUMBRA_TEST_HRTF="${LUMINUMBRA_STEAM_AUDIO_ROOT}/hrtf/sadie_ii_d1_48k.sofa")
    add_test(NAME ${target} COMMAND ${target})
endforeach()
