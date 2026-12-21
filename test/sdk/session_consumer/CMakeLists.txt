cmake_minimum_required(VERSION 3.20)
project(InstalledSessionConsumer LANGUAGES CXX)

set(CMAKE_FIND_USE_PACKAGE_REGISTRY FALSE)
set(CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY FALSE)
find_package(Luminumbra CONFIG REQUIRED COMPONENTS SessionHost)

get_target_property(imported Luminumbra::SessionHost IMPORTED)
get_target_property(links Luminumbra::SessionHost INTERFACE_LINK_LIBRARIES)
get_target_property(includes Luminumbra::SessionHost INTERFACE_INCLUDE_DIRECTORIES)
if(NOT imported OR links OR NOT includes STREQUAL "${CMAKE_PREFIX_PATH}/include"
        OR NOT Luminumbra_SESSION_ROOT STREQUAL "${CMAKE_PREFIX_PATH}/share/luminumbra")
    message(FATAL_ERROR "Unexpected session host dependencies: ${links}, ${includes}")
endif()

add_executable(session_consumer main.cpp)
target_link_libraries(session_consumer PRIVATE Luminumbra::SessionHost)
if(WIN32)
    add_custom_command(TARGET session_consumer POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Luminumbra::SessionHost>"
            "$<TARGET_FILE_DIR:session_consumer>" VERBATIM)
endif()
enable_testing()
add_test(NAME SessionRoundTrip COMMAND session_consumer "${Luminumbra_SESSION_ROOT}")
