cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/engine_version.cmake")
    luminumbra_read_version()
    project(Luminumbra VERSION "${LUMINUMBRA_VERSION_NUMERIC}" LANGUAGES NONE)
    option(LUMINUMBRA_SDK_RUNTIME "Build the C++20 runtime and optional services" ON)
    if(LUMINUMBRA_SDK_RUNTIME)
        enable_language(CXX)
        option(LUMINUMBRA_SDK_SIMULATION_CLOCK "Provide fixed ticks and ordered events" ON)
        option(LUMINUMBRA_SDK_COMMANDS "Provide the local command registry" ON)
        option(LUMINUMBRA_SDK_FIELDS "Provide integer field grids" ON)
    endif()
else()
    # The composed engine consumes all services through luminumbra_common.
    set(LUMINUMBRA_SDK_RUNTIME ON)
    set(LUMINUMBRA_SDK_SIMULATION_CLOCK ON)
    set(LUMINUMBRA_SDK_COMMANDS ON)
    set(LUMINUMBRA_SDK_FIELDS ON)
endif()

get_filename_component(SDK_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(SDK_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/include")
# Stage only the public contracts, including for build-tree users.
foreach(header IN ITEMS abi/luminumbra_abi.h abi/body_feature.h body/Feature.h
                        rendering/LightAndEffectSubmissionQueue.h)
    configure_file("${SDK_ROOT}/include/luminumbra/${header}"
        "${SDK_INCLUDE_DIR}/luminumbra/${header}" COPYONLY)
endforeach()
foreach(header IN ITEMS AuthorityContributor.h ConfigRegistry.h ModuleRegistry.h PhaseScheduler.h)
    configure_file("${SDK_ROOT}/src/luminumbra_common/core/${header}"
        "${SDK_INCLUDE_DIR}/luminumbra/modules/${header}" COPYONLY)
endforeach()

add_library(luminumbra_abi INTERFACE)
add_library(Luminumbra::ABI ALIAS luminumbra_abi)
set_target_properties(luminumbra_abi PROPERTIES EXPORT_NAME ABI)
target_include_directories(luminumbra_abi INTERFACE
    "$<BUILD_INTERFACE:${SDK_INCLUDE_DIR}>" "$<INSTALL_INTERFACE:include>")

# C++ declarations and inline contracts only; runtime implementations are not
# linked by this target. Native shared-library boundaries use the C ABI target.
add_library(luminumbra_module_contracts INTERFACE)
add_library(Luminumbra::ModuleContracts ALIAS luminumbra_module_contracts)
set_target_properties(luminumbra_module_contracts PROPERTIES EXPORT_NAME ModuleContracts)
target_link_libraries(luminumbra_module_contracts INTERFACE luminumbra_abi)
target_compile_features(luminumbra_module_contracts INTERFACE cxx_std_20)

# Keep native plugins on the C ABI. These archives use the host C++ toolchain.
if(LUMINUMBRA_SDK_RUNTIME)
    set(core "${SDK_ROOT}/src/luminumbra_common/core")
    add_library(luminumbra_runtime STATIC
        "${core}/AuthorityContributor.cpp" "${core}/ConfigRegistry.cpp"
        "${core}/LifecycleGraph.cpp" "${core}/ModuleRegistry.cpp" "${core}/PhaseScheduler.cpp")
    add_library(Luminumbra::Runtime ALIAS luminumbra_runtime)
    set_target_properties(luminumbra_runtime PROPERTIES EXPORT_NAME Runtime)
    set(runtime_targets luminumbra_runtime)
    set(runtime_headers Behavior.h)

    if(LUMINUMBRA_SDK_SIMULATION_CLOCK)
        add_library(luminumbra_simulation_clock STATIC "${core}/SimulationClock.cpp")
        add_library(Luminumbra::SimulationClock ALIAS luminumbra_simulation_clock)
        set_target_properties(luminumbra_simulation_clock PROPERTIES EXPORT_NAME SimulationClock)
        list(APPEND runtime_targets luminumbra_simulation_clock)
        list(APPEND runtime_headers SimulationClock.h OrderedEventBus.h)
    endif()
    if(LUMINUMBRA_SDK_COMMANDS)
        add_library(luminumbra_commands STATIC "${core}/CommandRegistry.cpp")
        add_library(Luminumbra::Commands ALIAS luminumbra_commands)
        set_target_properties(luminumbra_commands PROPERTIES EXPORT_NAME Commands)
        list(APPEND runtime_targets luminumbra_commands)
        list(APPEND runtime_headers CommandRegistry.h)
    endif()
    if(LUMINUMBRA_SDK_FIELDS)
        add_library(luminumbra_fields STATIC "${core}/FieldService.cpp")
        add_library(Luminumbra::Fields ALIAS luminumbra_fields)
        set_target_properties(luminumbra_fields PROPERTIES EXPORT_NAME Fields)
        list(APPEND runtime_targets luminumbra_fields)
        list(APPEND runtime_headers FieldService.h)
    endif()

    foreach(target IN LISTS runtime_targets)
        set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)
        target_link_libraries(${target} PUBLIC luminumbra_module_contracts)
        # Match the composed build's FP contract, including inline clock operations.
        if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
            if(MSVC)
                target_compile_options(${target} PUBLIC /fp:precise)
            else()
                target_compile_options(${target} PUBLIC -ffp-contract=off)
            endif()
        endif()
        install(TARGETS ${target} EXPORT LuminumbraTargets ARCHIVE DESTINATION lib COMPONENT SDK)
    endforeach()

    foreach(header IN LISTS runtime_headers)
        configure_file("${core}/${header}" "${SDK_INCLUDE_DIR}/luminumbra/core/${header}" COPYONLY)
        install(FILES "${SDK_INCLUDE_DIR}/luminumbra/core/${header}"
            DESTINATION include/luminumbra/core COMPONENT SDK)
    endforeach()
else()
    set(sdk_version_options ARCH_INDEPENDENT)
endif()

# The source contract audits this directory, including inactive branches.
# Also reject changes made later by other directories of the composed build.
function(luminumbra_sdk_dependencies mode)
    get_property(targets DIRECTORY "${CMAKE_CURRENT_FUNCTION_LIST_DIR}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
        foreach(property IN ITEMS SOURCES INTERFACE_SOURCES LINK_LIBRARIES INTERFACE_LINK_LIBRARIES
                                  INCLUDE_DIRECTORIES INTERFACE_INCLUDE_DIRECTORIES)
            get_property(actual TARGET ${target} PROPERTY ${property})
            if(mode STREQUAL "record")
                set_property(TARGET ${target} PROPERTY SDK_${property} "${actual}")
            else()
                get_property(expected TARGET ${target} PROPERTY SDK_${property})
                if(NOT "${actual}" STREQUAL "${expected}")
                    message(FATAL_ERROR "External SDK dependency on ${target} (${property}): ${actual}")
                endif()
            endif()
        endforeach()
    endforeach()
endfunction()
luminumbra_sdk_dependencies(record)
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL luminumbra_sdk_dependencies check)

install(TARGETS luminumbra_abi luminumbra_module_contracts EXPORT LuminumbraTargets
    COMPONENT SDK)
install(EXPORT LuminumbraTargets NAMESPACE Luminumbra::
    DESTINATION lib/cmake/Luminumbra COMPONENT SDK)
install(FILES "${SDK_INCLUDE_DIR}/luminumbra/abi/luminumbra_abi.h"
              "${SDK_INCLUDE_DIR}/luminumbra/abi/body_feature.h"
    DESTINATION include/luminumbra/abi COMPONENT SDK)
# Header-only plugin helper over the body feature table; it adds no ABI.
install(FILES "${SDK_INCLUDE_DIR}/luminumbra/body/Feature.h"
    DESTINATION include/luminumbra/body COMPONENT SDK)
install(FILES "${SDK_INCLUDE_DIR}/luminumbra/rendering/LightAndEffectSubmissionQueue.h"
    DESTINATION include/luminumbra/rendering COMPONENT SDK)
install(FILES "${SDK_INCLUDE_DIR}/luminumbra/modules/AuthorityContributor.h"
              "${SDK_INCLUDE_DIR}/luminumbra/modules/ConfigRegistry.h"
              "${SDK_INCLUDE_DIR}/luminumbra/modules/ModuleRegistry.h"
              "${SDK_INCLUDE_DIR}/luminumbra/modules/PhaseScheduler.h"
    DESTINATION include/luminumbra/modules COMPONENT SDK)

include(CMakePackageConfigHelpers)
configure_package_config_file("${CMAKE_CURRENT_LIST_DIR}/LuminumbraConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/LuminumbraConfig.cmake"
    INSTALL_DESTINATION lib/cmake/Luminumbra)
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/LuminumbraConfigVersion.cmake"
    VERSION "${Luminumbra_VERSION}" COMPATIBILITY SameMinorVersion ${sdk_version_options})
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/LuminumbraConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/LuminumbraConfigVersion.cmake"
    DESTINATION lib/cmake/Luminumbra COMPONENT SDK)
