cmake_minimum_required(VERSION 3.20)
project(LuminumbraAuthoringEvidence LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(EXISTS "${ENGINE_SOURCE}/tools/ActionCompression.cpp")
    # Use the selected revision's processor target, including its generated kit
    # tables, material codecs, rig verifier, action reducer and shared pose sampler.
    include(ExternalProject)
    set(engine_build "${CMAKE_CURRENT_BINARY_DIR}/processor")
    set(processor_dir "${engine_build}/bin")
    if(CMAKE_CONFIGURATION_TYPES)
        set(processor_config --config "$<CONFIG>")
        string(APPEND processor_dir "/$<CONFIG>")
    endif()
    set(processor "${processor_dir}/asset_processor${CMAKE_EXECUTABLE_SUFFIX}")
    ExternalProject_Add(asset_processor
        SOURCE_DIR "${ENGINE_SOURCE}"
        BINARY_DIR "${engine_build}"
        CMAKE_ARGS
            "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
            "-DFETCHCONTENT_SOURCE_DIR_ENTT=${PROBE_ROOT}/dependencies/entt"
            "-DFETCHCONTENT_SOURCE_DIR_MESHOPTIMIZER=${PROBE_ROOT}/dependencies/meshoptimizer"
            "-DFETCHCONTENT_SOURCE_DIR_STB=${PROBE_ROOT}/dependencies/stb"
            -DLUMINUMBRA_ENGINE_ONLY=ON -DBUILD_TESTING=OFF
        BUILD_COMMAND "${CMAKE_COMMAND}" --build <BINARY_DIR> ${processor_config}
                      --target asset_processor
        BUILD_ALWAYS TRUE
        INSTALL_COMMAND "")
    install(PROGRAMS "${processor}" DESTINATION bin)
    enable_testing()
    add_test(NAME AuthoringProcessorLinks COMMAND "${processor}")
    set_tests_properties(AuthoringProcessorLinks PROPERTIES PASS_REGULAR_EXPRESSION "--kit-manifest")
else()
    # Retain the original minimal processor for the pinned pre-action evidence sources.
    set(MESHOPT_BUILD_DEMO OFF CACHE BOOL "" FORCE)
    set(MESHOPT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PROBE_ROOT}/dependencies/meshoptimizer" meshoptimizer)
    add_executable(asset_processor "${ENGINE_SOURCE}/tools/asset_processor.cpp"
        "${ENGINE_SOURCE}/tools/morph_asset_processor.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/MorphMesh.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/core/FilesystemPath.cpp")
    target_include_directories(asset_processor PRIVATE
        "${ENGINE_SOURCE}/src" "${ENGINE_SOURCE}/vendor/cgltf" "${PROBE_ROOT}/dependencies/stb")
    target_link_libraries(asset_processor PRIVATE meshoptimizer)
    if(MSVC)
        target_compile_options(asset_processor PRIVATE /fp:strict)
    else()
        target_compile_options(asset_processor PRIVATE -ffp-contract=off)
    endif()
    install(TARGETS asset_processor RUNTIME DESTINATION bin)
endif()

add_executable(animation_readback animation_readback.cpp
    "${ENGINE_SOURCE}/src/luminumbra_common/animation/AnimationRuntime.cpp"
    "${ENGINE_SOURCE}/src/luminumbra_common/core/FilesystemPath.cpp")
target_include_directories(animation_readback PRIVATE "${ENGINE_SOURCE}/src"
    "${PROBE_ROOT}/dependencies/entt/src" "${PROBE_ROOT}/dependencies/entt/single_include")
if(MSVC)
    target_compile_options(animation_readback PRIVATE /fp:strict)
else()
    target_compile_options(animation_readback PRIVATE -ffp-contract=off)
endif()
install(TARGETS animation_readback RUNTIME DESTINATION bin)
