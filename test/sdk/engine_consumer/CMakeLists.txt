cmake_minimum_required(VERSION 3.20)
project(InstalledEngineConsumer LANGUAGES CXX)

set(CMAKE_FIND_USE_PACKAGE_REGISTRY FALSE)
set(CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY FALSE)
find_package(Luminumbra CONFIG REQUIRED COMPONENTS EngineHost)

get_target_property(imported Luminumbra::EngineHost IMPORTED)
get_target_property(links Luminumbra::EngineHost INTERFACE_LINK_LIBRARIES)
get_target_property(includes Luminumbra::EngineHost INTERFACE_INCLUDE_DIRECTORIES)
if(NOT imported OR links OR NOT includes STREQUAL "${CMAKE_PREFIX_PATH}/include"
        OR NOT Luminumbra_ENGINE_ROOT STREQUAL "${CMAKE_PREFIX_PATH}/share/luminumbra/engine")
    message(FATAL_ERROR "Unexpected engine host dependencies: ${links}, ${includes}")
endif()

# The installed-package test copies the engine's own headless program here.
add_executable(engine_consumer HeadlessHost.cpp)
target_link_libraries(engine_consumer PRIVATE Luminumbra::EngineHost)
if(WIN32)
    add_custom_command(TARGET engine_consumer POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Luminumbra::EngineHost>"
            "$<TARGET_FILE_DIR:engine_consumer>" VERBATIM)
endif()
