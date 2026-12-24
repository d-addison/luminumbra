# Standalone build of the acoustics subset and its probes, for the four-toolchain
# qualification workflow (#2433). It skips the engine's other dependencies, so it
# does not stand in for an engine build.
cmake_minimum_required(VERSION 3.24)
project(luminumbra_audio_qualification LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

file(READ "${ROOT}/tools/ci/deps-lock.json" lock)
string(JSON gtest_repository GET "${lock}" dependencies googletest repository)
string(JSON gtest_revision GET "${lock}" dependencies googletest revision)
include(FetchContent)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(googletest
    GIT_REPOSITORY "${gtest_repository}"
    GIT_TAG "${gtest_revision}")
FetchContent_MakeAvailable(googletest)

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
