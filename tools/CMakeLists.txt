# tools/CMakeLists.txt

if(NOT LUMINUMBRA_ENGINE_ONLY)
# Only the composed build has the private simulation implementation.
add_subdirectory(sdk/session)

# Read-only persisted-ledger evidence; no host or save lifecycle is started.
add_executable(luminumbra_active_regions_dump active_regions_dump.cpp)
target_include_directories(luminumbra_active_regions_dump PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(luminumbra_active_regions_dump PRIVATE luminumbra_common)
target_compile_definitions(luminumbra_active_regions_dump PRIVATE
    LUMINUMBRA_ACTIVE_REGIONS_DUMP_ENTRY)
luminumbra_configure_first_party_target(luminumbra_active_regions_dump)
luminumbra_pin_fp_determinism(luminumbra_active_regions_dump)
if(MINGW)
    target_link_options(luminumbra_active_regions_dump PRIVATE -municode)
endif()
endif()

# The shaders of the Vulkan backend, compiled with the game and placed beside it.
if(LUMINUMBRA_ENABLE_DILIGENT AND NOT LUMINUMBRA_ENGINE_ONLY)
    add_executable(luminumbra_vulkan_modules rendering/vulkan_modules.cpp)
    target_include_directories(luminumbra_vulkan_modules PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_include_directories(luminumbra_vulkan_modules SYSTEM PRIVATE
        "${diligentcore_SOURCE_DIR}/Graphics/ShaderTools/include"
        "${diligentcore_SOURCE_DIR}/ThirdParty/SPIRV-Tools/include")
    target_link_libraries(luminumbra_vulkan_modules PRIVATE
        luminumbra_rhi_vulkan Diligent-ShaderTools SPIRV-Tools-static nlohmann_json::nlohmann_json)
    luminumbra_configure_first_party_target(luminumbra_vulkan_modules)
    luminumbra_pin_fp_determinism(luminumbra_vulkan_modules)
    if(MINGW)
        target_link_options(luminumbra_vulkan_modules PRIVATE -municode)
    endif()
    file(GLOB _vulkan_shader_files CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/res/shaders/*.vert" "${CMAKE_SOURCE_DIR}/res/shaders/*.frag"
        "${CMAKE_SOURCE_DIR}/res/shaders/*.comp" "${CMAKE_SOURCE_DIR}/res/shaders/*.glsl")
    set(LUMINUMBRA_VULKAN_MODULES "${CMAKE_BINARY_DIR}/bin/vulkan.modules" CACHE INTERNAL
        "Vulkan shaders compiled with the game")
    add_custom_command(OUTPUT "${LUMINUMBRA_VULKAN_MODULES}"
        COMMAND luminumbra_vulkan_modules --root "${CMAKE_SOURCE_DIR}"
            --out "${LUMINUMBRA_VULKAN_MODULES}"
        DEPENDS luminumbra_vulkan_modules ${_vulkan_shader_files}
            "${CMAKE_CURRENT_SOURCE_DIR}/ci/shader_programs.json"
        COMMENT "Compiling the Vulkan shaders" VERBATIM)
    add_custom_target(vulkan_modules ALL DEPENDS "${LUMINUMBRA_VULKAN_MODULES}")
endif()

option(LUMINUMBRA_BUILD_TOOLS "Build optional command-line content tools" OFF)
if(LUMINUMBRA_BUILD_TOOLS OR BUILD_TESTING)
    # Embed exact bytes, including CRLF, without raw delimiters or MSVC literal limits.
    set(_particle_schema "${CMAKE_SOURCE_DIR}/docs/schemas/particle-system.v1.schema.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_particle_schema}")
    file(READ "${_particle_schema}" _particle_hex HEX)
    string(REPEAT "[0-9a-f]" 32 _particle_line)
    string(REGEX REPLACE "(${_particle_line})" "\\1\n" _particle_hex "${_particle_hex}")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _particle_bytes "${_particle_hex}")
    set(_particle_generated "${CMAKE_BINARY_DIR}/generated/particles")
    file(MAKE_DIRECTORY "${_particle_generated}")
    file(CONFIGURE OUTPUT "${_particle_generated}/ParticleSchema.h" CONTENT [=[
#pragma once
namespace Luminumbra::Authoring {
inline constexpr unsigned char kParticleSchema[] = {
@_particle_bytes@
0};
}
]=] @ONLY)
    add_library(luminumbra_particle_format STATIC
        ../src/luminumbra_common/authoring/ParticleSystemData.cpp
        ../src/luminumbra_common/authoring/ParticleBake.cpp)
    target_include_directories(luminumbra_particle_format
        PUBLIC "${CMAKE_SOURCE_DIR}/src" PRIVATE "${_particle_generated}")
    target_link_libraries(luminumbra_particle_format
        PUBLIC nlohmann_json::nlohmann_json luminumbra_file_support)
    luminumbra_configure_first_party_target(luminumbra_particle_format)
    luminumbra_pin_fp_determinism(luminumbra_particle_format)

    add_executable(lumfx lumfx/main.cpp)
    target_link_libraries(lumfx PRIVATE luminumbra_particle_format)
    luminumbra_configure_first_party_target(lumfx)
    if(MINGW)
        target_link_options(lumfx PRIVATE -municode)
    endif()

    add_executable(luminumbra_active_regions_bench active_regions_bench.cpp)
    target_include_directories(luminumbra_active_regions_bench PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(luminumbra_active_regions_bench PRIVATE luminumbra_common)
    luminumbra_configure_first_party_target(luminumbra_active_regions_bench)
    luminumbra_pin_fp_determinism(luminumbra_active_regions_bench)
    if(MINGW)
        target_link_options(luminumbra_active_regions_bench PRIVATE -municode)
    endif()

    add_executable(luminumbra_far_cave_measurement far_cave_measurement.cpp)
    target_link_libraries(luminumbra_far_cave_measurement PRIVATE luminumbra_common)
    target_compile_definitions(luminumbra_far_cave_measurement PRIVATE
        LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
    luminumbra_configure_first_party_target(luminumbra_far_cave_measurement)
    luminumbra_pin_fp_determinism(luminumbra_far_cave_measurement)
endif()

if(LUMINUMBRA_BUILD_TOOLS)
    add_executable(lumpack lumpack/main.cpp lumpack/Lumpack.cpp)
    target_include_directories(lumpack PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(lumpack PRIVATE luminumbra_common nlohmann_json)
    luminumbra_configure_first_party_target(lumpack)
    luminumbra_pin_fp_determinism(lumpack)
    if(MINGW)
        target_link_options(lumpack PRIVATE -municode)
    endif()
endif()

# Embed the producer validator's table so a relocated processor needs no source checkout.
set(kit_finish_table "${CMAKE_CURRENT_SOURCE_DIR}/blender/kit_finish.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${kit_finish_table}")
file(READ "${kit_finish_table}" KIT_FINISH_JSON)
# The strict ratchet expects templates below tools/ in generated/ with an input and output stamp.
set(kit_finish_template "${CMAKE_CURRENT_SOURCE_DIR}/kit/KitFinishTable.h.in")
set(kit_finish_header "${CMAKE_BINARY_DIR}/generated/kit/KitFinishTable.h")
file(SHA256 "${kit_finish_template}" kit_finish_template_digest)
configure_file("${kit_finish_template}" "${kit_finish_header}" @ONLY)
file(SHA256 "${kit_finish_header}" kit_finish_header_digest)
file(WRITE "${kit_finish_header}.sha256" "${kit_finish_template_digest}\n${kit_finish_header_digest}\n")
add_library(kit_mesh_codec STATIC kit/KitMeshCodec.cpp)
target_include_directories(kit_mesh_codec PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_include_directories(kit_mesh_codec SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/vendor/cgltf")
target_link_libraries(kit_mesh_codec PRIVATE meshoptimizer nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(kit_mesh_codec)
luminumbra_pin_fp_determinism(kit_mesh_codec)

add_library(luminumbra_matlib STATIC
    "${CMAKE_SOURCE_DIR}/src/luminumbra_client/rendering/static_scene/MaterialLibrary.cpp")
target_include_directories(luminumbra_matlib PRIVATE
    "${CMAKE_BINARY_DIR}/generated/kit" "${CMAKE_SOURCE_DIR}/include" "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(luminumbra_matlib PRIVATE nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(luminumbra_matlib)
luminumbra_pin_fp_determinism(luminumbra_matlib)

add_library(kit_texture STATIC
    ../src/luminumbra_client/rendering/kit/AtlasTexture.cpp
    ../src/luminumbra_client/rendering/kit/KitTexture.cpp
    ../src/luminumbra_common/authoring/PrefabDigest.cpp)
target_include_directories(kit_texture PUBLIC ../include ../src/luminumbra_client PRIVATE ../src)
target_link_libraries(kit_texture PRIVATE basisu_encoder nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(kit_texture)
luminumbra_pin_fp_determinism(kit_texture)

add_library(kit_finish STATIC kit/KitFinish.cpp kit/KitLibrary.cpp kit/KitTextures.cpp)
target_include_directories(kit_finish PRIVATE "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/include")
# KitLibrary resolves kit materials against the shared material library.
target_link_libraries(kit_finish PUBLIC kit_texture PRIVATE kit_mesh_codec basisu_encoder luminumbra_matlib)
target_include_directories(kit_finish PRIVATE "${CMAKE_BINARY_DIR}/generated/kit")
target_include_directories(kit_finish SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/vendor/cgltf")
target_link_libraries(kit_finish PRIVATE stb_headers nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(kit_finish)
luminumbra_pin_fp_determinism(kit_finish)

# The simplifier itself computes collapse costs, including tie breaks.
if(MSVC)
    target_compile_options(meshoptimizer PRIVATE /fp:precise)
else()
    target_compile_options(meshoptimizer PRIVATE -ffp-contract=off)
endif()
add_library(lod_deviation STATIC kit/KitLodDeviation.cpp)
target_include_directories(lod_deviation PUBLIC kit PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(lod_deviation PRIVATE glm)
luminumbra_configure_first_party_target(lod_deviation)
luminumbra_pin_fp_determinism(lod_deviation)

add_library(kit_lod STATIC kit/KitLod.cpp kit/KitLodManifest.cpp
    "${CMAKE_SOURCE_DIR}/src/luminumbra_client/app/WorldContentKit.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/destruction/FractureSet.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/authoring/VariationSet.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/materials/PhysicalMaterial.cpp")
target_include_directories(kit_lod PRIVATE "${CMAKE_SOURCE_DIR}/src/luminumbra_common" "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(kit_lod PRIVATE lod_deviation glm meshoptimizer nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(kit_lod)
luminumbra_pin_fp_determinism(kit_lod)

add_executable(asset_processor
    asset_processor.cpp
    ActionCompression.cpp
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/animation/ActionSet.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/animation/AnimationRuntime.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/animation/BodyPose.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/materials/PhysicalMaterial.cpp"
    morph_asset_processor.cpp
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/animation/BodyRootPath.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/animation/MorphMesh.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/animation/BodyPalette.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/animation/RigCompanion.cpp"
    "${CMAKE_SOURCE_DIR}/src/luminumbra_common/core/FilesystemPath.cpp"
)

# Tell the target where to find "meshoptimizer.h"
target_include_directories(asset_processor PUBLIC
    # For luminumbra_common/animation/SkinnedMeshFormat.h (LMS2/.lanim formats)
    ${CMAKE_SOURCE_DIR}/src
)
target_include_directories(asset_processor SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/vendor/cgltf
)
# Vendor headers are SYSTEM includes: third-party code (stb, meshoptimizer)
# is not held to the project's -Werror warning policy.
target_link_libraries(asset_processor PRIVATE kit_lod kit_finish luminumbra_matlib meshoptimizer
    stb_headers nlohmann_json::nlohmann_json entt)

if(NOT LUMINUMBRA_ENGINE_ONLY)
# CPU-only arrangement of one place, checked by tools/places/check_places.py.
add_executable(luminumbra_places_arrange_dump places_arrange_dump.cpp)
target_include_directories(luminumbra_places_arrange_dump PRIVATE ../src)
target_link_libraries(luminumbra_places_arrange_dump PRIVATE luminumbra_common)
luminumbra_configure_first_party_target(luminumbra_places_arrange_dump)
luminumbra_pin_fp_determinism(luminumbra_places_arrange_dump)
luminumbra_baseline_startup("${CMAKE_CURRENT_SOURCE_DIR}/places_arrange_dump.cpp")

# CPU-only station discovery uses the common query surface without a server lifecycle.
add_executable(luminumbra_station_discovery station_discovery.cpp HydroDomain.cpp)
target_link_libraries(luminumbra_station_discovery PRIVATE luminumbra_common)
luminumbra_configure_first_party_target(luminumbra_station_discovery)
luminumbra_pin_fp_determinism(luminumbra_station_discovery)
if(MINGW)
    # Select the CRT startup that supplies UTF-16 argv to wmain.
    target_link_options(luminumbra_station_discovery PRIVATE -municode)
endif()
luminumbra_baseline_startup("${CMAKE_CURRENT_SOURCE_DIR}/station_discovery.cpp")

# CPU-only geometric diagnostics; placement computation has no graphics dependencies.
add_library(world_anomaly_checks STATIC WorldAnomalyChecks.cpp)
target_link_libraries(world_anomaly_checks PUBLIC luminumbra_common)
luminumbra_configure_first_party_target(world_anomaly_checks)
luminumbra_pin_fp_determinism(world_anomaly_checks)

add_executable(luminumbra_world_anomaly_sweep
    world_anomaly_sweep.cpp
    HydroDomain.cpp
    ../src/luminumbra_client/WorldScatter.cpp
)
target_include_directories(luminumbra_world_anomaly_sweep PRIVATE
    ../src ../src/luminumbra_client)
target_link_libraries(luminumbra_world_anomaly_sweep PRIVATE world_anomaly_checks)
luminumbra_configure_first_party_target(luminumbra_world_anomaly_sweep)
luminumbra_pin_fp_determinism(luminumbra_world_anomaly_sweep)
if(MINGW)
    target_link_options(luminumbra_world_anomaly_sweep PRIVATE -municode)
endif()
luminumbra_baseline_startup("${CMAKE_CURRENT_SOURCE_DIR}/world_anomaly_sweep.cpp")

set(LUMINUMBRA_STATION_ENGINE_REVISION "" CACHE STRING "Pinned discovery source revision")
if(NOT LUMINUMBRA_STATION_ENGINE_REVISION)
    find_package(Git QUIET)
    if(Git_FOUND)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}" rev-parse HEAD
            OUTPUT_VARIABLE LUMINUMBRA_STATION_ENGINE_REVISION OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
    endif()
endif()
target_compile_definitions(luminumbra_station_discovery PRIVATE
    LUMINUMBRA_STATION_ENGINE_REVISION="${LUMINUMBRA_STATION_ENGINE_REVISION}")
endif()

option(LUMINUMBRA_ENABLE_PREFAB_RUNTIME "Build the optional compiled prefab ECS runtime and inspector" OFF)
option(LUMINUMBRA_ENABLE_STATIC_PREVIEW "Build the neutral production static renderer and installed capture host" OFF)
if(LUMINUMBRA_ENABLE_PREFAB_RUNTIME OR LUMINUMBRA_ENABLE_STATIC_PREVIEW)
    add_subdirectory(prefab_runtime)
endif()
if(LUMINUMBRA_ENABLE_STATIC_PREVIEW)
    add_subdirectory(static_scene)
    add_subdirectory(static_preview)
endif()

# The Linux admission shard already runs under software GL. Share the client
# library there. Standalone inspection builds can avoid building the game.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (LUMINUMBRA_BUILD_TOOLS OR BUILD_TESTING))
    add_executable(kit_turntable kit/Turntable.cpp kit/LodVisual.cpp)
    add_dependencies(kit_turntable asset_processor)
    target_include_directories(kit_turntable PRIVATE ../src ../src/luminumbra_client ../src/luminumbra_common ../include)
    if(TARGET luminumbra_render_static)
        target_sources(kit_turntable PRIVATE
            ../src/luminumbra_common/animation/MorphMesh.cpp
            ../src/luminumbra_common/materials/PhysicalMaterial.cpp
            ../src/luminumbra_common/core/FilesystemPath.cpp)
        target_compile_definitions(kit_turntable PRIVATE LUMINUMBRA_TURNTABLE_STANDALONE)
        target_link_libraries(kit_turntable PRIVATE luminumbra_matlib luminumbra_render_static
            luminumbra_prefab_runtime glad glm spdlog entt nlohmann_json)
    else()
        target_sources(kit_turntable PRIVATE
            ../src/luminumbra_common/authoring/PrefabScene.cpp
            ../src/luminumbra_client/rendering/static_scene/StaticScene.cpp
            ../src/luminumbra_client/rendering/rhi/gl/StaticPreview.cpp
            ../src/luminumbra_client/rendering/static_preview/StaticRenderer.cpp)
        target_link_libraries(kit_turntable PRIVATE luminumbra_client kit_texture ${CMAKE_DL_LIBS})
    endif()
    luminumbra_configure_first_party_target(kit_turntable)
    luminumbra_pin_fp_determinism(kit_turntable)
endif()

if(BUILD_TESTING)
    # Selecting the regression alone also runs the producer. A full CTest run
    # pays for the six tile builds only once. All fixture counts are exact.
    set(_cave_report "far-caves-$<CONFIG>.json")
    add_test(NAME FarCaveMeasurement.CaveDense
        COMMAND luminumbra_far_cave_measurement "${_cave_report}")
    set_tests_properties(FarCaveMeasurement.CaveDense PROPERTIES
        FIXTURES_SETUP far_caves LABELS "world;tools")
    add_test(NAME FarCaveRegression.ReviewedCounts
        COMMAND "${CMAKE_COMMAND}" -E compare_files --ignore-eol
            "${CMAKE_SOURCE_DIR}/test/fixtures/far_volume/cave-dense.json" "${_cave_report}")
    set_tests_properties(FarCaveRegression.ReviewedCounts PROPERTIES
        FIXTURES_REQUIRED far_caves LABELS "world;tools")

    # Compile the shipping entry separately so the harness changes the FP state
    # before calling it, without a production injection switch or header seam.
    add_library(station_discovery_numeric_entry OBJECT station_discovery.cpp)
    target_link_libraries(station_discovery_numeric_entry PRIVATE luminumbra_common)
    target_compile_definitions(station_discovery_numeric_entry PRIVATE
        main=StationDiscoveryEntry wmain=StationDiscoveryEntry
        LUMINUMBRA_STATION_ENGINE_REVISION="${LUMINUMBRA_STATION_ENGINE_REVISION}")
    luminumbra_configure_first_party_target(station_discovery_numeric_entry)
    luminumbra_pin_fp_determinism(station_discovery_numeric_entry)
    add_executable(station_discovery_numeric_environment
        HydroDomain.cpp
        "${CMAKE_SOURCE_DIR}/test/common/StationDiscoveryNumericEnvironment.cpp"
        $<TARGET_OBJECTS:station_discovery_numeric_entry>)
    target_link_libraries(station_discovery_numeric_environment PRIVATE luminumbra_common)
    luminumbra_configure_first_party_target(station_discovery_numeric_environment)
    luminumbra_pin_fp_determinism(station_discovery_numeric_environment)
    luminumbra_baseline_startup(
        "${CMAKE_SOURCE_DIR}/test/common/StationDiscoveryNumericEnvironment.cpp")
    if(MINGW)
        target_link_options(station_discovery_numeric_environment PRIVATE -municode)
    endif()
    add_test(
        NAME NetworkingImportedFilesContract
        COMMAND "${CMAKE_COMMAND}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_networking_imported_files.cmake")
    set_tests_properties(NetworkingImportedFilesContract
        PROPERTIES LABELS "ci;tools;net" TIMEOUT 30)

    add_test(
        NAME NetworkingRuntimeContract
        COMMAND "${CMAKE_COMMAND}"
                "-DNETWORK_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/networking-runtime-contract"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_networking_runtime.cmake")
    set_tests_properties(NetworkingRuntimeContract
        PROPERTIES LABELS "ci;tools;net" TIMEOUT 30)

    # The staging module needs CMake 3.21+ on Windows; 3.20 builds stay networking-free.
    if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.21)
        # Launchers are CMake lists. Keep arguments and generator expressions intact
        # across CTest and both script-mode invocations.
        set(_network_launchers "${CMAKE_CURRENT_BINARY_DIR}/networking-launchers.cmake")
        file(CONFIGURE OUTPUT "${_network_launchers}" CONTENT [=[
set(CMAKE_CXX_COMPILER_LAUNCHER [==[@CMAKE_CXX_COMPILER_LAUNCHER@]==] CACHE STRING "")
set(CMAKE_CXX_LINKER_LAUNCHER [==[@CMAKE_CXX_LINKER_LAUNCHER@]==] CACHE STRING "")
]=] @ONLY)
        add_test(
            NAME NetworkingRuntimeBuildIntegration
            COMMAND "${CMAKE_COMMAND}"
                    -DNETWORK_TEST_MODE=integration
                    "-DNETWORK_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/networking-runtime-integration"
                    "-DNETWORK_TEST_GENERATOR=${CMAKE_GENERATOR}"
                    "-DNETWORK_TEST_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
                    "-DNETWORK_TEST_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
                    "-DNETWORK_TEST_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
                    "-DNETWORK_TEST_COMPILER=${CMAKE_CXX_COMPILER}"
                    "-DNETWORK_TEST_COMPILER_INFO=${CMAKE_PLATFORM_INFO_DIR}/CMakeCXXCompiler.cmake"
                    "-DNETWORK_TEST_LAUNCHERS=${_network_launchers}"
                    "-DNETWORK_TEST_RC_COMPILER=${CMAKE_RC_COMPILER}"
                    "-DNETWORK_TEST_OBJDUMP=${CMAKE_OBJDUMP}"
                    "-DNETWORK_TEST_DUMPBIN=${CMAKE_DUMPBIN}"
                    "-DNETWORK_TEST_NM=${CMAKE_NM}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_networking_runtime.cmake")
        set_tests_properties(NetworkingRuntimeBuildIntegration
            PROPERTIES LABELS "ci;tools;net" PROCESSORS 4 TIMEOUT 30)
    endif()

    # Acceptance fixture code is linked only by its CLI and tests, never the engine targets.
    add_library(luminumbra_save_fixture_support STATIC
        ${CMAKE_SOURCE_DIR}/src/luminumbra_common/persistence/SyntheticSaveFixture.cpp)
    target_include_directories(luminumbra_save_fixture_support PUBLIC ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(luminumbra_save_fixture_support PUBLIC luminumbra_common)
    luminumbra_configure_first_party_target(luminumbra_save_fixture_support)

    add_executable(luminumbra_save_fixture persistence/save_fixture_main.cpp)
    target_link_libraries(luminumbra_save_fixture PRIVATE luminumbra_save_fixture_support)
    luminumbra_configure_first_party_target(luminumbra_save_fixture)

    get_property(_tools_existing_tests DIRECTORY PROPERTY TESTS)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(
        NAME PublicApiCompatibility
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_public_api.py")
    set_tests_properties(PublicApiCompatibility
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME TerrainShaderContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_terrain_shader_contract.py")
    set_tests_properties(TerrainShaderContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME TerrainWindingContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_terrain_winding_contract.py")
    set_tests_properties(TerrainWindingContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME VertexFormatContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_vertex_format_contract.py")
    set_tests_properties(VertexFormatContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WaterMeshContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_water_mesh_contract.py")
    set_tests_properties(WaterMeshContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME StormLightingContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_storm_lighting.py")
    set_tests_properties(StormLightingContract
        PROPERTIES LABELS "rendering;tools" TIMEOUT 30)
    add_test(
        NAME ShaderHashContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_shader_hash_contract.py")
    set_tests_properties(ShaderHashContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME ContainmentLinkClosureContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_containment_link_closure.py")
    set_tests_properties(ContainmentLinkClosureContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME FirstPartyExceptionsContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_first_party_exceptions.py")
    set_tests_properties(FirstPartyExceptionsContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorldgenProbeSmokeValidatorContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_worldgen_probe_smoke.py")
    set_tests_properties(WorldgenProbeSmokeValidatorContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    if(UNIX AND NOT WIN32)
        find_program(UCRT_ATTRIBUTION_BASH bash REQUIRED)
        add_test(
            NAME UcrtAttributionContract
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ucrt_attribution.py"
                    --bash "${UCRT_ATTRIBUTION_BASH}")
        set_tests_properties(UcrtAttributionContract
            PROPERTIES LABELS "ci;tools" TIMEOUT 30)
        add_test(
            NAME UcrtGccCohortContract
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ucrt_gcc_cohort.py"
                    --bash "${UCRT_ATTRIBUTION_BASH}")
        set_tests_properties(UcrtGccCohortContract
            PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    endif()
    add_test(
        NAME PerformanceToolContract
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_perf.py")
    set_tests_properties(PerformanceToolContract PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME ResidencyCheckerPython
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_check_residency.py")
    set_tests_properties(ResidencyCheckerPython PROPERTIES LABELS "perf;tools" TIMEOUT 60)
    add_test(
        NAME SoakDriftCheckerPython
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_check_soak_drift.py"
                SoakDriftTest)
    set_tests_properties(SoakDriftCheckerPython PROPERTIES LABELS "perf;tools" TIMEOUT 60)
    add_test(
        NAME SoakDriftFullPolicyPython
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_check_soak_drift.py"
                FullSoakDriftTest)
    set_tests_properties(SoakDriftFullPolicyPython PROPERTIES LABELS "perf;tools" TIMEOUT 60)
    add_test(
        NAME V1SoakBarContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_v1_soak_bar.py")
    set_tests_properties(V1SoakBarContract PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME QualificationPlanPython
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_plan_qualification.py")
    set_tests_properties(QualificationPlanPython
        PROPERTIES LABELS "perf;tools" TIMEOUT 60)
    add_test(
        NAME QualificationRunnerPython
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_run_qualification.py")
    set_tests_properties(QualificationRunnerPython
        PROPERTIES LABELS "perf;tools" TIMEOUT 120)
    add_test(
        NAME GlDebugLogCheckerPython
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_check_gl_debug_log.py")
    set_tests_properties(GlDebugLogCheckerPython
        PROPERTIES LABELS "perf;tools" TIMEOUT 60)
    add_test(
        NAME PerfLeverTimingPython
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_report_perf_levers.py")
    set_tests_properties(PerfLeverTimingPython PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME GpuPassTimingCheckerPython
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_check_gpu_pass_timing.py")
    set_tests_properties(GpuPassTimingCheckerPython
        PROPERTIES LABELS "perf;tools" TIMEOUT 60)
    add_test(
        NAME ProcessReceiptSummaryPython
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_summarize_process_receipts.py")
    set_tests_properties(ProcessReceiptSummaryPython
        PROPERTIES LABELS "perf;tools" TIMEOUT 60)
    add_test(
        NAME DeferredStackEvidenceSmoke
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_capture_deferred_stack.py"
                DeferredStackEvidenceTests.test_fixed_deadlines_and_failure_receipts)
    set_tests_properties(DeferredStackEvidenceSmoke
        PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME DeferredStackEvidenceSmoke_identity
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_capture_deferred_stack.py"
                DeferredStackEvidenceTests.test_rejects_mixed_binary_or_source_identity)
    set_tests_properties(DeferredStackEvidenceSmoke_identity
        PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME DeferredStackEvidenceSmoke_report
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_capture_deferred_stack.py"
                DeferredStackEvidenceTests.test_synthetic_profile_report_is_deterministic)
    set_tests_properties(DeferredStackEvidenceSmoke_report
        PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME PerformanceMeasurementValidatorContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_validate_performance_measurement.py")
    set_tests_properties(PerformanceMeasurementValidatorContract
        PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME RenderBudgetPython
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/perf/test_render_budget.py")
    set_tests_properties(RenderBudgetPython PROPERTIES LABELS "perf;tools" TIMEOUT 30)
    add_test(
        NAME PublicTreeValidatorContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_validate_public_tree.py")
    set_tests_properties(PublicTreeValidatorContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME SecuritySbomAuditContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/security/test_audit_sbom.py")
    set_tests_properties(SecuritySbomAuditContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AudioHygieneContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/audio/test_check_audio_hygiene.py")
    set_tests_properties(AudioHygieneContract
        PROPERTIES LABELS "audio;hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AudioPackValidatorContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/audio/test_validate_audio_pack.py")
    set_tests_properties(AudioPackValidatorContract
        PROPERTIES LABELS "audio;tools" TIMEOUT 30)
    add_test(
        NAME RepeatQualificationContract
        COMMAND "${Python3_EXECUTABLE}"
                -I -u "${CMAKE_CURRENT_SOURCE_DIR}/qualify/test_repeat_qualification.py" -v)
    set_tests_properties(RepeatQualificationContract
        PROPERTIES LABELS "tools;persistence" TIMEOUT 300
                   ENVIRONMENT "LUMINUMBRA_RQ_CONTRACT_DIAGNOSTIC_DIR=${CMAKE_BINARY_DIR}/Testing/Temporary/rq-contract-failures")
    add_test(
        NAME AcceptanceMatrixContract
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 0)
    set_tests_properties(AcceptanceMatrixContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract2
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 1)
    set_tests_properties(AcceptanceMatrixContract2
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract3
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 2)
    set_tests_properties(AcceptanceMatrixContract3
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract4
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 3)
    set_tests_properties(AcceptanceMatrixContract4
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract5
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 4)
    set_tests_properties(AcceptanceMatrixContract5
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract6
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 5)
    set_tests_properties(AcceptanceMatrixContract6
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract7
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 6)
    set_tests_properties(AcceptanceMatrixContract7
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract8
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 7)
    set_tests_properties(AcceptanceMatrixContract8
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract9
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 8)
    set_tests_properties(AcceptanceMatrixContract9
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract10
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 9)
    set_tests_properties(AcceptanceMatrixContract10
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract11
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 10)
    set_tests_properties(AcceptanceMatrixContract11
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract12
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 11)
    set_tests_properties(AcceptanceMatrixContract12
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract13
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 12)
    set_tests_properties(AcceptanceMatrixContract13
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract14
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 13)
    set_tests_properties(AcceptanceMatrixContract14
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract15
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 14)
    set_tests_properties(AcceptanceMatrixContract15
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract16
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 15)
    set_tests_properties(AcceptanceMatrixContract16
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract17
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 16)
    set_tests_properties(AcceptanceMatrixContract17
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract18
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 17)
    set_tests_properties(AcceptanceMatrixContract18
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract19
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 18)
    set_tests_properties(AcceptanceMatrixContract19
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract20
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 19)
    set_tests_properties(AcceptanceMatrixContract20
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract21
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 20)
    set_tests_properties(AcceptanceMatrixContract21
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract22
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 21)
    set_tests_properties(AcceptanceMatrixContract22
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract23
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 22)
    set_tests_properties(AcceptanceMatrixContract23
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract24
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 23)
    set_tests_properties(AcceptanceMatrixContract24
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract25
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 24)
    set_tests_properties(AcceptanceMatrixContract25
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract26
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 25)
    set_tests_properties(AcceptanceMatrixContract26
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract27
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 26)
    set_tests_properties(AcceptanceMatrixContract27
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract28
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 27)
    set_tests_properties(AcceptanceMatrixContract28
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract29
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 28)
    set_tests_properties(AcceptanceMatrixContract29
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract30
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 29)
    set_tests_properties(AcceptanceMatrixContract30
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract31
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 30)
    set_tests_properties(AcceptanceMatrixContract31
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract32
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 31)
    set_tests_properties(AcceptanceMatrixContract32
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract33
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 32)
    set_tests_properties(AcceptanceMatrixContract33
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract34
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 33)
    set_tests_properties(AcceptanceMatrixContract34
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract35
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 34)
    set_tests_properties(AcceptanceMatrixContract35
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract36
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 35)
    set_tests_properties(AcceptanceMatrixContract36
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract37
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 36)
    set_tests_properties(AcceptanceMatrixContract37
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract38
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 37)
    set_tests_properties(AcceptanceMatrixContract38
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract39
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 38)
    set_tests_properties(AcceptanceMatrixContract39
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract40
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 39)
    set_tests_properties(AcceptanceMatrixContract40
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract41
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 40)
    set_tests_properties(AcceptanceMatrixContract41
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract42
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 41)
    set_tests_properties(AcceptanceMatrixContract42
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract43
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 42)
    set_tests_properties(AcceptanceMatrixContract43
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract44
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 43)
    set_tests_properties(AcceptanceMatrixContract44
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract45
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 44)
    set_tests_properties(AcceptanceMatrixContract45
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract46
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 45)
    set_tests_properties(AcceptanceMatrixContract46
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract47
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 46)
    set_tests_properties(AcceptanceMatrixContract47
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract48
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 47)
    set_tests_properties(AcceptanceMatrixContract48
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract49
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 48)
    set_tests_properties(AcceptanceMatrixContract49
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract50
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 49)
    set_tests_properties(AcceptanceMatrixContract50
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract51
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 50)
    set_tests_properties(AcceptanceMatrixContract51
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract52
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 51)
    set_tests_properties(AcceptanceMatrixContract52
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract53
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 52)
    set_tests_properties(AcceptanceMatrixContract53
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract54
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 53)
    set_tests_properties(AcceptanceMatrixContract54
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract55
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 54)
    set_tests_properties(AcceptanceMatrixContract55
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract56
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 55)
    set_tests_properties(AcceptanceMatrixContract56
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract57
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 56)
    set_tests_properties(AcceptanceMatrixContract57
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract58
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 57)
    set_tests_properties(AcceptanceMatrixContract58
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract59
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 58)
    set_tests_properties(AcceptanceMatrixContract59
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract60
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 59)
    set_tests_properties(AcceptanceMatrixContract60
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract61
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 60)
    set_tests_properties(AcceptanceMatrixContract61
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract62
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 61)
    set_tests_properties(AcceptanceMatrixContract62
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract63
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 62)
    set_tests_properties(AcceptanceMatrixContract63
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract64
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 63)
    set_tests_properties(AcceptanceMatrixContract64
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract65
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 64)
    set_tests_properties(AcceptanceMatrixContract65
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract66
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 65)
    set_tests_properties(AcceptanceMatrixContract66
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract67
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 66)
    set_tests_properties(AcceptanceMatrixContract67
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract68
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 67)
    set_tests_properties(AcceptanceMatrixContract68
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract69
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 68)
    set_tests_properties(AcceptanceMatrixContract69
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract70
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 69)
    set_tests_properties(AcceptanceMatrixContract70
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract71
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 70)
    set_tests_properties(AcceptanceMatrixContract71
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract72
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 71)
    set_tests_properties(AcceptanceMatrixContract72
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract73
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 72)
    set_tests_properties(AcceptanceMatrixContract73
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract74
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 73)
    set_tests_properties(AcceptanceMatrixContract74
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract75
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 74)
    set_tests_properties(AcceptanceMatrixContract75
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract76
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 75)
    set_tests_properties(AcceptanceMatrixContract76
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract77
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 76)
    set_tests_properties(AcceptanceMatrixContract77
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract78
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 77)
    set_tests_properties(AcceptanceMatrixContract78
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract79
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 78)
    set_tests_properties(AcceptanceMatrixContract79
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract80
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 79)
    set_tests_properties(AcceptanceMatrixContract80
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract81
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 80)
    set_tests_properties(AcceptanceMatrixContract81
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract82
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 81)
    set_tests_properties(AcceptanceMatrixContract82
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract83
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 82)
    set_tests_properties(AcceptanceMatrixContract83
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract84
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 83)
    set_tests_properties(AcceptanceMatrixContract84
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract85
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 84)
    set_tests_properties(AcceptanceMatrixContract85
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract86
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 85)
    set_tests_properties(AcceptanceMatrixContract86
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract87
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 86)
    set_tests_properties(AcceptanceMatrixContract87
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract88
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 87)
    set_tests_properties(AcceptanceMatrixContract88
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract89
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 88)
    set_tests_properties(AcceptanceMatrixContract89
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract90
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 89)
    set_tests_properties(AcceptanceMatrixContract90
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract91
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 90)
    set_tests_properties(AcceptanceMatrixContract91
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract92
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 91)
    set_tests_properties(AcceptanceMatrixContract92
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract93
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 92)
    set_tests_properties(AcceptanceMatrixContract93
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract94
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 93)
    set_tests_properties(AcceptanceMatrixContract94
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract95
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 94)
    set_tests_properties(AcceptanceMatrixContract95
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract96
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 95)
    set_tests_properties(AcceptanceMatrixContract96
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract97
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 96)
    set_tests_properties(AcceptanceMatrixContract97
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract98
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 97)
    set_tests_properties(AcceptanceMatrixContract98
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract99
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 98)
    set_tests_properties(AcceptanceMatrixContract99
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract100
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 99)
    set_tests_properties(AcceptanceMatrixContract100
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract101
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 100)
    set_tests_properties(AcceptanceMatrixContract101
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract102
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 101)
    set_tests_properties(AcceptanceMatrixContract102
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract103
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 102)
    set_tests_properties(AcceptanceMatrixContract103
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract104
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 103)
    set_tests_properties(AcceptanceMatrixContract104
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract105
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 104)
    set_tests_properties(AcceptanceMatrixContract105
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract106
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 105)
    set_tests_properties(AcceptanceMatrixContract106
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract107
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 106)
    set_tests_properties(AcceptanceMatrixContract107
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract108
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 107)
    set_tests_properties(AcceptanceMatrixContract108
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract109
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 108)
    set_tests_properties(AcceptanceMatrixContract109
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract110
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 109)
    set_tests_properties(AcceptanceMatrixContract110
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract111
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 110)
    set_tests_properties(AcceptanceMatrixContract111
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract112
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 111)
    set_tests_properties(AcceptanceMatrixContract112
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract113
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 112)
    set_tests_properties(AcceptanceMatrixContract113
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract114
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 113)
    set_tests_properties(AcceptanceMatrixContract114
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract115
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 114)
    set_tests_properties(AcceptanceMatrixContract115
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract116
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 115)
    set_tests_properties(AcceptanceMatrixContract116
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract117
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 116)
    set_tests_properties(AcceptanceMatrixContract117
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract118
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 117)
    set_tests_properties(AcceptanceMatrixContract118
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract119
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 118)
    set_tests_properties(AcceptanceMatrixContract119
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract120
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 119)
    set_tests_properties(AcceptanceMatrixContract120
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract121
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 120)
    set_tests_properties(AcceptanceMatrixContract121
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract122
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 121)
    set_tests_properties(AcceptanceMatrixContract122
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract123
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 122)
    set_tests_properties(AcceptanceMatrixContract123
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract124
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 123)
    set_tests_properties(AcceptanceMatrixContract124
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract125
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 124)
    set_tests_properties(AcceptanceMatrixContract125
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract126
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 125)
    set_tests_properties(AcceptanceMatrixContract126
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract127
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 126)
    set_tests_properties(AcceptanceMatrixContract127
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract128
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 127)
    set_tests_properties(AcceptanceMatrixContract128
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract129
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 128)
    set_tests_properties(AcceptanceMatrixContract129
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract130
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 129)
    set_tests_properties(AcceptanceMatrixContract130
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract131
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 130)
    set_tests_properties(AcceptanceMatrixContract131
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract132
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 131)
    set_tests_properties(AcceptanceMatrixContract132
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract133
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 132)
    set_tests_properties(AcceptanceMatrixContract133
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract134
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 133)
    set_tests_properties(AcceptanceMatrixContract134
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract135
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 134)
    set_tests_properties(AcceptanceMatrixContract135
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract136
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 135)
    set_tests_properties(AcceptanceMatrixContract136
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract137
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 136)
    set_tests_properties(AcceptanceMatrixContract137
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract138
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 137)
    set_tests_properties(AcceptanceMatrixContract138
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract139
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 138)
    set_tests_properties(AcceptanceMatrixContract139
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract140
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 139)
    set_tests_properties(AcceptanceMatrixContract140
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract141
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 140)
    set_tests_properties(AcceptanceMatrixContract141
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract142
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 141)
    set_tests_properties(AcceptanceMatrixContract142
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract143
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 142)
    set_tests_properties(AcceptanceMatrixContract143
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract144
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 143)
    set_tests_properties(AcceptanceMatrixContract144
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract145
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 144)
    set_tests_properties(AcceptanceMatrixContract145
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract146
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 145)
    set_tests_properties(AcceptanceMatrixContract146
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract147
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 146)
    set_tests_properties(AcceptanceMatrixContract147
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract148
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 147)
    set_tests_properties(AcceptanceMatrixContract148
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract149
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 148)
    set_tests_properties(AcceptanceMatrixContract149
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract150
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 149)
    set_tests_properties(AcceptanceMatrixContract150
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract151
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 150)
    set_tests_properties(AcceptanceMatrixContract151
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract152
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 151)
    set_tests_properties(AcceptanceMatrixContract152
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract153
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 152)
    set_tests_properties(AcceptanceMatrixContract153
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract154
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 153)
    set_tests_properties(AcceptanceMatrixContract154
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract155
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 154)
    set_tests_properties(AcceptanceMatrixContract155
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract156
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 155)
    set_tests_properties(AcceptanceMatrixContract156
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract157
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 156)
    set_tests_properties(AcceptanceMatrixContract157
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract158
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 157)
    set_tests_properties(AcceptanceMatrixContract158
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract159
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 158)
    set_tests_properties(AcceptanceMatrixContract159
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract160
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 159)
    set_tests_properties(AcceptanceMatrixContract160
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract161
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 160)
    set_tests_properties(AcceptanceMatrixContract161
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract162
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 161)
    set_tests_properties(AcceptanceMatrixContract162
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract163
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 162)
    set_tests_properties(AcceptanceMatrixContract163
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract164
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 163)
    set_tests_properties(AcceptanceMatrixContract164
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract165
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 164)
    set_tests_properties(AcceptanceMatrixContract165
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract166
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 165)
    set_tests_properties(AcceptanceMatrixContract166
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract167
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 166)
    set_tests_properties(AcceptanceMatrixContract167
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract168
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 167)
    set_tests_properties(AcceptanceMatrixContract168
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract169
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 168)
    set_tests_properties(AcceptanceMatrixContract169
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract170
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 169)
    set_tests_properties(AcceptanceMatrixContract170
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract171
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 170)
    set_tests_properties(AcceptanceMatrixContract171
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract172
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 171)
    set_tests_properties(AcceptanceMatrixContract172
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract173
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 172)
    set_tests_properties(AcceptanceMatrixContract173
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract174
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 173)
    set_tests_properties(AcceptanceMatrixContract174
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract175
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 174)
    set_tests_properties(AcceptanceMatrixContract175
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract176
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 175)
    set_tests_properties(AcceptanceMatrixContract176
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract177
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 176)
    set_tests_properties(AcceptanceMatrixContract177
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract178
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 177)
    set_tests_properties(AcceptanceMatrixContract178
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract179
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 178)
    set_tests_properties(AcceptanceMatrixContract179
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract180
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 179)
    set_tests_properties(AcceptanceMatrixContract180
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract181
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 180)
    set_tests_properties(AcceptanceMatrixContract181
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract182
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 181)
    set_tests_properties(AcceptanceMatrixContract182
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract183
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 182)
    set_tests_properties(AcceptanceMatrixContract183
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract184
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 183)
    set_tests_properties(AcceptanceMatrixContract184
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract185
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 184)
    set_tests_properties(AcceptanceMatrixContract185
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract186
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 185)
    set_tests_properties(AcceptanceMatrixContract186
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract187
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 186)
    set_tests_properties(AcceptanceMatrixContract187
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract188
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 187)
    set_tests_properties(AcceptanceMatrixContract188
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract189
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 188)
    set_tests_properties(AcceptanceMatrixContract189
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract190
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 189)
    set_tests_properties(AcceptanceMatrixContract190
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract191
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 190)
    set_tests_properties(AcceptanceMatrixContract191
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract192
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 191)
    set_tests_properties(AcceptanceMatrixContract192
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract193
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 192)
    set_tests_properties(AcceptanceMatrixContract193
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract194
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 193)
    set_tests_properties(AcceptanceMatrixContract194
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract195
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 194)
    set_tests_properties(AcceptanceMatrixContract195
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract196
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 195)
    set_tests_properties(AcceptanceMatrixContract196
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract197
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 196)
    set_tests_properties(AcceptanceMatrixContract197
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract198
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 197)
    set_tests_properties(AcceptanceMatrixContract198
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract199
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 198)
    set_tests_properties(AcceptanceMatrixContract199
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract200
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 199)
    set_tests_properties(AcceptanceMatrixContract200
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract201
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 200)
    set_tests_properties(AcceptanceMatrixContract201
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract202
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 201)
    set_tests_properties(AcceptanceMatrixContract202
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract203
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 202)
    set_tests_properties(AcceptanceMatrixContract203
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract204
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 203)
    set_tests_properties(AcceptanceMatrixContract204
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract205
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 204)
    set_tests_properties(AcceptanceMatrixContract205
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract206
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 205)
    set_tests_properties(AcceptanceMatrixContract206
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract207
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 206)
    set_tests_properties(AcceptanceMatrixContract207
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract208
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 207)
    set_tests_properties(AcceptanceMatrixContract208
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract209
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 208)
    set_tests_properties(AcceptanceMatrixContract209
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract210
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 209)
    set_tests_properties(AcceptanceMatrixContract210
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract211
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 210)
    set_tests_properties(AcceptanceMatrixContract211
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract212
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 211)
    set_tests_properties(AcceptanceMatrixContract212
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract213
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 212)
    set_tests_properties(AcceptanceMatrixContract213
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract214
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 213)
    set_tests_properties(AcceptanceMatrixContract214
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract215
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 214)
    set_tests_properties(AcceptanceMatrixContract215
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract216
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 215)
    set_tests_properties(AcceptanceMatrixContract216
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract217
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 216)
    set_tests_properties(AcceptanceMatrixContract217
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract218
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 217)
    set_tests_properties(AcceptanceMatrixContract218
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract219
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 218)
    set_tests_properties(AcceptanceMatrixContract219
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract220
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 219)
    set_tests_properties(AcceptanceMatrixContract220
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract221
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 220)
    set_tests_properties(AcceptanceMatrixContract221
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract222
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 221)
    set_tests_properties(AcceptanceMatrixContract222
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract223
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 222)
    set_tests_properties(AcceptanceMatrixContract223
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract224
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 223)
    set_tests_properties(AcceptanceMatrixContract224
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixContract225
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                --contract-partition 224)
    set_tests_properties(AcceptanceMatrixContract225
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract1
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_0)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract2
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_1)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract3
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_2)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract4
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_3)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract5
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_4)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract6
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_5)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract7
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_6)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract8
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_7)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract9
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_8)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract10
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_9)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract11
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_10)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract12
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_11)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract13
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_12)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract14
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_13)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract15
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_14)
    add_test(
        NAME AcceptanceMatrixPublicTreeContract16
        COMMAND "${Python3_EXECUTABLE}"
                -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_acceptance_matrix.py"
                AcceptanceMatrixPublicTreeTests.test_partition_15)
    set_tests_properties(
        AcceptanceMatrixPublicTreeContract1 AcceptanceMatrixPublicTreeContract2
        AcceptanceMatrixPublicTreeContract3 AcceptanceMatrixPublicTreeContract4
        AcceptanceMatrixPublicTreeContract5 AcceptanceMatrixPublicTreeContract6
        AcceptanceMatrixPublicTreeContract7 AcceptanceMatrixPublicTreeContract8
        AcceptanceMatrixPublicTreeContract9 AcceptanceMatrixPublicTreeContract10
        AcceptanceMatrixPublicTreeContract11 AcceptanceMatrixPublicTreeContract12
        AcceptanceMatrixPublicTreeContract13 AcceptanceMatrixPublicTreeContract14
        AcceptanceMatrixPublicTreeContract15 AcceptanceMatrixPublicTreeContract16
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AcceptanceMatrixTree
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/check_acceptance_matrix.py"
                --root "${CMAKE_SOURCE_DIR}")
    set_tests_properties(AcceptanceMatrixTree
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(NAME FoliagePackContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/assets/test_foliage_pack.py")
    add_test(
        NAME PublicAssetInventory
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/validate_assets.py"
                --root "${CMAKE_SOURCE_DIR}"
                --check "${CMAKE_SOURCE_DIR}/config/public-asset-inventory.json")
    set_tests_properties(PublicAssetInventory
        PROPERTIES LABELS "hygiene;assets;tools" TIMEOUT 60)
    add_test(
        NAME SaveReceiptContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/persistence/test_save_receipt.py")
    set_tests_properties(SaveReceiptContract
        PROPERTIES LABELS "persistence;tools" TIMEOUT 30)
    add_test(
        NAME SavedWorldRefusalFixtureContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/persistence/test_refusal_fixtures.py")
    set_tests_properties(SavedWorldRefusalFixtureContract
        PROPERTIES LABELS "persistence;tools" TIMEOUT 30)
    add_test(
        NAME SavedWorldAcceptanceReceiptContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/persistence/test_check_acceptance_receipt.py")
    set_tests_properties(SavedWorldAcceptanceReceiptContract
        PROPERTIES LABELS "persistence;tools" TIMEOUT 30)
    add_test(
        NAME V03AcceptanceReceiptContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_v03_receipt.py"
                V03AcceptanceReceiptContract FarBudgetReceiptContract)
    set_tests_properties(V03AcceptanceReceiptContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME V03ExpandedReceiptContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_v03_receipt.py"
                ExpandedReceiptContract)
    set_tests_properties(V03ExpandedReceiptContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME V03ExpandedReceiptLegacyContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_v03_receipt.py"
                ExpandedReceiptLegacyContract)
    set_tests_properties(V03ExpandedReceiptLegacyContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME V03ExpandedReceiptRefusalContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_v03_receipt.py"
                ExpandedReceiptRefusalContract)
    set_tests_properties(V03ExpandedReceiptRefusalContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME V03ExpandedReceiptHistoricalContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_v03_receipt.py"
                ExpandedReceiptHistoricalContract)
    set_tests_properties(V03ExpandedReceiptHistoricalContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME DocumentationLinkValidatorContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_docs.py")
    set_tests_properties(DocumentationLinkValidatorContract
        PROPERTIES LABELS "docs;hygiene;tools" TIMEOUT 30)
    add_test(
        NAME SupportFlowContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_support_flow_contract.py")
    set_tests_properties(SupportFlowContract
        PROPERTIES LABELS "docs;hygiene;tools" TIMEOUT 30)
    add_test(
        NAME ClientHiddenWindowLintContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_check_client_hidden_window.py")
    set_tests_properties(ClientHiddenWindowLintContract
        PROPERTIES LABELS "docs;hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AmbientReceiptComparatorContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_compare_ambient_receipts.py")
    set_tests_properties(AmbientReceiptComparatorContract
        PROPERTIES LABELS "hygiene;tools" TIMEOUT 30)
    add_test(
        NAME AsanShardContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_asan_shards.py")
    set_tests_properties(AsanShardContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    # Disjoint shard-contract partitions retain the complete suite and deadline.
    add_test(
        NAME CTestShardContractPart1
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 1)
    set_tests_properties(CTestShardContractPart1
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart2
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 2)
    set_tests_properties(CTestShardContractPart2
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart3
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 3)
    set_tests_properties(CTestShardContractPart3
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart4
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 4)
    set_tests_properties(CTestShardContractPart4
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart5
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 5)
    set_tests_properties(CTestShardContractPart5
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart6
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 6)
    set_tests_properties(CTestShardContractPart6
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart7
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 7)
    set_tests_properties(CTestShardContractPart7
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart8
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 8)
    set_tests_properties(CTestShardContractPart8
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart9
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 9)
    set_tests_properties(CTestShardContractPart9
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME CTestShardContractPart10
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_shards.py" --partition 10)
    set_tests_properties(CTestShardContractPart10
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME SelfHostedAdmissionContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_self_hosted_admission.py")
    set_tests_properties(SelfHostedAdmissionContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME SelfHostedListenerContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_self_hosted_listener.py")
    set_tests_properties(SelfHostedListenerContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME SelfHostedBridgeContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_self_hosted_bridge.py")
    set_tests_properties(SelfHostedBridgeContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    # Disjoint policy partitions preserve every unittest case and the 30s deadline.
    # Direct Python invocation and unittest discovery still execute the full suite.
    # Partition 9 reserves two slots for its bounded route-grid overlap.
    # Partitions 10 and 11 isolate required aggregates and UCRT64 classifiers.
    add_test(
        NAME WorkflowPolicyContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 0)
    set_tests_properties(WorkflowPolicyContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart1
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 1)
    set_tests_properties(WorkflowPolicyContractPart1
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart2
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 2)
    set_tests_properties(WorkflowPolicyContractPart2
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart3
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 3)
    set_tests_properties(WorkflowPolicyContractPart3
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart4
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 4)
    set_tests_properties(WorkflowPolicyContractPart4
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart5
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 5)
    set_tests_properties(WorkflowPolicyContractPart5
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart6
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 6)
    set_tests_properties(WorkflowPolicyContractPart6
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart7
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 7)
    set_tests_properties(WorkflowPolicyContractPart7
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart8
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 8)
    set_tests_properties(WorkflowPolicyContractPart8
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart9
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 9 --case-workers 2)
    set_tests_properties(WorkflowPolicyContractPart9
        PROPERTIES LABELS "ci;tools" TIMEOUT 30 PROCESSORS 2)
    add_test(
        NAME WorkflowPolicyContractPart10
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 10)
    set_tests_properties(WorkflowPolicyContractPart10
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart11
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 11)
    set_tests_properties(WorkflowPolicyContractPart11
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart12
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 12)
    set_tests_properties(WorkflowPolicyContractPart12
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart13
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 13)
    set_tests_properties(WorkflowPolicyContractPart13
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart14
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 14)
    set_tests_properties(WorkflowPolicyContractPart14
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart15
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 15)
    set_tests_properties(WorkflowPolicyContractPart15
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart16
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 16)
    set_tests_properties(WorkflowPolicyContractPart16
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart17
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 17)
    set_tests_properties(WorkflowPolicyContractPart17
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart18
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 18)
    set_tests_properties(WorkflowPolicyContractPart18
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart19
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 19)
    set_tests_properties(WorkflowPolicyContractPart19
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart20
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 20)
    set_tests_properties(WorkflowPolicyContractPart20
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart21
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 21)
    set_tests_properties(WorkflowPolicyContractPart21
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart22
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 22)
    set_tests_properties(WorkflowPolicyContractPart22
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart23
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 23)
    set_tests_properties(WorkflowPolicyContractPart23
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart24
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 24)
    set_tests_properties(WorkflowPolicyContractPart24
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart25
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 25)
    set_tests_properties(WorkflowPolicyContractPart25
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart26
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 26)
    set_tests_properties(WorkflowPolicyContractPart26
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart27
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 27)
    set_tests_properties(WorkflowPolicyContractPart27
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart28
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 28)
    set_tests_properties(WorkflowPolicyContractPart28
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart29
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 29)
    set_tests_properties(WorkflowPolicyContractPart29
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart30
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 30)
    set_tests_properties(WorkflowPolicyContractPart30
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart31
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 31)
    set_tests_properties(WorkflowPolicyContractPart31
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart32
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 32)
    set_tests_properties(WorkflowPolicyContractPart32
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart33
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 33)
    set_tests_properties(WorkflowPolicyContractPart33
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart34
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 34)
    set_tests_properties(WorkflowPolicyContractPart34
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart35
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 35)
    set_tests_properties(WorkflowPolicyContractPart35
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart36
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 36)
    set_tests_properties(WorkflowPolicyContractPart36
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart37
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 37)
    set_tests_properties(WorkflowPolicyContractPart37
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart38
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 38)
    set_tests_properties(WorkflowPolicyContractPart38
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart39
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 39)
    set_tests_properties(WorkflowPolicyContractPart39
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart40
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 40)
    set_tests_properties(WorkflowPolicyContractPart40
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart41
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 41)
    set_tests_properties(WorkflowPolicyContractPart41
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart42
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 42)
    set_tests_properties(WorkflowPolicyContractPart42
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME WorkflowPolicyContractPart43
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_workflow_policy.py" --partition 43)
    set_tests_properties(WorkflowPolicyContractPart43
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME SoftwareGlEvidenceContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/static_preview/test_run_software_gl.py")
    set_tests_properties(SoftwareGlEvidenceContract
        PROPERTIES LABELS "tools;rendering" TIMEOUT 30)
    add_test(
        NAME StaticPreviewRefusalFilesystemContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/static_preview/test_refusal_filesystem_calls.py")
    set_tests_properties(StaticPreviewRefusalFilesystemContract
        PROPERTIES LABELS "tools;rendering" TIMEOUT 30)
    add_test(
        NAME QualificationCaptureContract
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_qualification_capture.py")
    set_tests_properties(QualificationCaptureContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME ReleaseVerifyScriptContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_verify_release.py"
                VerifyReleaseTests)
    set_tests_properties(ReleaseVerifyScriptContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseVerifyHelpersContract
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_verify_release.py"
                BinarySbomValidatorTests ResolveReleaseTargetTests
                WindowsPortabilityTests RunnerDecodingTests)
    set_tests_properties(ReleaseVerifyHelpersContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseSigningContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_release_signing.py")
    set_tests_properties(ReleaseSigningContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME BinaryIdentityScriptContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_check_binary_identity.py")
    set_tests_properties(BinaryIdentityScriptContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME NativeSmokeScriptContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_native_smoke.py")
    set_tests_properties(NativeSmokeScriptContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseGatesScriptContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py"
                RecordTests ApiTests StatusTests GitCommandTests WiringTests SmokeRecordTests)
    set_tests_properties(ReleaseGatesScriptContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseGatesGitContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py" GitTests)
    set_tests_properties(ReleaseGatesGitContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseGatesGitHistoryContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py" GitHistoryTests)
    set_tests_properties(ReleaseGatesGitHistoryContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseGatesCliContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py" CliTests)
    set_tests_properties(ReleaseGatesCliContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseGatesCliRepositoryContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py" CliRepositoryTests)
    set_tests_properties(ReleaseGatesCliRepositoryContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseGatesProvenanceContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py" ProvenanceTests)
    set_tests_properties(ReleaseGatesProvenanceContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME ReleaseGatesProtectionContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_validate_release_gates.py" ProtectionTests)
    set_tests_properties(ReleaseGatesProtectionContract
        PROPERTIES LABELS "release;tools" TIMEOUT 60)
    add_test(
        NAME CrossPlatformDeterminismContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_cross_platform_determinism.py")
    set_tests_properties(CrossPlatformDeterminismContract
        PROPERTIES LABELS "release;tools" TIMEOUT 30)
    add_test(
        NAME V1MilestoneGateContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_v1_milestone_gate.py")
    set_tests_properties(V1MilestoneGateContract
        PROPERTIES LABELS "release;tools" TIMEOUT 30)
    add_test(
        NAME PackagingPolicyContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/release/test_packaging_policy.py")
    set_tests_properties(PackagingPolicyContract
        PROPERTIES LABELS "release;tools" TIMEOUT 30)
    add_test(
        NAME CTestHeadroomContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ctest_headroom.py")
    set_tests_properties(CTestHeadroomContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME DependencySourceContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_dependency_source.py" --configured)
    set_tests_properties(DependencySourceContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")
    # Every borrowed-input consumer shares custody; recovery cases have separate
    # entries so real Git publication stays inside the existing deadlines.
    add_test(
        NAME RmlUiSourceScriptContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                SourceFiles.test_full_pin_publication_and_readonly_repeat)
    set_tests_properties(RmlUiSourceScriptContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    # Individual file-fixture cases keep real publication inside its deadline.
    foreach(fixture IN ITEMS
            every_changed_file_preserves_operations_defaults_and_enum_declarations
            files_mixed_missing_extra_and_partial_refuse_untouched
            git_pin_index_modes_flags_alternates_and_config_refusals
            mode_and_unreadable_refuse
            nonordinary_files_and_links
            operation_assertions_use_strict_utf8_with_a_cp1252_default
)
        add_test(
            NAME RmlUiSourceFixture_${fixture}
            COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                    SourceFiles.test_${fixture})
        set_tests_properties(RmlUiSourceFixture_${fixture}
            PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    endforeach()
    foreach(boundary IN ITEMS check apply postverify rename receipt admission)
        add_test(
            NAME RmlUiSourceInterruption_${boundary}
            COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                    SourceFiles.test_interruption_at_${boundary}_never_marks_incomplete_ready)
        set_tests_properties(RmlUiSourceInterruption_${boundary}
            PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    endforeach()
    # Explicit names keep every exhaustive, disjoint partition in acceptance evidence.
    add_test(
        NAME RmlUiSourceCommandContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 0)
    add_test(
        NAME RmlUiSourceCommandContractPart1
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 1)
    add_test(
        NAME RmlUiSourceCommandContractPart2
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 2)
    add_test(
        NAME RmlUiSourceCommandContractPart3
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 3)
    add_test(
        NAME RmlUiSourceCommandContractPart4
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 4)
    add_test(
        NAME RmlUiSourceCommandContractPart5
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 5)
    add_test(
        NAME RmlUiSourceCommandContractPart6
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 6)
    add_test(
        NAME RmlUiSourceCommandContractPart7
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 7)
    add_test(
        NAME RmlUiSourceCommandContractPart8
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 8)
    add_test(
        NAME RmlUiSourceCommandContractPart9
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 9)
    add_test(
        NAME RmlUiSourceCommandContractPart10
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 10)
    add_test(
        NAME RmlUiSourceCommandContractPart11
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                --command-partition 11)
    set_tests_properties(
        RmlUiSourceCommandContract
        RmlUiSourceCommandContractPart1
        RmlUiSourceCommandContractPart2
        RmlUiSourceCommandContractPart3
        RmlUiSourceCommandContractPart4
        RmlUiSourceCommandContractPart5
        RmlUiSourceCommandContractPart6
        RmlUiSourceCommandContractPart7
        RmlUiSourceCommandContractPart8
        RmlUiSourceCommandContractPart9
        RmlUiSourceCommandContractPart10
        RmlUiSourceCommandContractPart11
        PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    foreach(recovery IN ITEMS
            borrowed_archive_without_git_returns_its_original_metadata
            borrowed_archive_without_git_returns_its_original_metadata_unprepared
            borrowed_archive_without_git_returns_its_original_metadata_partial
            borrowed_recovery_refuses_unknown_partial_and_changed_metadata
            setup_final_verification_failure_returns_the_complete_input
            teardown_refusal_preserves_ancestor_and_can_retry_both_locations
            teardown_refusal_preserves_ancestor_and_can_retry_both_locations_unpublished)
        add_test(
            NAME RmlUiSourceRecovery_${recovery}
            COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_rmlui_source.py"
                    BorrowedFixtureRecovery.test_${recovery})
        set_tests_properties(RmlUiSourceRecovery_${recovery}
            PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    endforeach()
    add_test(
        NAME LocalRmlUiRecipeContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_local_rmlui_recipe.py"
                LocalSourceRecipe.test_documented_local_recipe_requires_both_owned_disconnected_sources RecipePartitions)
    set_tests_properties(LocalRmlUiRecipeContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    foreach(recipe IN ITEMS
            documented_local_recipe_provisions_both_owned_sources
            worker_refuses_partial_gcc_receipts
            worker_refuses_mismatched_gcc_receipts
            worker_refuses_partial_tidy_receipts
            worker_refuses_mismatched_tidy_receipts
            worker_configures_both_owned_disconnected_sources
            worker_refuses_invalid_gcc_receipts
            worker_refuses_invalid_tidy_receipts)
        add_test(
            NAME LocalRmlUiRecipe_${recipe}
            COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_local_rmlui_recipe.py"
                    LocalSourceRecipe.test_${recipe})
        set_tests_properties(LocalRmlUiRecipe_${recipe}
            PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    endforeach()
    foreach(boundary IN ITEMS beforepatch afterpatch beforerename afterrename receipt configure)
        add_test(
            NAME LocalRmlUiRecovery_${boundary}
            COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_local_rmlui_recipe.py"
                    LocalRecipeRecovery.test_publication_${boundary}_returns_borrowed_input)
        set_tests_properties(LocalRmlUiRecovery_${boundary}
            PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    endforeach()
    add_test(
        NAME LocalRmlUiRecoveryFailureContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_local_rmlui_recipe.py"
                LocalRecipeRecovery.test_failed_restoration_preserves_recoverable_input_and_both_errors)
    set_tests_properties(LocalRmlUiRecoveryFailureContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 60 RESOURCE_LOCK rmlui_offline_input)
    # Each fixture gets a private copy of the verified configure-time pin.
    # The command-only partitions deliberately exercise acquisition in isolation.
    get_property(_rmlui_fixtures DIRECTORY PROPERTY TESTS)
    list(FILTER _rmlui_fixtures INCLUDE REGEX "^(RmlUiSource(Script|Fixture|Interruption|Recovery)|LocalRmlUi)")
    set_tests_properties(${_rmlui_fixtures} PROPERTIES
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}" ENVIRONMENT "LUMINUMBRA_RMLUI_TEST_BUILD_ROOT=.")
    add_test(
        NAME SlowestTestsScriptContract
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_slowest_tests.py")
    set_tests_properties(SlowestTestsScriptContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME AcousticMaterialsContract
        COMMAND "${Python3_EXECUTABLE}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/audio/test_validate_acoustic_materials.py")
    set_tests_properties(AcousticMaterialsContract
        PROPERTIES LABELS "audio;tools" TIMEOUT 30)
    add_test(
        NAME UiLayoutSourceContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_ui_layout_contract.py")
    set_tests_properties(UiLayoutSourceContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    add_test(
        NAME L10nA11yContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ui/test_l10n_a11y.py")
    set_tests_properties(L10nA11yContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    include("${CMAKE_CURRENT_SOURCE_DIR}/ci/local_check_contracts.cmake")
    add_test(
        NAME LocalCheckRegistrationContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/ci/test_local_check_contracts.py")
    set_tests_properties(LocalCheckRegistrationContract
        PROPERTIES LABELS "ci;tools" TIMEOUT 30)
    if(WIN32)
        # Both Windows shard profiles use four CTest slots. Reserve the pool
        # for each Python ci/tools contract, including its child processes.
        # PROCESSORS adds no dependency/lock edges or cross-shard grouping;
        # CTest can always run a reservation alone, even with a smaller -j.
        # Linux retains its existing parallelism. Local-check registrations
        # share this policy through local_check_contracts.cmake.
        get_property(_registered_contracts DIRECTORY PROPERTY TESTS)
        foreach(_contract IN LISTS _registered_contracts)
            get_test_property(${_contract} LABELS _contract_labels)
            if(NOT _contract IN_LIST _tools_existing_tests
                    AND "ci" IN_LIST _contract_labels AND "tools" IN_LIST _contract_labels)
                set_tests_properties(${_contract} PROPERTIES PROCESSORS 4)
            endif()
        endforeach()
        # Explicit costs seed longest-first scheduling on fresh runners.
        set_property(TEST WorkflowPolicyContract PROPERTY COST 30)
        foreach(_contract IN LISTS _registered_contracts)
            if(_contract MATCHES "^CTestShardContractPart[0-9]+$")
                set_property(TEST ${_contract} PROPERTY COST 25)
            endif()
        endforeach()
        set_property(TEST WorkflowPolicyContractPart1 PROPERTY COST 21)
        set_property(TEST WorkflowPolicyContractPart8 PROPERTY COST 20)
        set_property(TEST WorkflowPolicyContractPart9 PROPERTY COST 19)
        set_property(TEST WorkflowPolicyContractPart10 PROPERTY COST 17)
        set_property(TEST WorkflowPolicyContractPart11 PROPERTY COST 16)
        set_property(TEST WorkflowPolicyContractPart12 PROPERTY COST 15)
    endif()
endif()

# Headless kit compiler. Keep the producer SDK usable without the native target.
if(LUMINUMBRA_BUILD_TOOLS OR BUILD_TESTING)
    add_executable(kit_loader kit/main.cpp kit/KitLoader.cpp kit/Piece.cpp
        ../src/luminumbra_client/app/WorldContentKit.cpp
        ../src/luminumbra_common/destruction/FractureSet.cpp
        ../src/luminumbra_common/authoring/VariationSet.cpp
        morph_asset_processor.cpp
        ../src/luminumbra_common/animation/MorphMesh.cpp
        ../src/luminumbra_common/core/FilesystemPath.cpp
        ../src/luminumbra_common/authoring/PrefabDigest.cpp)
    target_include_directories(kit_loader PRIVATE ../src ../src/luminumbra_common ../include)
    target_include_directories(kit_loader SYSTEM PRIVATE ../vendor/cgltf)
    target_link_libraries(kit_loader PRIVATE nlohmann_json kit_mesh_codec)
    luminumbra_configure_first_party_target(kit_loader)
    luminumbra_pin_fp_determinism(kit_loader)
endif()

set(kit_checker "${CMAKE_CURRENT_BINARY_DIR}/lum-kit-check.pyz")
add_custom_command(OUTPUT "${kit_checker}"
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/blender/kit_check.py"
            --bundle "${kit_checker}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/blender/kit_check.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/asset_kit.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/physical_materials.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/matlib.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/assets/cover_surface.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/blender/kit_finish.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/blender/kit_finish.json"
            "${CMAKE_CURRENT_SOURCE_DIR}/blender/kit_geometry.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/blender/prop_rig.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/blender/kit_contract.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/blender/validate_glb.py" VERBATIM)
add_custom_target(kit_sdk DEPENDS "${kit_checker}")
install(FILES "${kit_checker}" DESTINATION bin COMPONENT KitSDK EXCLUDE_FROM_ALL)
