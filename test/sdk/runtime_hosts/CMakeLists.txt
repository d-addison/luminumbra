cmake_minimum_required(VERSION 3.20)
project(InstalledRuntimeHosts LANGUAGES CXX)

set(CMAKE_FIND_USE_PACKAGE_REGISTRY FALSE)
set(CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY FALSE)
find_package(Luminumbra CONFIG REQUIRED COMPONENTS Runtime SimulationClock Commands Fields)

# Check the exported graph as seen by a consumer, including any changes
# applied by the package configuration after importing the targets.
foreach(component IN ITEMS Runtime SimulationClock Commands Fields)
    set(target Luminumbra::${component})
    get_target_property(imported ${target} IMPORTED)
    get_target_property(type ${target} TYPE)
    get_target_property(links ${target} INTERFACE_LINK_LIBRARIES)
    get_target_property(includes ${target} INTERFACE_INCLUDE_DIRECTORIES)
    if(NOT imported OR NOT type STREQUAL "STATIC_LIBRARY" OR includes
            OR NOT links STREQUAL "Luminumbra::ModuleContracts")
        message(FATAL_ERROR "Unexpected imported runtime dependencies on ${target}: ${links}, ${includes}")
    endif()
endforeach()

add_executable(headless headless.cpp)
target_link_libraries(headless PRIVATE Luminumbra::Runtime Luminumbra::SimulationClock Luminumbra::Commands Luminumbra::Fields)

option(BUILD_GRAPHICAL_HOST "Build the X11 display host" ON)
if(BUILD_GRAPHICAL_HOST)
    find_package(X11 REQUIRED)
    add_executable(graphical graphical.cpp)
    target_link_libraries(graphical PRIVATE Luminumbra::Runtime Luminumbra::SimulationClock X11::X11)
endif()
