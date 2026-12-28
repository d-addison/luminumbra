# Compatible leaf implementations compile once; usage requirements stay private.
add_library(frame_attribution_test_support STATIC
    ../src/luminumbra_client/app/FrameAttribution.cpp
)
target_include_directories(frame_attribution_test_support PRIVATE ../src)
target_link_libraries(frame_attribution_test_support PRIVATE gtest_main)
luminumbra_configure_first_party_target(frame_attribution_test_support)

# The registry and the CPU cache tests use the same binary format implementation.
add_library(program_binary_cache_test_support STATIC
    ../src/luminumbra_client/rendering/ProgramBinaryCache.cpp
)
target_include_directories(program_binary_cache_test_support PRIVATE ../src)

add_library(gl_debug_groups_test_support STATIC
    ../src/luminumbra_client/rendering/rhi/gl/DebugGroups.cpp
)
target_include_directories(gl_debug_groups_test_support PRIVATE
    ../include ../src ../src/luminumbra_client)
target_link_libraries(gl_debug_groups_test_support PRIVATE glad glm::glm entt)
luminumbra_configure_first_party_target(gl_debug_groups_test_support)

add_library(far_volume_tile_test_support STATIC
    ../src/luminumbra_common/world/FarVolumeTile.cpp
)
target_include_directories(far_volume_tile_test_support PRIVATE ../src)
target_link_libraries(far_volume_tile_test_support PRIVATE gtest_main)
luminumbra_configure_first_party_target(far_volume_tile_test_support)

add_library(prefab_digest_test_support STATIC
    ../src/luminumbra_common/authoring/PrefabDigest.cpp
)
target_include_directories(prefab_digest_test_support PRIVATE ../src)
luminumbra_configure_first_party_target(prefab_digest_test_support)
luminumbra_pin_fp_determinism(prefab_digest_test_support)

add_library(physical_material_test_support STATIC
    ../src/luminumbra_common/materials/PhysicalMaterial.cpp)
target_include_directories(physical_material_test_support PRIVATE ../include ../src)
target_link_libraries(physical_material_test_support
    PRIVATE nlohmann_json
    PUBLIC prefab_digest_test_support)
luminumbra_configure_first_party_target(physical_material_test_support)

add_library(capture_launch_test_support STATIC
    ../src/luminumbra_client/core/RuntimeScenarioConfig.cpp
    ../src/luminumbra_client/rendering/DiagnosticCapture.cpp
    ../src/luminumbra_client/rendering/TemporalAudit.cpp
)
target_include_directories(capture_launch_test_support PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(capture_launch_test_support PRIVATE gtest_main luminumbra_common nlohmann_json glm)
luminumbra_configure_first_party_target(capture_launch_test_support)

add_library(capture_profile_test_support STATIC
    ../src/luminumbra_client/rendering/CaptureFeatureProfile.cpp
)
target_include_directories(capture_profile_test_support PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(capture_profile_test_support PRIVATE
    capture_launch_test_support
    gtest_main luminumbra_common nlohmann_json glm)
luminumbra_configure_first_party_target(capture_profile_test_support)

include("${CMAKE_CURRENT_LIST_DIR}/sources.cmake")
add_executable(particle_format_test authoring/particle_format_test.cpp)
target_link_libraries(particle_format_test PRIVATE gtest_main luminumbra_particle_format)
luminumbra_configure_first_party_target(particle_format_test)
add_dependencies(particle_format_test lumfx)

add_executable(lumpack_test ${LUMPACK_TEST_SOURCES})
target_include_directories(lumpack_test PRIVATE ../src)
target_link_libraries(lumpack_test PRIVATE gtest_main luminumbra_common nlohmann_json)
luminumbra_configure_first_party_target(lumpack_test)

add_executable(mod_dependency_solver_test ${MOD_DEPENDENCY_TEST_SOURCES})
target_include_directories(mod_dependency_solver_test PRIVATE ../src)
target_link_libraries(mod_dependency_solver_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(mod_dependency_solver_test)


set(_native_plugin_variants good bad_major bad_minor bad_size query_failure
    init_failure clean_init_failure null_context missing_query missing_init missing_shutdown
    body_feature)
foreach(_variant IN LISTS _native_plugin_variants)
    add_library(native_plugin_${_variant} MODULE ${NATIVE_PLUGIN_FIXTURE_SOURCE})
    target_include_directories(native_plugin_${_variant} PRIVATE "${CMAKE_SOURCE_DIR}/include")
    target_compile_definitions(native_plugin_${_variant} PRIVATE LUM_PLUGIN_BUILD)
    set_target_properties(native_plugin_${_variant} PROPERTIES
        PREFIX "" C_STANDARD 11 C_STANDARD_REQUIRED YES
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/native-plugins/$<CONFIG>"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/native-plugins/$<CONFIG>")
    if(_variant MATCHES "^missing_(query|init|shutdown)$")
        target_compile_definitions(native_plugin_${_variant} PRIVATE
            "luminumbra_plugin_${CMAKE_MATCH_1}=luminumbra_omitted_${CMAKE_MATCH_1}")
    elseif(NOT _variant STREQUAL "good")
        string(TOUPPER "${_variant}" _fixture_mode)
        target_compile_definitions(native_plugin_${_variant} PRIVATE "LUM_TEST_${_fixture_mode}")
    endif()
endforeach()
add_executable(native_plugin_loader_test ${NATIVE_PLUGIN_TEST_SOURCE})
target_link_libraries(native_plugin_loader_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(native_plugin_loader_test)
foreach(_variant IN LISTS _native_plugin_variants)
    add_dependencies(native_plugin_loader_test native_plugin_${_variant})
endforeach()

# Add the world generation test executable
add_executable(world_generation_test
    shield/world_generation_test.cpp
    shield/water_column_diagnostics_test.cpp
    shield/meshing_determinism_test.cpp
    shield/worldgen_hardening_test.cpp
    shield/meshing_hardening_test.cpp
    shield/async_water_meshing_test.cpp
    shield/lake_field_test.cpp
)

target_include_directories(world_generation_test PRIVATE
../src
)

target_link_libraries(world_generation_test PRIVATE
    gtest_main
    luminumbra_common
)

target_compile_definitions(world_generation_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

add_library(terrain_analysis STATIC
    diagnostics/TerrainAnalysis.cpp
    diagnostics/LandLook.cpp
    diagnostics/LandLookWorld.cpp
)
target_link_libraries(terrain_analysis PUBLIC luminumbra_common nlohmann_json)
target_include_directories(terrain_analysis PUBLIC ../src ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(terrain_analysis PUBLIC LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(terrain_analysis)

# Waterfall site detection is shared by the atlas feature and waterfall visual tests.
add_library(waterfall_detect_test_support STATIC
    ../src/luminumbra_client/rendering/WaterfallDetect.cpp
)
target_include_directories(waterfall_detect_test_support PUBLIC ../src ../src/luminumbra_client)
target_link_libraries(waterfall_detect_test_support PUBLIC luminumbra_common)
luminumbra_configure_first_party_target(waterfall_detect_test_support)

add_executable(cave_dressing_test client/cave_dressing_test.cpp)
target_link_libraries(cave_dressing_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(cave_dressing_test)

add_executable(atlas_features_test
    rendering/atlas_emission_test.cpp
    rendering/atlas_fall_test.cpp
    rendering/liquid_body_test.cpp
)
target_include_directories(atlas_features_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(atlas_features_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(atlas_features_test PRIVATE gtest_main waterfall_detect_test_support)
luminumbra_configure_first_party_target(atlas_features_test)

add_executable(terrain_report diagnostics/terrain_report.cpp)
target_link_libraries(terrain_report PRIVATE terrain_analysis stb_headers)
luminumbra_configure_first_party_target(terrain_report)

add_executable(land_look_report diagnostics/land_look_report.cpp)
target_link_libraries(land_look_report PRIVATE terrain_analysis)
luminumbra_configure_first_party_target(land_look_report)

add_executable(terrain_contract_test
    shield/terrain_contract_test.cpp
    shield/terrain_settings_test.cpp
    shield/landforms_test.cpp
    shield/land_look_test.cpp
    shield/land_look_world_test.cpp
)
target_link_libraries(terrain_contract_test PRIVATE terrain_analysis gtest_main)
luminumbra_configure_first_party_target(terrain_contract_test)
foreach(suite IN ITEMS TerrainSettings TerrainPlayability TerrainDeterminism TerrainLook TerrainLandforms)
    add_test(NAME ${suite} COMMAND terrain_contract_test --gtest_filter=${suite}.*)
endforeach()
add_test(NAME TerrainSettingsCompleteness
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/test_terrain_settings.py")
add_test(NAME TerrainLookLimits
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/test_land_look_limits.py")

add_executable(preset_schema_rev_test shield/preset_schema_rev_test.cpp)
target_include_directories(preset_schema_rev_test PRIVATE ../src)
target_compile_definitions(preset_schema_rev_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(preset_schema_rev_test PRIVATE luminumbra_common)
luminumbra_configure_first_party_target(preset_schema_rev_test)
add_test(NAME TerrainPresetSchemaRevision COMMAND preset_schema_rev_test)

add_executable(worldgen_layer_snapshot_test
    shield/worldgen_layer_snapshots_test.cpp
    shield/worldgen_layers_hardening_test.cpp
    shield/height_sampling_equivalence_test.cpp
)

target_compile_definitions(worldgen_layer_snapshot_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(worldgen_layer_snapshot_test PRIVATE
../src
)

target_link_libraries(worldgen_layer_snapshot_test PRIVATE
    gtest_main
    luminumbra_common
)

# The headless session regressions instantiate enough EnTT storage to exceed
# the default COFF section count on both Windows toolchains.
if(MSVC)
    set_source_files_properties(common/GameSessionHeadlessWorld_test.cpp PROPERTIES
        COMPILE_OPTIONS "/bigobj")
elseif(MINGW)
    set_source_files_properties(common/GameSessionHeadlessWorld_test.cpp PROPERTIES
        COMPILE_OPTIONS "-Wa,-mbig-obj")
endif()

set(ASSET_PROCESSOR_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../tools/asset_processor.cpp")
set_source_files_properties("${ASSET_PROCESSOR_SOURCE}" PROPERTIES
    COMPILE_DEFINITIONS "main=asset_processor_main"
)

add_executable(asset_processor_round_trip_test
    ../tools/ActionCompression.cpp
    tools/asset_processor_round_trip_test.cpp
    tools/alpha_cutoff_qualification_test.cpp
    tools/skeletal_asset_round_trip_test.cpp
    tools/wear_bake_test.cpp
    "${ASSET_PROCESSOR_SOURCE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../tools/morph_asset_processor.cpp"
)

target_compile_definitions(asset_processor_round_trip_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)

target_include_directories(asset_processor_round_trip_test PRIVATE
../src
../tools
)
target_include_directories(asset_processor_round_trip_test SYSTEM PRIVATE
../vendor/cgltf
../third_party/cgltf
../third_party/meshoptimizer/src
../external/cgltf
../external/meshoptimizer/src
)

if(TARGET AssetProcessor)
    get_target_property(ASSET_PROCESSOR_INCLUDE_DIRS AssetProcessor INCLUDE_DIRECTORIES)
    if(ASSET_PROCESSOR_INCLUDE_DIRS)
        target_include_directories(asset_processor_round_trip_test PRIVATE
            ${ASSET_PROCESSOR_INCLUDE_DIRS}
        )
    endif()

    get_target_property(ASSET_PROCESSOR_LINK_LIBRARIES AssetProcessor LINK_LIBRARIES)
    if(ASSET_PROCESSOR_LINK_LIBRARIES)
        target_link_libraries(asset_processor_round_trip_test PRIVATE
            ${ASSET_PROCESSOR_LINK_LIBRARIES}
        )
    endif()
endif()

target_link_libraries(asset_processor_round_trip_test PRIVATE
    kit_lod kit_finish
    luminumbra_matlib
    gtest_main
    stb_headers
    luminumbra_common
)

if(TARGET meshoptimizer)
    target_link_libraries(asset_processor_round_trip_test PRIVATE meshoptimizer)
elseif(TARGET meshoptimizer::meshoptimizer)
    target_link_libraries(asset_processor_round_trip_test PRIVATE meshoptimizer::meshoptimizer)
endif()
luminumbra_pin_fp_determinism(asset_processor_round_trip_test)

# Import test support shared by the geometry and client staging tests.
add_library(asset_import_test_support STATIC
    ../tools/ActionCompression.cpp
    ../src/luminumbra_common/animation/ActionSet.cpp
    ../src/luminumbra_common/animation/AnimationRuntime.cpp
    ../src/luminumbra_common/animation/BodyPose.cpp
    "${ASSET_PROCESSOR_SOURCE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../tools/morph_asset_processor.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/luminumbra_common/animation/BodyRootPath.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/luminumbra_common/animation/MorphMesh.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/luminumbra_common/animation/BodyPalette.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/luminumbra_common/animation/RigCompanion.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/luminumbra_common/core/FilesystemPath.cpp")
target_include_directories(asset_import_test_support PRIVATE ../src)
target_include_directories(asset_import_test_support SYSTEM PRIVATE ../vendor/cgltf)
target_link_libraries(asset_import_test_support PRIVATE entt kit_lod kit_finish nlohmann_json
    meshoptimizer stb_headers prefab_digest_test_support)
luminumbra_configure_first_party_target(asset_import_test_support)
luminumbra_pin_fp_determinism(asset_import_test_support)

add_executable(morph_asset_test tools/morph_asset_test.cpp)
target_include_directories(morph_asset_test PRIVATE ../src)
target_link_libraries(morph_asset_test PRIVATE gtest_main nlohmann_json asset_import_test_support)
luminumbra_configure_first_party_target(morph_asset_test)
luminumbra_pin_fp_determinism(morph_asset_test)

# Client admission of generated kits without the game, window system or a GPU.
add_executable(client_body_kit_test
    support/AllocationScope.cpp
    authoring/BodyRootPath_test.cpp
    rendering/BodyPalette_test.cpp
    rendering/CharacterModels_test.cpp
    rendering/CharacterActions_test.cpp
    ../src/luminumbra_client/game/CharacterActions.cpp
    ../src/luminumbra_client/app/BodyKit.cpp
    ../src/luminumbra_client/game/CharacterModels.cpp
    ../src/luminumbra_client/game/CharacterMotion.cpp
    ../src/luminumbra_client/game/CharacterPack.cpp
    ../src/luminumbra_client/game/CharacterPreview.cpp
    ../src/luminumbra_client/game/OwnBody.cpp
    ../src/luminumbra_common/game/RaceBodies.cpp
    ../src/luminumbra_common/mods/PackageIdentity.cpp
    ../src/luminumbra_common/net/SessionJoinProtocol.cpp)
target_include_directories(client_body_kit_test PRIVATE ../src ../src/luminumbra_client ../src/luminumbra_common)
target_compile_definitions(client_body_kit_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(client_body_kit_test PRIVATE gtest_main nlohmann_json glm::glm entt asset_import_test_support)
luminumbra_configure_first_party_target(client_body_kit_test)
luminumbra_pin_fp_determinism(client_body_kit_test)

# The palette primitive has no client or world-service dependency.
add_executable(palette_table_test
    common/PaletteTable_test.cpp
    ../src/luminumbra_common/core/PaletteTable.cpp)
target_include_directories(palette_table_test PRIVATE ../src ../src/luminumbra_client ../include)
target_link_libraries(palette_table_test PRIVATE gtest_main glm::glm entt)
luminumbra_configure_first_party_target(palette_table_test)

add_executable(graphics_capability_settings_test common/graphics_capability_settings_test.cpp)
target_include_directories(graphics_capability_settings_test PRIVATE ../src)
target_link_libraries(graphics_capability_settings_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(graphics_capability_settings_test)

# The preset classifier has no client, GL or world-service dependency.
add_executable(graphics_preset_classifier_test
    common/GraphicsPresetClassifier_test.cpp
    ../src/luminumbra_common/core/GraphicsPresetClassifier.cpp)
target_include_directories(graphics_preset_classifier_test PRIVATE ../src)
target_link_libraries(graphics_preset_classifier_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(graphics_preset_classifier_test)

# Exercise the production collector with deterministic GL/GLFW responses, without a GPU.
add_executable(hardware_info_test
    client/HardwareInfo_test.cpp
    ../src/luminumbra_client/core/HardwareInfo.cpp
    ../src/luminumbra_client/rendering/rhi/gl/AdapterIdentity.cpp
    ../src/luminumbra_common/core/GraphicsPresetClassifier.cpp)
target_include_directories(hardware_info_test PRIVATE support/hardware_info ../include ../src)
target_link_libraries(hardware_info_test PRIVATE gtest_main glm::glm entt)
luminumbra_configure_first_party_target(hardware_info_test)

# Client decisions that need neither a window nor a GL context.
add_executable(client_services_test
    client/DynamicResolution_test.cpp
    client/PlatformServices_test.cpp
    client/StartupDisplay_test.cpp)
target_include_directories(client_services_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(client_services_test PRIVATE capture_launch_test_support gtest_main
    luminumbra_common nlohmann_json glm)
luminumbra_configure_first_party_target(client_services_test)

# The PIX branch of Profiler.h against a recording pix3.h, so it runs without the package.
add_executable(pix_profiler_test
    core/PixProfiler_test.cpp
    ../src/luminumbra_common/core/PixProfiler.cpp)
target_include_directories(pix_profiler_test PRIVATE ../src/luminumbra_common support/fake_pix)
target_compile_definitions(pix_profiler_test PRIVATE LUMINUMBRA_ENABLE_PIX_MARKERS)
target_link_libraries(pix_profiler_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(pix_profiler_test)

# Table-driven volume generation has no client, GL or world-service dependency.
add_executable(far_volume_tile_test
    common/FarVolumeTile_test.cpp)
target_include_directories(far_volume_tile_test PRIVATE ../src)
target_link_libraries(far_volume_tile_test PRIVATE far_volume_tile_test_support
    gtest_main)
luminumbra_configure_first_party_target(far_volume_tile_test)

add_executable(far_volume_mesher_test
    common/FarVolumeMesher_test.cpp
    common/FarVolumeMemory_test.cpp
    ../src/luminumbra_common/world/FarVolumeMesher.cpp)
target_include_directories(far_volume_mesher_test PRIVATE ../src)
target_link_libraries(far_volume_mesher_test PRIVATE far_volume_tile_test_support
    gtest_main)
luminumbra_configure_first_party_target(far_volume_mesher_test)

add_executable(far_volume_facade_test
    common/FarVolumeFacade_test.cpp
    common/FarVolumeFacadeMemory_test.cpp
    ../src/luminumbra_common/world/FarDensityQuantization.cpp
    ../src/luminumbra_common/world/FarVolume.cpp
    ../src/luminumbra_common/world/FarVolumeTile.cpp
    ../src/luminumbra_common/world/FarVolumeMesher.cpp)
target_include_directories(far_volume_facade_test PRIVATE ../src ../src/luminumbra_common)
target_compile_definitions(far_volume_facade_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(far_volume_facade_test PRIVATE gtest_main glm::glm nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(far_volume_facade_test)

# Focused live-field regressions use the canonical world sampler, without a client.
add_executable(far_pristine_field_test
    common/FarPristineField_test.cpp
    common/FarDensityRow_test.cpp)
target_include_directories(far_pristine_field_test PRIVATE ../src)
target_compile_definitions(far_pristine_field_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(far_pristine_field_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(far_pristine_field_test)
luminumbra_pin_fp_determinism(far_pristine_field_test)

# Compile the shared socket implementation against an isolated fake SDK, without
# requiring either SDK or replacing SDK symbols in the engine-linked test targets.
add_executable(net_sockets_transport_test
    net/net_sockets_transport_test.cpp
    ../src/luminumbra_common/net/NetSocketsTransport.cpp
)
target_include_directories(net_sockets_transport_test PRIVATE support/net_sockets ../src)
target_compile_definitions(net_sockets_transport_test PRIVATE LUMINUMBRA_ENABLE_GNS)
target_link_libraries(net_sockets_transport_test PRIVATE gtest_main spdlog::spdlog)
luminumbra_configure_first_party_target(net_sockets_transport_test)

add_executable(server_discovery_directory_test net/server_discovery_directory_test.cpp
    net/discovery_sockets_test.cpp)
target_link_libraries(server_discovery_directory_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(server_discovery_directory_test)

add_executable(protocol_v1_negotiation_test net/protocol_v1_negotiation_test.cpp)
target_include_directories(protocol_v1_negotiation_test PRIVATE ../src)
target_link_libraries(protocol_v1_negotiation_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(protocol_v1_negotiation_test)

# Sole definition of the alternate authority-profile constructor, for tests only.
set(_authority_profile_test_seam common/GameSessionAuthorityProfileTestSeam.cpp)

add_library(server_smoke_artifact_test_support STATIC
    ../src/luminumbra_server/modes/SmokeArtifact.cpp
)
target_include_directories(server_smoke_artifact_test_support PRIVATE ../src)
target_link_libraries(server_smoke_artifact_test_support PUBLIC luminumbra_common)
luminumbra_configure_first_party_target(server_smoke_artifact_test_support)

add_test(NAME PopulatedContinuationContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/gates/test_populated_continuation.py"
            "$<TARGET_FILE:luminumbra_server_app>")

# The engine with game code and content physically absent.
add_test(NAME EngineOnlyHeadlessHost
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/test/sdk/test_engine_headless.py"
            "$<TARGET_FILE:luminumbra_engine_headless>")
set_tests_properties(EngineOnlyHeadlessHost PROPERTIES TIMEOUT 300)
if(UNIX AND NOT APPLE)
    find_program(ENGINE_GRAPHICAL_XVFB_RUN xvfb-run)
    if(ENGINE_GRAPHICAL_XVFB_RUN)
        add_test(NAME EngineOnlyGraphicalHost
            COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/test/sdk/test_engine_graphical.py"
                    "$<TARGET_FILE:luminumbra_engine_graphical>" "${ENGINE_GRAPHICAL_XVFB_RUN}")
        set_tests_properties(EngineOnlyGraphicalHost PROPERTIES TIMEOUT 300
            LABELS "rendering;software-gl"
            ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;LUMINUMBRA_SHADER_CACHE=0"
            RESOURCE_LOCK luminumbra_gl_context)
    endif()
endif()

add_test(NAME ServerDiscoveryProcesses
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/gates/test_server_discovery.py"
            "$<TARGET_FILE:luminumbra_server_app>" "$<TARGET_FILE:luminumbra_directory>" -v)
set_tests_properties(ServerDiscoveryProcesses PROPERTIES TIMEOUT 900)
if(LUMINUMBRA_ENABLE_ASAN)
    # Leaves the one case that replays a whole join to the builds without ASan.
    set_property(TEST ServerDiscoveryProcesses PROPERTY ENVIRONMENT "LUMINUMBRA_TEST_ASAN=1")
endif()

add_test(NAME EditedTerrainContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/gates/test_edited_terrain.py"
            "$<TARGET_FILE:luminumbra_server_app>" -v)

add_test(NAME MovingResidencyContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/gates/test_moving_residency.py"
            "$<TARGET_FILE:luminumbra_server_app>" -v)
set_tests_properties(MovingResidencyContract PROPERTIES LABELS "streaming")

add_executable(creature_continuation_test common/CreatureContinuation_test.cpp
    common/AnimalPopulation_test.cpp
    common/GameSessionCreatures_test.cpp
    common/CreatureCoarse_test.cpp
    common/GameSessionFlight_test.cpp
    common/RegionRng_test.cpp
    ai/creature_region_gates_test.cpp
    common/DistantAdmission_test.cpp
    common/DistantPolicy_test.cpp)
target_include_directories(creature_continuation_test PRIVATE ../src)
target_compile_definitions(creature_continuation_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(creature_continuation_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(creature_continuation_test)

add_executable(biome_environment_test common/BiomeEnvironment_test.cpp)
target_include_directories(biome_environment_test PRIVATE ../src)
target_link_libraries(biome_environment_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(biome_environment_test)

add_executable(common_tests
    ${_authority_profile_test_seam}
    ${MATERIAL_REGISTRY_TEST_SOURCES}
    common/StationDiscoveryArguments_test.cpp
    common/StationDiscovery_test.cpp
    common/Crc32_test.cpp
    common/IntegerPrimitives_test.cpp
    rendering/shader_compositing_contract_test.cpp
    rendering/weather_preview_test.cpp
    common/AnimationRuntime_test.cpp
    common/AnimationClipFormat_test.cpp
    common/BodyPoseConstraints_test.cpp
    common/BiomeReverb_test.cpp
    common/DeterministicMath_test.cpp
    common/SystemConfig_test.cpp
    common/GraphicsPresets_test.cpp
    ui/graphics_settings_state_test.cpp
    common/FrameLimiter_test.cpp
    common/PlantProcgen_test.cpp
    common/NetworkSim_test.cpp
    common/ReplicationDelta_test.cpp
    common/ReplicationDeltaLoop_test.cpp
    common/EngineContracts_test.cpp
    common/ModuleLifecycle_test.cpp
    common/ResidencyContract_test.cpp
    common/SimulationIdentityContract_test.cpp
    common/FarLodStore_test.cpp
    common/FarVolumeWorld_test.cpp
    common/FarWorldAuthorityProducer_test.cpp
    common/FarWorldCapturePlan_test.cpp
    common/FarDensityJobs_test.cpp
    common/GroundBakes_test.cpp
    common/Steps_test.cpp
    common/FarFrozenObservation_test.cpp
    common/FarVolumeRuntime_test.cpp
    common/FarVolumeTierMemory_test.cpp
    rendering/FarWorldWaterMesh_test.cpp
    rendering/FarTileVertex_test.cpp
    rendering/FarVolumeRenderMesh_test.cpp
    rendering/NearTerrainRefinement_test.cpp
    rendering/FarVolumeBuildQueue_test.cpp
    rendering/FarVolumeUpload_test.cpp
    rendering/FarVolumeGpuBackend_test.cpp
    rendering/FarVolumeResidency_test.cpp
    rendering/FarWorldDrift_test.cpp
    rendering/FarWorldReplay_test.cpp
    rendering/FarWorldDiagnostics_test.cpp
    rendering/FarWorldSessionController_test.cpp
    ../src/luminumbra_client/rendering/FarWorldSessionController.cpp
    rendering/FarWorldRenderer_test.cpp
    rendering/FarWorldOwnership_test.cpp
    rendering/FarWorldDepthBias_test.cpp
    rendering/FarWorldFog_test.cpp
    rendering/FarWorldDepthPosition_test.cpp
    rendering/FarWorldCaveSelection_test.cpp
    rendering/FarWorldSurfaceTag_test.cpp
    rendering/ShaderSource_test.cpp
    ../src/luminumbra_client/rendering/ShaderSource.cpp
    rendering/ProgramBinaryCache_test.cpp
    ../src/luminumbra_client/rendering/FarWorldDiagnostics.cpp
    ../src/luminumbra_client/rendering/FarWorldRenderer.cpp
    ../src/luminumbra_client/rendering/FarVolumeHandoff.cpp
    ../src/luminumbra_client/rendering/FarWorldHandoffRenderer.cpp
    ../src/luminumbra_client/rendering/FarWorldHandoffDiagnostics.cpp
    ../src/luminumbra_client/rendering/FarWorldOwnership.cpp
    ../src/luminumbra_client/rendering/FarWorldDepthBias.cpp
    ../src/luminumbra_client/rendering/FarVolumeBuildQueue.cpp
    ../src/luminumbra_client/rendering/FarVolumeUpload.cpp
    ../src/luminumbra_client/rendering/FarVolumeGpuBackend.cpp
    ../src/luminumbra_client/rendering/FarVolumeResidency.cpp
    ../src/luminumbra_client/rendering/FarWorldWaterMesh.cpp
    ../src/luminumbra_client/rendering/FarVolumeRenderMesh.cpp
    ../src/luminumbra_client/rendering/NearTerrainRefinement.cpp
    common/FarTierTable_test.cpp
    common/FarHorizon_test.cpp
    common/FarWantedSet_test.cpp
    common/FarAuthorityOverlay_test.cpp
    common/FarEditedBake_test.cpp
    common/FarBudgetWorldSpec_test.cpp
    # Snapshot cursor restoration and destination refusal cases are discovered
    # by common_tests for both active-region settings.
    common/GameSessionHeadlessWorld_test.cpp
    common/AuthorityHashState_test.cpp
    common/GameSessionPlantPersistence_test.cpp
    common/PlantPersistence_test.cpp
    common/GameSessionLegacyFieldRoundtrip_test.cpp
    common/PlantTerrainCache_test.cpp
    common/RegionFixtureCapture_test.cpp
    # Incremental cursor layout and staged-load refusal regressions use the same discovery.
    persistence/world_state_commit_test.cpp
    common/SimBudgetTelemetry_test.cpp
    # Deterministic work ceilings and injected negative gates (issue #396).
    common/DeterministicWorkBudget_test.cpp
    common/HeavyComparison_test.cpp
    common/SimBudgetProfile_test.cpp
    common/SimBudgetEnforcement_test.cpp
    common/JobSystem_test.cpp
    common/JobWatchdog_test.cpp
    audio/AudioBankIntegrity_test.cpp
    audio/synthetic_bank_fixture.h
    common/ActivationQueueSemantics_test.cpp
    common/ActivationResidencyIndex_test.cpp
    common/WorldgenPreviewReinitRace_test.cpp
    common/MultiAnchorStreaming_test.cpp
    common/PromotionSimTruthDecoupling_test.cpp
    common/WorldDurableResidency_test.cpp
    common/WaterDeterminism_test.cpp
    common/RegionalWater_test.cpp
    common/RegionalWaterCadence_test.cpp
    common/WaterSeedInputs_test.cpp
    common/PlayerAvatar_test.cpp
    common/ReplicationProtocol_test.cpp
    common/ReplicationAdmission_test.cpp
    common/ReplicationEndpoint_test.cpp
    common/config_constant_drift_test.cpp
    common/config_hot_reload_rollback_test.cpp
    common/LockstepSession_test.cpp
    common/LockstepBackpressure_test.cpp
    common/ReplayStream_test.cpp
    common/ServerHeadlessHygiene_test.cpp
    common/SimulationClock_test.cpp
    common/SessionModule_test.cpp
    common/BodyIntentLedger_test.cpp
    persistence/BodyOwnerCodec_test.cpp
    common/BodyFeatureAdmission_test.cpp
    common/BodyProfileEpoch_test.cpp
    common/ActiveRegionLedger_test.cpp
    tools/active_regions_dump_test.cpp
    ../tools/active_regions_dump.cpp
    common/ActiveRegionPriority_test.cpp
    common/ActiveRegionScale_test.cpp
    common/ActiveRegionAcceptance_test.cpp
    common/RegionalFieldEvidence_test.cpp
    common/ActiveRegionTour_test.cpp
    common/SimulationIdentityAllocator_test.cpp
    common/PlantCreationIdentity_test.cpp
    common/SceneSolidsAllocation_test.cpp
    common/ItemCatalogue_test.cpp
    common/ItemDrop_test.cpp
    common/GroundObjectStore_test.cpp
    common/WaterShare_test.cpp
    common/FieldPageState_test.cpp
    common/FoliageFieldPages_test.cpp
    common/WorldClock_test.cpp
    common/StructurePlacement_test.cpp
    common/StructureStamping_test.cpp
    common/CultureTable_test.cpp
    common/TerrainPresetLoader_test.cpp
    common/SimulationTerrain_test.cpp
    # Body collision admission, stable geometry and frozen retry.
    physics/BodyCollisionAdmission_test.cpp
    # Body sweeps and supported motion on analytic courses.
    physics/BodySweepCourse_test.cpp
    physics/BodyContactCourse_test.cpp
    physics/BodyConformance_test.cpp
    physics/BipedFeelOracle_test.cpp
    physics/BodyWallSlide_test.cpp
    physics/HeldObjectCustody_test.cpp
    common/BodyAimTrace_test.cpp
    common/MeleePhase_test.cpp
    physics/MeleeContact_test.cpp
    ../src/luminumbra_client/player/BodyFeedback.cpp
    ../src/luminumbra_client/player/RemoteBodySounds.cpp
    # One owner per tick: the shared body step pipeline.
    common/BodyTickOwnership_test.cpp
    common/BodyStepIsolation_test.cpp
    common/BodyModuleIsolation_test.cpp
    ai/BodySourceEquivalence_test.cpp
    ai/TraversalClearanceTrace_test.cpp
    physics/TraversalPath_test.cpp
    simulation/TraversalMediumTimeline_test.cpp
    simulation/BodySoundEvents_test.cpp
    simulation/RemoteBodySounds_test.cpp
    common/KnobLayer_test.cpp
    common/LayerGraph_test.cpp
    common/WindFieldSystem_test.cpp
    common/WeatherSystem_test.cpp
    rendering/LiveStrikeTracker_test.cpp
    common/AetherFieldSystem_test.cpp
    common/AmbientDeterminismReceipt_test.cpp
    common/AmbientInputBounds_test.cpp
    common/fields_hardening_test.cpp
    common/replication_hardening_test.cpp
    common/replication_scale_test.cpp
    common/lockstep_replay_hardening_test.cpp
    net/single_port_accept_test.cpp
    net/tcp_frame_bounds_test.cpp
    net/message_receive_queue_test.cpp
    net/BodyWireRoundTrip_test.cpp
    net/single_port_host_client_integration_test.cpp
    net/runtime_tcp_hello_test.cpp
    ../src/luminumbra_server/modes/RuntimeTcpSlot.cpp
    common/world_streaming_hardening_test.cpp
    common/HydraulicErosion_test.cpp
    common/WorldStreamingState_test.cpp
    persistence/synthetic_save_fixture_test.cpp
    sim/fire_spread_test.cpp
    sim/fuel_bed_test.cpp
    sim/soil_nutrient_test.cpp
    sim/soil_fire_disease_ordering_test.cpp
    sim/pollination_test.cpp
    sim/PollinationSpatial_test.cpp
    sim/plant_disease_test.cpp
    sim/irrigation_test.cpp
    sim/lifespan_test.cpp
    sim/wildlife_foliage_test.cpp
    sim/weather_event_test.cpp
    sim/herd_alarm_test.cpp
    sim/difficulty_test.cpp
    sim/species_identity_test.cpp
    sim/creature_species_registry_test.cpp
    sim/creature_procgen_test.cpp
    sim/decomposition_test.cpp
    sim/circadian_test.cpp
    sim/territory_test.cpp
    sim/predator_pack_test.cpp
    sim/social_identity_order_test.cpp
    sim/migration_test.cpp
    sim/thirst_test.cpp
    sim/scavenging_test.cpp
    sim/steering_consumer_test.cpp
    sim/ecology_pipeline_test.cpp
    sim/ecology_hash_test.cpp
    sim/crop_lifecycle_test.cpp
    sim/PlantReproductionContinuation_test.cpp
    sim/foliage_drift_integration_test.cpp
    sim/RegionalCadenceIntegration_test.cpp
    sim/species_registry_test.cpp
    sim/movement_hardening_test.cpp
    sim/lifecycle_hardening_test.cpp
    sim/environment_hardening_test.cpp
    sim/social_hardening_test.cpp
    sim/gamelibs_hardening_test.cpp
)

# Source properties apply in this directory only: the client build has no checkpoints.
set_property(SOURCE ../src/luminumbra_client/rendering/FarVolumeResidency.cpp
    APPEND PROPERTY COMPILE_DEFINITIONS LUMINUMBRA_TEST_RESIDENCY_ADMISSION)

target_compile_definitions(common_tests PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)

target_include_directories(common_tests PRIVATE
    ../src
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# Shared body sound timeline used by common_tests and world_sounds_test_support.
add_library(body_sounds_test_support STATIC
    ../src/luminumbra_client/player/BodySounds.cpp)
target_include_directories(body_sounds_test_support PUBLIC
    ../include ../src ../src/luminumbra_client ../src/luminumbra_common)
target_link_libraries(body_sounds_test_support PUBLIC luminumbra_common)
luminumbra_configure_first_party_target(body_sounds_test_support)

target_link_libraries(common_tests PRIVATE
    program_binary_cache_test_support
    meshoptimizer
    gtest_main
    body_sounds_test_support
    luminumbra_common
    luminumbra_save_fixture_support
    server_smoke_artifact_test_support
)

# The shipping server world, compiled once for every test that boots one.
add_library(server_world_test_support STATIC
    ../src/luminumbra_server/BalancedBodies.cpp
    ../src/luminumbra_server/ServerWorldRunner.cpp
    ../src/luminumbra_server/HostSecret.cpp
    ../src/luminumbra_server/PrivateKeyFile.cpp
    ../src/luminumbra_server/ServerWorldSession.cpp
    ../src/luminumbra_server/TerrainEditRoster.cpp
)
target_include_directories(server_world_test_support PRIVATE ../src ../src/luminumbra_common)
target_link_libraries(server_world_test_support PUBLIC luminumbra_common)
luminumbra_configure_first_party_target(server_world_test_support)

# Runtime checkpoints, joins and reconnects, up to two shipping server runners.
add_executable(runtime_join_test
    ${_authority_profile_test_seam}
    common/LockstepReconnect_test.cpp
    common/LooseProps_test.cpp
    common/SceneSolids_test.cpp
    common/RuntimeCheckpoint_test.cpp
    common/LiveCombat_test.cpp
    common/PrivateKeyFile_test.cpp
    common/SessionActions_test.cpp
    common/SessionBodies_test.cpp
    common/SessionJoinProtocol_test.cpp
    common/SessionJoin_test.cpp
    common/BodyPacks_test.cpp
    common/PackMaking_test.cpp
    common/WorldContainers_test.cpp
    common/PlaceItems_test.cpp
    common/SessionDigest_test.cpp
    common/SessionJoinWorld_test.cpp
    common/SessionLink_test.cpp
    common/SessionProof_test.cpp
    common/SessionRecord_test.cpp
    common/SessionWorldRunner_test.cpp
    common/SessionHost_test.cpp
    ../src/luminumbra_server/GuestForecast.cpp
    ../src/luminumbra_server/SessionGuest.cpp
    ../src/luminumbra_server/SessionHost.cpp
)
target_include_directories(runtime_join_test PRIVATE ../src ../src/luminumbra_common)
target_compile_definitions(runtime_join_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(runtime_join_test PRIVATE
    gtest_main
    server_world_test_support
    luminumbra_common
    luminumbra_save_fixture_support
    server_smoke_artifact_test_support
)

# The client's own part of a hosted world, without a window.
add_executable(session_visit_test
    client/session_visit_test.cpp
    ../src/luminumbra_client/session/PlayerKey.cpp
    ../src/luminumbra_client/session/SessionVisit.cpp
    ../src/luminumbra_client/session/PlayTogether.cpp
    ../src/luminumbra_client/session/HostedSave.cpp
    ../src/luminumbra_client/session/VisitActions.cpp
    ../src/luminumbra_client/session/VisitScreen.cpp
)
target_include_directories(session_visit_test PRIVATE ../src ../src/luminumbra_common)
target_compile_definitions(session_visit_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(session_visit_test PRIVATE
    gtest_main
    luminumbra_session_world
    luminumbra_common
)

add_test(NAME RuntimeCheckpointSeparateProcess
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_CURRENT_SOURCE_DIR}/common/runtime_checkpoint_process.py" "$<TARGET_FILE:runtime_join_test>")
set_tests_properties(RuntimeCheckpointSeparateProcess PROPERTIES TIMEOUT 180)

add_test(NAME SessionJoinSeparateProcesses
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_CURRENT_SOURCE_DIR}/common/session_join_process.py" "$<TARGET_FILE:runtime_join_test>")
set_tests_properties(SessionJoinSeparateProcesses PROPERTIES TIMEOUT 360)

add_test(NAME LockstepReconnectSeparateProcesses
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_CURRENT_SOURCE_DIR}/common/lockstep_reconnect_process.py" "$<TARGET_FILE:runtime_join_test>")
set_tests_properties(LockstepReconnectSeparateProcesses PROPERTIES TIMEOUT 120)

if(LUMINUMBRA_ENABLE_GNS)
    set(gns_driver "${CMAKE_SOURCE_DIR}/tools/qualify/gns_matrix.py")
    add_test(NAME GnsFaultSmoke
        COMMAND "${Python3_EXECUTABLE}" -I -B "${gns_driver}" --suite ci
                --peer "$<TARGET_FILE:runtime_join_test>" --out "${CMAKE_BINARY_DIR}/gns-runs")
    set_tests_properties(GnsFaultSmoke PROPERTIES TIMEOUT 450)
    add_custom_target(gns_fault_matrix
        COMMAND "${Python3_EXECUTABLE}" -I -B "${gns_driver}" --suite full
                --peer "$<TARGET_FILE:runtime_join_test>" --out "${CMAKE_BINARY_DIR}/gns-runs"
        DEPENDS runtime_join_test
        USES_TERMINAL VERBATIM)
endif()

add_test(NAME MultiplayerEvidence
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/qualify/test_multiplayer.py")

add_test(NAME ServerSessionProcesses
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/common/server_session_process.py"
            "$<TARGET_FILE:luminumbra_server_app>" "$<IF:$<BOOL:${LUMINUMBRA_ENABLE_ASAN}>,1000,450>")
set_tests_properties(ServerSessionProcesses PROPERTIES
    TIMEOUT "$<IF:$<BOOL:${LUMINUMBRA_ENABLE_ASAN}>,1300,600>")

# Explicit capture tool: built by default, never registered with CTest discovery.
add_executable(region_fixture_capture tools/RegionFixtureCapture.cpp)
target_include_directories(region_fixture_capture PRIVATE ../src)
target_compile_definitions(region_fixture_capture PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(region_fixture_capture PRIVATE gtest luminumbra_common)
luminumbra_configure_first_party_target(region_fixture_capture)

# Full 20 km diagnostic capture, deliberately absent from CTest discovery.
add_executable(regional_field_evidence tools/RegionalFieldEvidence.cpp)
target_include_directories(regional_field_evidence PRIVATE ../src)
target_compile_definitions(regional_field_evidence PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(regional_field_evidence PRIVATE gtest luminumbra_common)
luminumbra_configure_first_party_target(regional_field_evidence)

# Explicit CPU-only tour; never registered with CTest discovery.
add_executable(active_region_tour tools/ActiveRegionTour.cpp ../tools/active_regions_dump.cpp)
target_include_directories(active_region_tour PRIVATE ../src)
target_compile_definitions(active_region_tour PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(active_region_tour PRIVATE gtest luminumbra_common)
if(MINGW)
    # The tour defines only wmain on Windows; MinGW needs the Unicode CRT startup to link it.
    target_link_options(active_region_tour PRIVATE -municode)
endif()
luminumbra_configure_first_party_target(active_region_tour)

# Frozen-water rendering exercises the client bridge and mesh implementation.
add_executable(far_frozen_water_mesh_test
    rendering/FarFrozenWaterMesh_test.cpp
    rendering/FarWaterDiagnostics.cpp
    rendering/FarWaterDiagnostics_test.cpp
)
target_compile_definitions(far_frozen_water_mesh_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(far_frozen_water_mesh_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(far_frozen_water_mesh_test)

# File-only path contracts run without a GL context or the common-library graph.
add_executable(filesystem_path_test
    common/FilesystemPath_test.cpp
    ../src/luminumbra_common/core/FilesystemPath.cpp
    ../src/luminumbra_client/app/RuntimeRoot.cpp
)
target_include_directories(filesystem_path_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(filesystem_path_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(filesystem_path_test PRIVATE gtest_main)

# Content overlays use only read-only filesystem operations.
add_executable(content_vfs_test common/ContentVfs_test.cpp)
target_include_directories(content_vfs_test PRIVATE ../src)
target_link_libraries(content_vfs_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(content_vfs_test)

# Temporary-path reservation contracts need only the filesystem and GoogleTest.
add_executable(unique_temp_path_test support/UniqueTempPath_test.cpp)
target_link_libraries(unique_temp_path_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(unique_temp_path_test)

# tree rendering (tree rendering): render-only tree LOD distance selection. The header
add_executable(game_assets_test
    tools/game_assets_test.cpp
    ../src/luminumbra_client/app/GameAssets.cpp
    ../src/luminumbra_common/core/FilesystemPath.cpp
    ../src/luminumbra_common/core/InstalledPacks.cpp
)
target_include_directories(game_assets_test PRIVATE ../src)
target_link_libraries(game_assets_test PRIVATE gtest_main nlohmann_json)

# Exercise the snapshot boundary without a renderer, device or installed asset pack.
set(kit_fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/world-content")
set(kit_fixture_script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/world_content/make_glbs.py")
add_custom_command(
    OUTPUT "${kit_fixture_dir}/near.glb" "${kit_fixture_dir}/far.glb" "${kit_fixture_dir}/readback.glb"
    COMMAND "${Python3_EXECUTABLE}" -B "${kit_fixture_script}" "${kit_fixture_dir}"
    DEPENDS "${kit_fixture_script}" "${CMAKE_SOURCE_DIR}/tools/blender/fixtures/make_fixtures.py"
            "${CMAKE_SOURCE_DIR}/tools/blender/validate_glb.py"
    VERBATIM)
set(canopy_files "${kit_fixture_dir}/canopy/views.alpha"
    "${kit_fixture_dir}/canopy/views-8.alpha" "${kit_fixture_dir}/canopy/views-12.alpha")
foreach(role stem wood crown)
    foreach(level RANGE 0 2)
        list(APPEND canopy_files "${kit_fixture_dir}/canopy/${role}_${level}.lmesh")
    endforeach()
endforeach()
set(canopy_script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/world_content/make_canopy.py")
add_custom_command(OUTPUT ${canopy_files}
    COMMAND "${Python3_EXECUTABLE}" -B "${canopy_script}" "${kit_fixture_dir}/canopy" "$<TARGET_FILE:asset_processor>"
    DEPENDS asset_processor "${canopy_script}" "${CMAKE_SOURCE_DIR}/tools/blender/fixtures/make_fixtures.py"
            "${CMAKE_SOURCE_DIR}/tools/blender/validate_glb.py"
    VERBATIM)
add_custom_target(canopy_fixture DEPENDS ${canopy_files})

set(moving_model_dir "${kit_fixture_dir}/moving_model")
set(moving_model_script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/world_content/make_moving_model.py")
set(moving_model_files "${moving_model_dir}/color.ktx2" "${moving_model_dir}/normal.ktx2"
    "${moving_model_dir}/orm.ktx2")
add_custom_command(OUTPUT ${moving_model_files}
    COMMAND "${Python3_EXECUTABLE}" -B "${moving_model_script}" "${moving_model_dir}"
            "$<TARGET_FILE:asset_processor>"
    DEPENDS asset_processor "${moving_model_script}"
    VERBATIM)
add_custom_target(moving_model_fixture DEPENDS ${moving_model_files})

set(kit_material_dir "${kit_fixture_dir}/materials")
set(kit_material_script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/world_content/make_kit_materials.py")
set(kit_material_files "${kit_material_dir}/lamp.lmesh.0.ktx2"
    "${kit_material_dir}/glass.lmesh.0.ktx2" "${kit_material_dir}/glass.lmesh.1.ktx2")
foreach(level RANGE 1 4)
    list(APPEND kit_material_files "${kit_material_dir}/lamp.lod${level}.lmesh")
endforeach()
foreach(part lamp mask glass)
    list(APPEND kit_material_files "${kit_material_dir}/${part}.lmesh"
        "${kit_material_dir}/${part}.lmesh.textures.json")
endforeach()
add_custom_command(OUTPUT ${kit_material_files}
    COMMAND "${Python3_EXECUTABLE}" -B "${kit_material_script}" "${kit_material_dir}"
            "$<TARGET_FILE:asset_processor>"
    DEPENDS asset_processor "${kit_material_script}" "${CMAKE_SOURCE_DIR}/tools/blender/test_part_admission.py"
            "${CMAKE_SOURCE_DIR}/tools/blender/fixtures/make_fixtures.py"
    VERBATIM)
add_custom_target(kit_material_fixture DEPENDS ${kit_material_files})

# Share the exact table parser across standalone engine-free audio tests.
add_library(acoustic_material_test_support STATIC
    ../src/luminumbra_client/audio/AcousticMaterialTable.cpp)
target_include_directories(acoustic_material_test_support PRIVATE ../include ../src)
target_link_libraries(acoustic_material_test_support PRIVATE nlohmann_json)
luminumbra_configure_first_party_target(acoustic_material_test_support)

# Terrain paths, head filters and traced reverb for engine-free acoustics tests.
add_library(acoustic_space_test_support STATIC
    ../src/luminumbra_client/audio/AcousticGrid.cpp
    ../src/luminumbra_client/audio/AcousticPaths.cpp
    ../src/luminumbra_client/audio/AcousticSpatializer.cpp
    ../src/luminumbra_client/audio/SteamAudioBackend.cpp)
target_include_directories(acoustic_space_test_support PUBLIC
    ../include
    ../src
    ../src/luminumbra_client)
target_link_libraries(acoustic_space_test_support PUBLIC
    luminumbra_reverb luminumbra_steam_audio glm::glm ${CMAKE_DL_LIBS})
luminumbra_configure_first_party_target(acoustic_space_test_support)

# The sound engine without luminumbra_engine/common, for standalone DSP tests.
add_library(sound_engine_test_support STATIC
    ../src/luminumbra_client/audio/AudioDeviceRecovery.cpp
    ../src/luminumbra_client/audio/AudioOutput.cpp
    ../src/luminumbra_client/audio/MiniaudioOutputDevice.cpp
    ../src/luminumbra_client/audio/SoundClips.cpp
    ../src/luminumbra_client/audio/SoundEvents.cpp
    ../src/luminumbra_client/audio/SoundFileDecoder.cpp
    ../src/luminumbra_client/audio/SoundMixer.cpp
    ../src/luminumbra_client/audio/SpeechClock.cpp
    ../src/luminumbra_client/audio/SpeechPlayback.cpp
    ../src/luminumbra_client/audio/SpeechSound.cpp
    ../src/luminumbra_client/audio/VoicePackStore.cpp
    ../src/luminumbra_client/audio/VoiceMaskFilter.cpp
    ../src/luminumbra_client/audio/VoiceTakeChooser.cpp
    ../src/luminumbra_client/audio/VoicePerformance.cpp)
target_include_directories(sound_engine_test_support PUBLIC
    ../include
    ../src
    ../src/luminumbra_client)
target_link_libraries(sound_engine_test_support PUBLIC miniaudio nlohmann_json glm::glm)
luminumbra_configure_first_party_target(sound_engine_test_support)

add_executable(headless_audio_harness_test
    audio/headless_audio_harness_test.cpp
    audio/sound_engine_wiring_test.cpp
    ../src/luminumbra_client/audio/HeadlessAudioHarness.cpp)
target_link_libraries(headless_audio_harness_test PRIVATE
    gtest_main luminumbra_audio luminumbra_common)
luminumbra_deploy_steam_audio(headless_audio_harness_test)
target_compile_definitions(headless_audio_harness_test PRIVATE
    LUMINUMBRA_ACOUSTIC_MATERIALS="${CMAKE_SOURCE_DIR}/data/audio/acoustic_materials.json")
luminumbra_configure_first_party_target(headless_audio_harness_test)

# Link the client library: Mesh now uploads through the RHI scene geometry.
add_executable(world_content_kit_test
    rendering/canopy_test.cpp
    rendering/canopy_surface_test.cpp
    rendering/cover_surface_test.cpp
    rendering/generated_trees_test.cpp
    client/world_content_kit_test.cpp
    audio/part_audio_test.cpp
    support/AllocationScope.cpp)
add_custom_target(world_content_fixture DEPENDS
    "${kit_fixture_dir}/near.glb" "${kit_fixture_dir}/far.glb" "${kit_fixture_dir}/readback.glb")
add_dependencies(canopy_fixture world_content_fixture)
add_dependencies(world_content_kit_test canopy_fixture)
target_compile_definitions(world_content_kit_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}" KIT_FIXTURE_DIR="${kit_fixture_dir}")
target_include_directories(world_content_kit_test PRIVATE ../src ../src/luminumbra_client)
target_include_directories(world_content_kit_test SYSTEM PRIVATE ../vendor/cgltf)
target_link_libraries(world_content_kit_test PRIVATE gtest luminumbra_client)
luminumbra_configure_first_party_target(world_content_kit_test)
add_test(NAME WorldContentKit COMMAND world_content_kit_test)
set_tests_properties(WorldContentKit PROPERTIES TIMEOUT 30)

add_executable(surface_weather_test common/SurfaceWeather_test.cpp)
target_include_directories(surface_weather_test PRIVATE ../src)
target_link_libraries(surface_weather_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(surface_weather_test)
luminumbra_pin_fp_determinism(surface_weather_test)
add_test(NAME SurfaceWeather COMMAND surface_weather_test)

# Use the same static geometry and lighting passes as the live developer panel.
set(_browser_fixture "${CMAKE_CURRENT_BINARY_DIR}/kit-browser")
add_executable(kit_browser_test client/kit_browser_test.cpp
    rendering/cluster_lod_test.cpp
    ../src/luminumbra_client/rendering/rhi/gl/StaticPreview.cpp
    ../src/luminumbra_client/rendering/static_preview/StaticRenderer.cpp)
target_include_directories(kit_browser_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(kit_browser_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}" KIT_BROWSER_FIXTURE="${_browser_fixture}")
target_link_libraries(kit_browser_test PRIVATE gtest_main luminumbra_client kit_texture)
add_dependencies(kit_browser_test asset_processor)
luminumbra_configure_first_party_target(kit_browser_test)
add_test(NAME KitBrowserFixture COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/world_content/kit_browser.py"
    "${_browser_fixture}" "$<TARGET_FILE:asset_processor>")
set_tests_properties(KitBrowserFixture PROPERTIES FIXTURES_SETUP kit_browser
    LABELS "assets;tools" TIMEOUT 30)
add_test(NAME KitBrowserModel COMMAND kit_browser_test --gtest_filter=KitBrowser.*)
add_test(NAME ClusterLod COMMAND kit_browser_test --gtest_filter=ClusterLod.*)
set_tests_properties(KitBrowserModel PROPERTIES FIXTURES_REQUIRED kit_browser
    LABELS "assets;rendering" TIMEOUT 30)

# World entry from an installed kit pack, staged from code. No renderer or device.
set(_world_kit_fixture "${CMAKE_CURRENT_BINARY_DIR}/world-kit")
add_executable(world_kits_test client/world_kits_test.cpp)
target_include_directories(world_kits_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(world_kits_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}" WORLD_KIT_FIXTURE="${_world_kit_fixture}")
target_link_libraries(world_kits_test PRIVATE gtest_main luminumbra_client)
add_dependencies(world_kits_test asset_processor)
luminumbra_configure_first_party_target(world_kits_test)
add_test(NAME WorldKitFixture COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/world_content/world_kit.py"
    "${_world_kit_fixture}" "$<TARGET_FILE:asset_processor>")
set_tests_properties(WorldKitFixture PROPERTIES FIXTURES_SETUP world_kit
    LABELS "assets;tools" TIMEOUT 60)
add_test(NAME WorldKits COMMAND world_kits_test)
set_tests_properties(WorldKits PROPERTIES FIXTURES_REQUIRED world_kit
    LABELS "assets;rendering" TIMEOUT 60)
if(UNIX AND NOT APPLE)
    find_program(KIT_BROWSER_XVFB_RUN xvfb-run)
    if(KIT_BROWSER_XVFB_RUN)
        # -noreset keeps the private server up between clients, as for the other Xvfb tests.
        add_test(NAME KitBrowserCapture COMMAND "${KIT_BROWSER_XVFB_RUN}" -a
            -s "-screen 0 640x480x24 -noreset"
            "$<TARGET_FILE:kit_browser_test>" --gtest_filter=KitBrowserCapture.*)
        set_tests_properties(KitBrowserCapture PROPERTIES FIXTURES_REQUIRED kit_browser
            LABELS "rendering;software-gl" TIMEOUT 30
            ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;LP_NUM_THREADS=2"
            RESOURCE_LOCK luminumbra_gl_context)
    endif()
endif()

# Physical material registry: strict data load, bank-backed audio fallbacks, burn seeds.
add_executable(physical_material_test materials/physical_material_test.cpp)
target_compile_definitions(physical_material_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(physical_material_test PRIVATE ../src)
target_link_libraries(physical_material_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(physical_material_test)
add_test(NAME PhysicalMaterial COMMAND physical_material_test)

# Deferred decals: manifest schema, deterministic stamp placement, per-frame cap, atlas bake.
add_executable(decal_stamps_test materials/decal_stamps_test.cpp)
target_compile_definitions(decal_stamps_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(decal_stamps_test PRIVATE ../src)
target_link_libraries(decal_stamps_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(decal_stamps_test)
add_test(NAME DecalStamps COMMAND decal_stamps_test)
add_test(NAME BlenderExportParityPython COMMAND "${Python3_EXECUTABLE}" -B
    ${CMAKE_SOURCE_DIR}/tools/blender/test_check_export_parity.py)
# Delivered creature models (#2257): the gate on the tracked tree, then the gate's own refusals.
add_test(NAME CreatureModelAdmission COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/assets/validate_creature.py" --repository "${CMAKE_SOURCE_DIR}")
add_test(NAME CreatureModelGate COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/assets/test_validate_creature.py")
set_tests_properties(CreatureModelAdmission CreatureModelGate PROPERTIES
    LABELS "tools" TIMEOUT 120)
# The isolated reader relies on Linux descriptor traversal, alarms and address-space limits.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME ItemContractAdmission COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/assets/check_item_index.py" --repository "${CMAKE_SOURCE_DIR}")
    add_test(NAME ItemContractIndex COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/assets/test_check_item_index.py")
    add_test(NAME ItemContractRules COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/assets/test_check_item.py")
    add_test(NAME ItemContractEvidence COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/assets/test_item_admission.py")
    add_test(NAME ItemContractPublication COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/assets/test_item_submission.py")
    add_test(NAME ItemContractPublisher COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/assets/test_item_publisher.py"
        --processor "$<TARGET_FILE:asset_processor>")
    # The shared hand standard (#3053): crafted good and bad hands and items.
    add_test(NAME HandStandard COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/assets/test_hand_standard.py")
    set_tests_properties(ItemContractAdmission ItemContractIndex ItemContractRules
        ItemContractEvidence ItemContractPublication ItemContractPublisher HandStandard PROPERTIES
        LABELS "tools" TIMEOUT 120 ENVIRONMENT "OPENBLAS_NUM_THREADS=1;OMP_NUM_THREADS=1")
endif()
add_test(NAME AudioDependencyRecord COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/check_audio_dependencies.py" --repository "${CMAKE_SOURCE_DIR}")
add_test(NAME AudioDependencyGate COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/test_check_audio_dependencies.py")
add_test(NAME SteamAudioStaging COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/test_stage_steam_audio.py")
set_tests_properties(AudioDependencyRecord AudioDependencyGate SteamAudioStaging PROPERTIES
    LABELS "audio;tools" TIMEOUT 60)
add_test(NAME VoicePerformanceFormat COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/test_voice_perf.py")
add_test(NAME VoicePackValidator COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/test_voice_pack.py")
add_test(NAME VoicePackExport COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/test_voice_export.py")
set_tests_properties(VoicePerformanceFormat VoicePackValidator VoicePackExport PROPERTIES
    LABELS "audio;tools" TIMEOUT 180 ENVIRONMENT "OPENBLAS_NUM_THREADS=1;OMP_NUM_THREADS=1")
# The guard that speech code knows no name of any pack (#3055); the pack is made by the test.
add_test(NAME SpeechNoNamesGuard COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/test_check_speech_no_names.py")
set_tests_properties(SpeechNoNamesGuard PROPERTIES LABELS "audio;tools" TIMEOUT 60)
# The mask filter fit (#3055), on a pair made by a known transform.
add_test(NAME VoiceMaskFit COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/audio/test_voice_mask_fit.py")
set_tests_properties(VoiceMaskFit PROPERTIES LABELS "audio;tools" TIMEOUT 120
    ENVIRONMENT "OPENBLAS_NUM_THREADS=1;OMP_NUM_THREADS=1")
add_test(NAME WorldContentKitDetail COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/assets/test_asset_kit.py" --checker "$<TARGET_FILE:world_content_kit_test>"
    --processor "$<TARGET_FILE:asset_processor>")
add_test(NAME WorldContentKitLodGeneration COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/assets/test_kit_lods.py" --processor "$<TARGET_FILE:asset_processor>"
    --checker "$<TARGET_FILE:world_content_kit_test>")
add_test(NAME WorldContentKitMaterialLibrary COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/assets/test_matlib.py" --processor "$<TARGET_FILE:asset_processor>")
if(TARGET luminumbra_render_static AND UNIX AND NOT APPLE)
    set(matlib_fixture "${CMAKE_CURRENT_BINARY_DIR}/matlib")
    add_custom_command(OUTPUT "${matlib_fixture}/pin" "${matlib_fixture}/part.lmesh"
                              "${matlib_fixture}/part.lmesh.matlib.json"
        BYPRODUCTS "${matlib_fixture}/legacy.lmesh" "${matlib_fixture}/legacy.lmesh.matlib.json"
                   "${matlib_fixture}/missing.lmesh" "${matlib_fixture}/missing.lmesh.matlib.json"
                   "${matlib_fixture}/linear.lmesh" "${matlib_fixture}/linear.lmesh.matlib.json"
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_matlib.py"
                --processor "$<TARGET_FILE:asset_processor>" --render-fixture "${matlib_fixture}"
        DEPENDS asset_processor "${CMAKE_SOURCE_DIR}/tools/assets/test_matlib.py"
                "${CMAKE_SOURCE_DIR}/tools/assets/make_matlib_seed.py"
                "${CMAKE_SOURCE_DIR}/tools/blender/fixtures/make_fixtures.py"
                "${CMAKE_SOURCE_DIR}/data/common/physical_materials.json" VERBATIM)
    add_executable(matlib_render_test rendering/matlib_render_test.cpp "${matlib_fixture}/pin")
    target_include_directories(matlib_render_test PRIVATE ../src ../src/luminumbra_client)
    target_compile_definitions(matlib_render_test PRIVATE MATLIB_ROOT="${CMAKE_SOURCE_DIR}"
        MATLIB_FIXTURE="${matlib_fixture}" MATLIB_REGISTRY="${CMAKE_SOURCE_DIR}/data/common/physical_materials.json")
    target_link_libraries(matlib_render_test PRIVATE luminumbra_matlib luminumbra_render_static
        luminumbra_prefab_runtime physical_material_test_support gtest_main glad glm nlohmann_json)
    luminumbra_configure_first_party_target(matlib_render_test)
    add_test(NAME MaterialLibrarySoftwareGL COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/static_preview/run_software_gl.py"
        --binary "$<TARGET_FILE:matlib_render_test>" --profile matlib --xvfb "${STATIC_PREVIEW_XVFB}")
    set_tests_properties(MaterialLibrarySoftwareGL PROPERTIES LABELS "rendering;software-gl")
endif()
add_test(NAME WorldContentKitPartAdmission COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_part_admission.py" --processor "$<TARGET_FILE:asset_processor>")
add_test(NAME WorldContentKitTextures COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_kit_textures.py" --processor "$<TARGET_FILE:asset_processor>")
if(TARGET luminumbra_render_static AND UNIX AND NOT APPLE)
    add_executable(kit_texture_render_test rendering/kit_texture_render_test.cpp)
    target_include_directories(kit_texture_render_test PRIVATE ../src)
    target_link_libraries(kit_texture_render_test PRIVATE luminumbra_render_static glm)
    target_compile_definitions(kit_texture_render_test PRIVATE KIT_SHADER_ROOT="${CMAKE_SOURCE_DIR}")
    luminumbra_configure_first_party_target(kit_texture_render_test)
    add_dependencies(kit_texture_render_test asset_processor)
    # Like the GL gtests, this uses the display CTest runs under (CI wraps CTest
    # in one Xvfb with -noreset) and forces llvmpipe for the declared tolerance.
    add_test(NAME WorldContentKitTextureSoftwareGL COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tools/blender/test_kit_textures.py" --processor "$<TARGET_FILE:asset_processor>"
        --render "$<TARGET_FILE:kit_texture_render_test>")
    set_tests_properties(WorldContentKitTextureSoftwareGL PROPERTIES
        ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe;LUMINUMBRA_SHADER_CACHE=0"
        LABELS "rendering;software-gl" RESOURCE_LOCK luminumbra_gl_context)
endif()
add_test(NAME BlenderQualifyExportsPython COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 1/2 QualificationTests)
add_test(NAME BlenderQualifyExportsPart2Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 2/2 QualificationTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart1Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 1/8 TwoVersionTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart2Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 2/8 TwoVersionTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart3Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 3/8 TwoVersionTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart4Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 4/8 TwoVersionTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart5Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 5/8 TwoVersionTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart6Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 6/8 TwoVersionTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart7Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 7/8 TwoVersionTests)
add_test(NAME BlenderQualifyExportsTwoVersionPart8Python COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_qualify_exports.py" --processor "$<TARGET_FILE:asset_processor>"
    --shard 8/8 TwoVersionTests)

# Discover kits from the reviewed catalog at test time. Keep acquisition out
# of configure, the default build and the game startup path.
add_dependencies(world_content_kit_test asset_processor)
add_test(NAME WorldContentKitBundles
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_parts_library.py")
add_test(NAME CoverSurfaceChecker
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_cover_surface.py")
add_test(NAME CharacterKitCompiler
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_character_kit.py")
add_test(NAME GoldenPathTracks
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/golden_path/test_tracks.py")
add_test(NAME WorldContentKitWorldProfile
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_prepare_kit_browser.py")
add_test(NAME WorldContentKitTurntableMetrics
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_kit_turntable.py"
            TurntableMetrics)
add_test(NAME WorldContentKitMeshopt
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_meshopt_bundle.py"
            --processor "$<TARGET_FILE:asset_processor>")
add_test(NAME WorldContentKitMeshoptAdmission
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_meshopt_bundle.py"
            --processor "$<TARGET_FILE:asset_processor>" --checker "$<TARGET_FILE:world_content_kit_test>"
            MeshoptBundle.test_pinned_bundle MeshoptBundle.test_prop_bundle)
set(kit_visual_options)
if(TARGET kit_turntable)
    set(kit_visual_options --renderer "$<TARGET_FILE:kit_turntable>"
        --lod-reports "${CMAKE_BINARY_DIR}/test-artifacts/kit-lod-visual")
endif()
add_test(NAME WorldContentKitAdmission
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/parts_library.py" admit
            --root "${CMAKE_BINARY_DIR}/parts-library"
            --checker "$<TARGET_FILE:world_content_kit_test>"
            --processor "$<TARGET_FILE:asset_processor>" ${kit_visual_options})

if(TARGET kit_turntable)
    add_dependencies(world_content_kit_test kit_turntable)
    add_test(NAME WorldContentKitLodVisual
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_kit_lod_visual.py"
                --processor "$<TARGET_FILE:asset_processor>" --renderer "$<TARGET_FILE:kit_turntable>")
    set_tests_properties(WorldContentKitLodVisual PROPERTIES
        LABELS "rendering;software-gl" RESOURCE_LOCK luminumbra_gl_context)
    add_test(NAME WorldContentKitTurntableControls
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/test_kit_turntable.py"
                --processor "$<TARGET_FILE:asset_processor>" --renderer "$<TARGET_FILE:kit_turntable>"
                Turntable)
    # Reuse this run's verified LOD counts on the same CI shard. The Linux GCC
    # test-evidence artifact includes both sets of reports.
    set_tests_properties(WorldContentKitAdmission PROPERTIES
        FIXTURES_SETUP kit_admission RESOURCE_LOCK luminumbra_gl_context)
    add_test(NAME WorldContentKitTurntable
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/assets/kit_turntable.py"
                --root "${CMAKE_BINARY_DIR}/parts-library"
                --lod-reports "${CMAKE_BINARY_DIR}/test-artifacts/kit-lod-visual"
                --output "${CMAKE_BINARY_DIR}/test-artifacts/kit-turntables"
                --processor "$<TARGET_FILE:asset_processor>" --renderer "$<TARGET_FILE:kit_turntable>")
    set_tests_properties(WorldContentKitTurntable PROPERTIES FIXTURES_REQUIRED kit_admission)
    set_tests_properties(WorldContentKitTurntable WorldContentKitTurntableControls
        PROPERTIES LABELS "rendering;software-gl" RESOURCE_LOCK luminumbra_gl_context)
endif()

# Tree LOD selection remains independent of content acquisition.
# under test (src/luminumbra_client/rendering/TreeLod.h) is OpenGL-free pure logic,
# so this target needs no client lib / GL link -- just the include root + gtest.
add_executable(tree_lod_test
    rendering/tree_lod_test.cpp
    rendering/StaticPropSpatialIndex_test.cpp
)

target_include_directories(tree_lod_test PRIVATE
../src
)

target_link_libraries(tree_lod_test PRIVATE
    gtest_main
)

# Rendering defaults and override parsing are pure headers (no client/GL link).
add_executable(rendering_defaults_test rendering/RenderingDefaults_test.cpp)
target_include_directories(rendering_defaults_test PRIVATE ../src)
target_link_libraries(rendering_defaults_test PRIVATE gtest_main glm::glm nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(rendering_defaults_test)

add_executable(look_model_test rendering/look_model_test.cpp)
target_link_libraries(look_model_test PRIVATE gtest_main luminumbra_look_model)
luminumbra_configure_first_party_target(look_model_test)

# GL-free tiered raster reflection and probe fallback model.
add_executable(raster_reflections_test rendering/raster_reflections_test.cpp)
target_link_libraries(raster_reflections_test PRIVATE gtest_main luminumbra_hybrid_lighting)
luminumbra_configure_first_party_target(raster_reflections_test)

# Render-owned history and reconstruction contracts need no client or graphics device.
add_library(motion_fixture_support STATIC
    rendering/motion_capture.h
    ../src/luminumbra_client/rendering/MotionFixtures.cpp
    ../src/luminumbra_client/rendering/GhostingMetrics.cpp)
target_include_directories(motion_fixture_support PUBLIC ../src)
target_link_libraries(motion_fixture_support PUBLIC glm::glm)
luminumbra_configure_first_party_target(motion_fixture_support)

add_executable(motion_history_test
    support/AllocationScope.cpp
    rendering/render_history_test.cpp
    rendering/motion_vectors_test.cpp
    rendering/motion_fixtures_test.cpp
    rendering/ghosting_metrics_test.cpp
    rendering/foliage_sway_test.cpp
    rendering/water_motion_test.cpp)
target_include_directories(motion_history_test PRIVATE ../src ../include)
target_compile_definitions(motion_history_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(motion_history_test PRIVATE
    gtest_main entt motion_fixture_support glm::glm nlohmann_json::nlohmann_json
    asset_import_test_support)
luminumbra_configure_first_party_target(motion_history_test)
luminumbra_stamp_performance_executable(motion_history_test)
add_test(NAME DrawHistoryInventory COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/rendering/test_draw_history_inventory.py")
add_test(NAME MotionThresholdRatchet COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/rendering/test_motion_thresholds.py")
add_test(NAME TransparencyMotionPlan COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/rendering/test_transparency_motion_plan.py")
set_tests_properties(TransparencyMotionPlan PROPERTIES TIMEOUT 30)
add_test(NAME WildlifeNormalPlayWiring COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/rendering/test_wildlife_normal_play_wiring.py")
set_tests_properties(WildlifeNormalPlayWiring PROPERTIES LABELS "rendering;tools" TIMEOUT 30)
add_test(NAME FoliageMotionWiring COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/rendering/test_foliage_motion_wiring.py")
set_tests_properties(FoliageMotionWiring PROPERTIES LABELS "rendering;tools" TIMEOUT 30)
add_test(NAME ParticleMotionWiring COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/rendering/test_particle_motion_wiring.py")
set_tests_properties(ParticleMotionWiring PROPERTIES LABELS "rendering;tools" TIMEOUT 30)
add_test(NAME EffectHostWiring COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/rendering/test_effect_host_wiring.py")
set_tests_properties(EffectHostWiring PROPERTIES LABELS "rendering;tools" TIMEOUT 30)

# Render-owned history isolation proof against simulation, replay, and lockstep hashes.
add_executable(render_history_ownership_test
    rendering/render_history_ownership_test.cpp)
target_include_directories(render_history_ownership_test PRIVATE ../src)
target_compile_definitions(render_history_ownership_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(render_history_ownership_test PRIVATE
    gtest_main luminumbra_common glm::glm)
luminumbra_configure_first_party_target(render_history_ownership_test)

# Software-GL particle motion vector and zero-allocation history tests.
add_executable(particle_motion_test
    support/AllocationScope.cpp
    rendering/particle_motion_test.cpp)
target_compile_definitions(particle_motion_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(particle_motion_test PRIVATE
    ../src
    ../src/luminumbra_client)
target_link_libraries(particle_motion_test PRIVATE
    gtest_main
    luminumbra_client
    motion_fixture_support
    nlohmann_json::nlohmann_json
    glfw
    glad)
if(WIN32)
    target_link_libraries(particle_motion_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(particle_motion_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(particle_motion_test PRIVATE OpenGL::GL)
endif()
luminumbra_configure_first_party_target(particle_motion_test)
luminumbra_stamp_performance_executable(particle_motion_test)

# Native sweep deck scoring uses display pixels without a client or GL link.
add_executable(sky_deck_metrics_test rendering/sky_deck_metrics_test.cpp)
target_include_directories(sky_deck_metrics_test PRIVATE ../src)
target_link_libraries(sky_deck_metrics_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(sky_deck_metrics_test)

# GL-free lighting and reference ray contracts.
add_library(lighting_settings_test_support STATIC
    ../src/luminumbra_client/rendering/LightingSettings.cpp)
target_include_directories(lighting_settings_test_support PUBLIC ../src ../src/luminumbra_client)
target_link_libraries(lighting_settings_test_support PUBLIC Luminumbra::ModuleContracts)
luminumbra_configure_first_party_target(lighting_settings_test_support)

add_executable(lighting_capabilities_test rendering/lighting_capabilities_test.cpp)
target_link_libraries(lighting_capabilities_test PRIVATE gtest_main luminumbra_hybrid_lighting)
luminumbra_configure_first_party_target(lighting_capabilities_test)

add_executable(lighting_settings_test rendering/lighting_settings_test.cpp)
target_link_libraries(lighting_settings_test PRIVATE gtest_main lighting_settings_test_support luminumbra_hybrid_lighting)
luminumbra_configure_first_party_target(lighting_settings_test)

add_executable(lighting_runtime_test
    rendering/lighting_runtime_test.cpp
    ../src/luminumbra_client/rendering/LightingReport.cpp
    ../src/luminumbra_client/rendering/LightingRuntime.cpp)
target_link_libraries(lighting_runtime_test PRIVATE
    gtest_main lighting_settings_test_support luminumbra_hybrid_lighting luminumbra_look_model glm::glm)
luminumbra_configure_first_party_target(lighting_runtime_test)

add_executable(light_and_effect_submission_test rendering/light_and_effect_submission_test.cpp)
target_link_libraries(light_and_effect_submission_test PRIVATE gtest_main Luminumbra::ModuleContracts)
luminumbra_configure_first_party_target(light_and_effect_submission_test)

add_executable(dlss_ray_reconstruction_test rendering/dlss_ray_reconstruction_test.cpp)
target_compile_definitions(dlss_ray_reconstruction_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(dlss_ray_reconstruction_test PRIVATE
    gtest_main luminumbra_hybrid_lighting
    motion_fixture_support nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(dlss_ray_reconstruction_test)
luminumbra_pin_fp_determinism(dlss_ray_reconstruction_test)

add_executable(rhi_acceleration_structure_test rendering/rhi_acceleration_structure_test.cpp)
target_link_libraries(rhi_acceleration_structure_test PRIVATE gtest_main luminumbra_hybrid_lighting)
luminumbra_configure_first_party_target(rhi_acceleration_structure_test)
luminumbra_pin_fp_determinism(rhi_acceleration_structure_test)

add_executable(hybrid_rt_shadows_test rendering/hybrid_rt_shadows_test.cpp)
target_link_libraries(hybrid_rt_shadows_test PRIVATE gtest_main luminumbra_hybrid_lighting)
luminumbra_configure_first_party_target(hybrid_rt_shadows_test)
luminumbra_pin_fp_determinism(hybrid_rt_shadows_test)

add_executable(hybrid_rt_reflections_test rendering/hybrid_rt_reflections_test.cpp)
target_link_libraries(hybrid_rt_reflections_test PRIVATE gtest_main luminumbra_hybrid_lighting)
luminumbra_configure_first_party_target(hybrid_rt_reflections_test)
luminumbra_pin_fp_determinism(hybrid_rt_reflections_test)

add_executable(nrd_denoiser_test rendering/nrd_denoiser_test.cpp)
target_link_libraries(nrd_denoiser_test PRIVATE gtest_main luminumbra_hybrid_lighting)
luminumbra_configure_first_party_target(nrd_denoiser_test)
luminumbra_pin_fp_determinism(nrd_denoiser_test)

add_executable(sky_band_metrics_test rendering/sky_band_metrics_test.cpp)
target_include_directories(sky_band_metrics_test PRIVATE ../src)
target_link_libraries(sky_band_metrics_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(sky_band_metrics_test)

# GL-free L2 spherical harmonics sky irradiance and camera-invariant cave indirect light.
add_library(sky_irradiance_test_support STATIC
    ../src/luminumbra_client/rendering/SkyIrradiance.cpp)
target_include_directories(sky_irradiance_test_support PUBLIC ../src)
target_link_libraries(sky_irradiance_test_support PUBLIC glm::glm)
luminumbra_configure_first_party_target(sky_irradiance_test_support)
luminumbra_pin_fp_determinism(sky_irradiance_test_support)

add_executable(sky_irradiance_test rendering/sky_irradiance_test.cpp)
target_link_libraries(sky_irradiance_test PRIVATE gtest_main sky_irradiance_test_support)
luminumbra_configure_first_party_target(sky_irradiance_test)
luminumbra_pin_fp_determinism(sky_irradiance_test)

add_executable(hybrid_rt_gi_test rendering/hybrid_rt_gi_test.cpp)
target_link_libraries(hybrid_rt_gi_test PRIVATE
    gtest_main luminumbra_hybrid_rt_gi luminumbra_look_model
    luminumbra_hybrid_lighting sky_irradiance_test_support)
luminumbra_configure_first_party_target(hybrid_rt_gi_test)
luminumbra_pin_fp_determinism(hybrid_rt_gi_test)

add_executable(water_mesh_audit_test rendering/water_mesh_audit_test.cpp)
target_include_directories(water_mesh_audit_test PRIVATE ../src)
target_link_libraries(water_mesh_audit_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(water_mesh_audit_test)

# Capture codecs, bounded draw registry, filesystem publication and modeled GL target lifecycle.
# GL-free native capture verdict regressions; no renderer or GL runtime.
add_library(frame_health_test_support STATIC
    ../src/luminumbra_client/rendering/FrameHealth.cpp
    ../src/luminumbra_client/rendering/CaptureVerdict.cpp)
target_include_directories(frame_health_test_support PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(frame_health_test_support PUBLIC nlohmann_json::nlohmann_json luminumbra_common)
luminumbra_configure_first_party_target(frame_health_test_support)

add_executable(capture_verdict_test rendering/capture_verdict_test.cpp)
target_include_directories(capture_verdict_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(capture_verdict_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(capture_verdict_test PRIVATE gtest_main nlohmann_json::nlohmann_json luminumbra_common capture_launch_test_support frame_health_test_support)
luminumbra_configure_first_party_target(capture_verdict_test)

# Frame diagnostics and render graph planning require no GL context.
add_executable(frame_health_test
    rendering/frame_health_test.cpp
    rendering/render_graph_frame_test.cpp)
target_include_directories(frame_health_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(frame_health_test PRIVATE gtest_main frame_health_test_support)
luminumbra_configure_first_party_target(frame_health_test)

add_executable(capture_manifest_test
    rendering/capture_manifest_test.cpp
    rendering/diagnostic_capture_test.cpp
    ../src/luminumbra_client/rendering/rhi/gl/DiagnosticStorage.cpp
    rendering/temporal_audit_test.cpp
    rendering/temporal_sequence_test.cpp
    ../src/luminumbra_client/rendering/CaptureManifest.cpp)
target_include_directories(capture_manifest_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(capture_manifest_test PRIVATE
    capture_launch_test_support
    gl_debug_groups_test_support
    gtest_main nlohmann_json::nlohmann_json luminumbra_common glad)
luminumbra_configure_first_party_target(capture_manifest_test)

# GL-free feature selection, runtime resolution and capability manifest contracts.
add_executable(capture_feature_profile_test
    rendering/capture_feature_profile_test.cpp
    rendering/capture_feature_policy_test.cpp)
target_include_directories(capture_feature_profile_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(capture_feature_profile_test PRIVATE
    capture_profile_test_support
    gtest_main luminumbra_common nlohmann_json glm)
luminumbra_configure_first_party_target(capture_feature_profile_test)

# GL-free sweep pins, profile refusal and continuous exact-tick transport protocol.
add_executable(temporal_sweep_test
    rendering/temporal_sweep_test.cpp)
target_include_directories(temporal_sweep_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(temporal_sweep_test PRIVATE
    capture_profile_test_support command_registry_test_support
    gtest_main luminumbra_common nlohmann_json glm)
luminumbra_configure_first_party_target(temporal_sweep_test)

# GL-free completed-frame bundle publication and runtime admission contracts.
add_executable(diagnostic_bundle_test
    rendering/diagnostic_bundle_test.cpp)
target_include_directories(diagnostic_bundle_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(diagnostic_bundle_test PRIVATE
    capture_launch_test_support
    gtest_main luminumbra_common nlohmann_json glm)
# Bundle tests may read checked-in sources relative to the checkout.
target_compile_definitions(diagnostic_bundle_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(diagnostic_bundle_test)
# This is the only strict first-party translation unit that compiles std::regex.
# GCC 13 reports a false maybe-uninitialized inside libstdc++'s regex compiler at
# -O1 under ASan, so demote it to a warning for this source only.
if(LUMINUMBRA_ENABLE_ASAN AND NOT MSVC)
  set_source_files_properties(rendering/diagnostic_bundle_test.cpp PROPERTIES
    COMPILE_OPTIONS
    "$<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:GNU>>:-Wno-error=maybe-uninitialized>")
endif()

# GL-free clustered forward-plus local light assignment and reference shading.
add_executable(clustered_lights_test
    rendering/clustered_lights_test.cpp
    ../src/luminumbra_client/rendering/ClusteredLights.cpp
)
target_include_directories(clustered_lights_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(clustered_lights_test PRIVATE gtest_main glm::glm)
luminumbra_configure_first_party_target(clustered_lights_test)
luminumbra_pin_fp_determinism(clustered_lights_test)

add_executable(storm_lighting_test rendering/storm_lighting_test.cpp)
target_include_directories(storm_lighting_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(storm_lighting_test PRIVATE gtest_main luminumbra_client_qa)
luminumbra_configure_first_party_target(storm_lighting_test)
luminumbra_pin_fp_determinism(storm_lighting_test)

#  far-field impostors: the hemi-octahedral view<->tile mapping math (GL-free,
# the shared source of truth for the atlas bake + the impostor shader).
add_executable(octa_impostor_test
    rendering/octa_impostor_test.cpp
)

target_include_directories(octa_impostor_test PRIVATE
    ../src
    ../include
)

target_link_libraries(octa_impostor_test PRIVATE
    gtest_main
    glm
    nlohmann_json
    entt
)

# the mixer/ducking envelope math. The header under test
# (src/luminumbra_client/audio/MixerModel.h) is a pure dependency-free header
# (no miniaudio, no audio device, no GL) -- same shape as tree_lod_test: just
# the include roots + gtest, safe in the default CPU lane.
add_executable(mixer_model_test
    audio/mixer_model_test.cpp
)

target_include_directories(mixer_model_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(mixer_model_test PRIVATE
    gtest_main
)

# Pure C++20 voice management, ducking, limiter, and mix preset policy tests
# (src/luminumbra_client/audio/VoiceMixPolicy.h — dependency-free, CPU-only,
# no miniaudio, no audio device, no GL).
add_executable(voice_mix_policy_test
    audio/voice_mix_policy_test.cpp
)

target_include_directories(voice_mix_policy_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(voice_mix_policy_test PRIVATE
    gtest_main
)

luminumbra_configure_first_party_target(voice_mix_policy_test)

# Prop combustion, dry 48 kHz mix and CPU surface readback need no kit or device.
# The frame audio state owns the cave survey, which only the client library provides.
add_executable(prop_feedback_test
    audio/prop_audio_test.cpp
    audio/prop_fire_feedback_test.cpp
    rendering/prop_surface_test.cpp
    rendering/surface_state_model_test.cpp
    rendering/ground_patch_test.cpp
    rendering/grain_tiles_test.cpp
    rendering/creature_coat_test.cpp)
target_include_directories(prop_feedback_test PRIVATE ../include ../src ../src/luminumbra_common ../src/luminumbra_client)
target_link_libraries(prop_feedback_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(prop_feedback_test)

add_executable(frame_audio_state_test audio/frame_audio_state_test.cpp)
target_include_directories(frame_audio_state_test PRIVATE ../include ../src ../src/luminumbra_client)
target_link_libraries(frame_audio_state_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(frame_audio_state_test)
add_test(NAME FrameAudioOwnershipContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/tools/test_frame_audio_state_contract.py")

# the day/night-soundscape gating/crossfade and
# the biome->reverb + delay-proxy mapping math. The header under test
# (src/luminumbra_client/audio/EnvironmentalAudioModel.h) is pure std (no
# miniaudio, no audio device, no GL) -- same shape as tree_lod_test: just the
# include root + gtest, safe in the default CPU lane.
add_executable(environmental_audio_model_test
    audio/environmental_audio_model_test.cpp
)

target_include_directories(environmental_audio_model_test PRIVATE
../src
)

target_link_libraries(environmental_audio_model_test PRIVATE
    gtest_main
)

add_library(soundscape_test_support STATIC
    ../src/luminumbra_client/audio/Soundscape.cpp
)
target_include_directories(soundscape_test_support PRIVATE ../include ../src)
target_link_libraries(soundscape_test_support PRIVATE glm::glm entt nlohmann_json asset_import_test_support)
luminumbra_configure_first_party_target(soundscape_test_support)

# Exercise the actual variation loader and ecotope sampler without a client or audio backend.
add_executable(soundscape_test
    audio/soundscape_test.cpp
    ../src/luminumbra_common/authoring/VariationSet.cpp
)
target_compile_definitions(soundscape_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(soundscape_test PRIVATE ../include ../src)
target_link_libraries(soundscape_test PRIVATE gtest_main glm::glm entt nlohmann_json asset_import_test_support soundscape_test_support)
luminumbra_configure_first_party_target(soundscape_test)

add_executable(creature_pose_parity_test common/CreaturePoseParity_test.cpp)
target_include_directories(creature_pose_parity_test PRIVATE ../include ../src)
target_compile_definitions(creature_pose_parity_test PRIVATE
    CREATURE_POSE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(creature_pose_parity_test PRIVATE
    gtest_main luminumbra_common nlohmann_json)
luminumbra_configure_first_party_target(creature_pose_parity_test)

add_executable(diffuse_reverb_test audio/diffuse_reverb_test.cpp)
target_include_directories(diffuse_reverb_test PRIVATE ../src)
target_compile_definitions(diffuse_reverb_test PRIVATE
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts/audio")
target_link_libraries(diffuse_reverb_test PRIVATE gtest_main luminumbra_reverb)
luminumbra_configure_first_party_target(diffuse_reverb_test)
luminumbra_pin_fp_determinism(diffuse_reverb_test)

# Allocation and lock probe around the reverb's audio-thread calls (#2433).
add_executable(diffuse_reverb_hygiene_test
    audio/diffuse_reverb_hygiene_test.cpp
    support/AllocationScope.cpp)
target_include_directories(diffuse_reverb_hygiene_test PRIVATE ../src)
target_link_libraries(diffuse_reverb_hygiene_test PRIVATE gtest_main luminumbra_reverb)
luminumbra_configure_first_party_target(diffuse_reverb_hygiene_test)
luminumbra_pin_fp_determinism(diffuse_reverb_hygiene_test)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(diffuse_reverb_hygiene_test PRIVATE LUMINUMBRA_WRAP_AUDIO_CALLS)
    foreach(wrapped malloc calloc realloc pthread_mutex_lock pthread_mutex_trylock)
        target_link_options(diffuse_reverb_hygiene_test PRIVATE "LINKER:--wrap=${wrapped}")
    endforeach()
endif()

# Offline loudness and per-band spectral regression on rendered stereo audio.
# Pure C++20 DSP + EnvironmentalAudioModel + MixerModel (no audio device, no GL).
add_executable(audio_loudness_spectral_regression_test
    audio/audio_loudness_spectral_regression_test.cpp
    audio/OfflineAudioRegression.cpp
)
target_include_directories(audio_loudness_spectral_regression_test PRIVATE
    ../src
    ../src/luminumbra_client
)
target_compile_definitions(audio_loudness_spectral_regression_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_link_libraries(audio_loudness_spectral_regression_test PRIVATE
    gtest
    nlohmann_json
)
luminumbra_configure_first_party_target(audio_loudness_spectral_regression_test)
luminumbra_stamp_performance_executable(audio_loudness_spectral_regression_test)

# GL-free, device-free acoustic material table and dynamic-body classification.
add_executable(acoustic_material_table_test
    audio/acoustic_material_table_test.cpp
)
target_compile_definitions(acoustic_material_table_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(acoustic_material_table_test PRIVATE ../include ../src)
target_link_libraries(acoustic_material_table_test PRIVATE
    gtest_main nlohmann_json acoustic_material_test_support)
luminumbra_configure_first_party_target(acoustic_material_table_test)

# Truthful audio settings and device-change recovery without a client or audio device.
add_executable(audio_device_recovery_test
    audio/audio_device_recovery_test.cpp
)
target_include_directories(audio_device_recovery_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(audio_device_recovery_test PRIVATE gtest_main sound_engine_test_support)
luminumbra_configure_first_party_target(audio_device_recovery_test)

# Sound engine core rendered offline (CPU-only, GL-free, no audio device).
add_executable(sound_engine_test
    audio/spatializer_test.cpp
    audio/sound_events_test.cpp
    audio/master_chain_test.cpp
    audio/sound_mixer_test.cpp
    audio/default_mix_test.cpp
    support/AllocationScope.cpp
)
target_compile_definitions(sound_engine_test PRIVATE
    LUMINUMBRA_TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_include_directories(sound_engine_test PRIVATE ../include ../src ../src/luminumbra_client)
target_link_libraries(sound_engine_test PRIVATE
    gtest_main sound_engine_test_support physical_material_test_support)
luminumbra_configure_first_party_target(sound_engine_test)

add_test(NAME sound_event_coverage
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/ci/test_check_sound_events.py")

# What the world asks the sound engine for.
add_library(world_sounds_test_support STATIC
    ../src/luminumbra_client/audio/WorldSounds.cpp
    ../src/luminumbra_client/audio/WildSounds.cpp
    ../src/luminumbra_client/audio/PropIslandSounds.cpp
    ../src/luminumbra_client/audio/BodyActionSounds.cpp)
target_include_directories(world_sounds_test_support PUBLIC
    ../include ../src ../src/luminumbra_client ../src/luminumbra_common)
target_link_libraries(world_sounds_test_support PUBLIC
    luminumbra_audio body_sounds_test_support luminumbra_common)
luminumbra_configure_first_party_target(world_sounds_test_support)

# Tested with generated signals.
add_executable(world_sounds_test
    audio/world_sounds_test.cpp
    audio/body_action_sounds_test.cpp
    audio/weather_timeline_test.cpp
    audio/wild_sounds_test.cpp)
luminumbra_deploy_steam_audio(world_sounds_test)
target_compile_definitions(world_sounds_test PRIVATE
    LUMINUMBRA_TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(world_sounds_test PRIVATE gtest_main world_sounds_test_support)
luminumbra_configure_first_party_target(world_sounds_test)

# Output device worker and file decoding; scripted devices and miniaudio's null
# backend only, never sound hardware.
add_executable(audio_output_test
    audio/audio_output_test.cpp
)
target_include_directories(audio_output_test PRIVATE ../include ../src ../src/luminumbra_client)
target_link_libraries(audio_output_test PRIVATE gtest_main sound_engine_test_support)
luminumbra_configure_first_party_target(audio_output_test)

# Spoken-line packs: the performance reader and the memory-limited line store, on a
# synthetic pack the tests build themselves (CPU-only, no audio device).
add_executable(voice_pack_test
    audio/voice_performance_test.cpp
    audio/voice_pack_store_test.cpp
    audio/speech_test.cpp
    audio/voice_take_chooser_test.cpp
    audio/voice_mask_filter_test.cpp
)
target_include_directories(voice_pack_test PRIVATE ../include ../src ../src/luminumbra_client)
target_link_libraries(voice_pack_test PRIVATE gtest_main sound_engine_test_support physical_material_test_support)
luminumbra_configure_first_party_target(voice_pack_test)

# Deterministic offline/real-time HRTF binaural spatializer (CPU-only, GL-free, no audio device).
add_executable(hrtf_spatializer_test
    audio/hrtf_spatializer_test.cpp
    ../src/luminumbra_client/audio/HrtfSpatializer.cpp
)
target_include_directories(hrtf_spatializer_test PRIVATE ../include ../src)
target_link_libraries(hrtf_spatializer_test PRIVATE gtest_main glm::glm)
luminumbra_configure_first_party_target(hrtf_spatializer_test)

# Terrain paths, head filters and traced reverb (#2433, #2435). Without
# LUMINUMBRA_STEAM_AUDIO_ROOT the spatializer test covers the fallback;
# tools/audio/qualification builds both variants.
add_executable(acoustic_paths_test audio/acoustic_paths_test.cpp)
add_executable(acoustic_spatializer_test audio/acoustic_spatializer_test.cpp)
foreach(target IN ITEMS acoustic_paths_test acoustic_spatializer_test)
    luminumbra_deploy_steam_audio(${target})
    target_include_directories(${target} PRIVATE
        ../include ../src ../src/luminumbra_client/audio)
    target_compile_definitions(${target} PRIVATE
        LUMINUMBRA_ACOUSTIC_MATERIALS="${CMAKE_SOURCE_DIR}/data/audio/acoustic_materials.json"
        LUMINUMBRA_TEST_HRTF="${LUMINUMBRA_STEAM_AUDIO_ROOT}/hrtf/sadie_ii_d1_48k.sofa")
    target_link_libraries(${target} PRIVATE
        gtest_main acoustic_space_test_support acoustic_material_test_support)
    luminumbra_configure_first_party_target(${target})
endforeach()
luminumbra_stamp_performance_executable(acoustic_spatializer_test)

# The same walk with generated noise: width in every place, and the way through a cave mouth.
add_executable(soundscape_space_test audio/soundscape_space_test.cpp)
luminumbra_deploy_steam_audio(soundscape_space_test)
target_compile_definitions(soundscape_space_test PRIVATE
    LUMINUMBRA_TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_ACOUSTIC_MATERIALS="${CMAKE_SOURCE_DIR}/data/audio/acoustic_materials.json"
    LUMINUMBRA_TEST_HRTF="${LUMINUMBRA_STEAM_AUDIO_ROOT}/hrtf/sadie_ii_d1_48k.sofa")
target_link_libraries(soundscape_space_test PRIVATE
    gtest_main world_sounds_test_support acoustic_environment_test_support)
luminumbra_configure_first_party_target(soundscape_space_test)

# A scripted walk through the shipped recordings, as a file to listen to. A tool, not a test.
add_executable(soundscape_render EXCLUDE_FROM_ALL audio/soundscape_render.cpp)
luminumbra_deploy_steam_audio(soundscape_render)
target_link_libraries(soundscape_render PRIVATE
    world_sounds_test_support acoustic_environment_test_support)
luminumbra_configure_first_party_target(soundscape_render)

# Client-side world placement without GL: the ambient wildlife, the scatter cells
# and their streamer.
add_library(world_dressing_test_support STATIC
    ../src/luminumbra_client/GroundDressing.cpp
    ../src/luminumbra_client/app/PlaceNotice.cpp
    ../src/luminumbra_client/WorldDressing.cpp
    ../src/luminumbra_client/WorldScatter.cpp
    ../src/luminumbra_client/WorldScatterStreamer.cpp)
target_include_directories(world_dressing_test_support PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(world_dressing_test_support PUBLIC luminumbra_common)
luminumbra_configure_first_party_target(world_dressing_test_support)
luminumbra_pin_fp_determinism(world_dressing_test_support)

add_executable(world_dressing_test
    client/world_dressing_test.cpp
    client/world_scatter_test.cpp
    client/landmark_volumes_test.cpp)

target_include_directories(world_dressing_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(world_dressing_test PRIVATE
    gtest_main
    world_dressing_test_support
)
target_compile_definitions(world_dressing_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")

# Habitat ground cover, arranged scenes and place notices in a real generated world.
add_executable(places_in_world_test client/places_in_world_test.cpp)
target_include_directories(places_in_world_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(places_in_world_test PRIVATE gtest_main world_dressing_test_support)
target_compile_definitions(places_in_world_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(places_in_world_test)

add_executable(world_anomaly_sweep_test
    common/WorldAnomalySweep_test.cpp
    ../tools/world_anomaly_sweep.cpp
    ../tools/HydroDomain.cpp
)
target_include_directories(world_anomaly_sweep_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(world_anomaly_sweep_test PRIVATE
    gtest_main world_anomaly_checks world_dressing_test_support)
target_compile_definitions(world_anomaly_sweep_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_WORLD_ANOMALY_SWEEP_NO_MAIN)
luminumbra_configure_first_party_target(world_anomaly_sweep_test)
luminumbra_pin_fp_determinism(world_anomaly_sweep_test)

# far-field source unification: tree rendering's first slice -- the forest
# perf-BUDGET RED harness. OpenGL-free: it models the foliage draw load (instance /
# draw-call / triangle counts) at a pinned 16k-tree load over the pure TreeLod.h
# selection + the GBufferPass batching model, emits forest_perf_budget.json, and
# RED-fails the geometry budget at today's load (impostors flip it green in ).
# Uses no world and no GL context.
add_executable(forest_perf_budget_test
    rendering/forest_perf_budget_test.cpp
)

target_compile_definitions(forest_perf_budget_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(forest_perf_budget_test PRIVATE
../src
../src/luminumbra_client
../src/luminumbra_common
)

# The client library supplies the generated trees; the harness still needs no GL context.
target_link_libraries(forest_perf_budget_test PRIVATE
    gtest_main
    luminumbra_client
)

# GL-free regression coverage for the foliage surface-grid cache prune: the
# helper is a free template in FoliagePass.h precisely so it can be exercised
# without a GL context.
# Final foliage policy and receipt contracts are GL-free and do not link the engine.
if(NOT TARGET render_view_test)
    add_executable(render_view_test rendering/render_view_test.cpp
        ../src/luminumbra_client/rendering/static_preview/RenderView.cpp)
    target_include_directories(render_view_test PRIVATE ../include)
    target_link_libraries(render_view_test PRIVATE gtest_main glm)
endif()

add_executable(foliage_visual_contract_test rendering/foliage_visual_contract_test.cpp)
target_include_directories(foliage_visual_contract_test PRIVATE ../src/luminumbra_client)
target_link_libraries(foliage_visual_contract_test PRIVATE gtest_main nlohmann_json)

add_executable(foliage_cache_prune_test
    rendering/foliage_cache_prune_test.cpp
)

add_executable(foliage_surface_slots_test rendering/foliage_surface_slots_test.cpp)
target_include_directories(foliage_surface_slots_test PRIVATE ../src/luminumbra_client)
target_link_libraries(foliage_surface_slots_test PRIVATE gtest_main)

# GL-free: the amortised shadow-cascade update schedule and its preset table.
add_executable(shadow_cascade_schedule_test rendering/shadow_cascade_schedule_test.cpp)
target_compile_definitions(shadow_cascade_schedule_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(shadow_cascade_schedule_test PRIVATE ../src ../src/luminumbra_client ../include)
target_link_libraries(shadow_cascade_schedule_test PRIVATE gtest_main luminumbra_common glm::glm)
luminumbra_configure_first_party_target(shadow_cascade_schedule_test)

# GL-free: budgeted local-light shadow atlas allocator and stable selector.
add_executable(shadow_atlas_budget_test
    rendering/local_shadows_test.cpp
    rendering/shadow_atlas_budget_test.cpp
    ../src/luminumbra_client/rendering/LocalShadows.cpp
    ../src/luminumbra_client/rendering/ShadowAtlasBudget.cpp
)
target_include_directories(shadow_atlas_budget_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(shadow_atlas_budget_test PRIVATE gtest_main luminumbra_common glm::glm)
luminumbra_configure_first_party_target(shadow_atlas_budget_test)

add_executable(foliage_ground_work_test rendering/foliage_ground_work_test.cpp)
target_include_directories(foliage_ground_work_test PRIVATE ../src)
target_link_libraries(foliage_ground_work_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(foliage_ground_work_test)

# GL-free, game-free sample field-to-effect consumer and hygiene checks.
add_executable(sample_field_effect_test rendering/sample_field_effect_test.cpp)
target_compile_definitions(sample_field_effect_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(sample_field_effect_test PRIVATE ../src)
target_link_libraries(sample_field_effect_test PRIVATE
    gtest_main
    Luminumbra::SimulationClock
    Luminumbra::Fields
)
luminumbra_configure_first_party_target(sample_field_effect_test)
luminumbra_pin_fp_determinism(sample_field_effect_test)

target_include_directories(foliage_cache_prune_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(foliage_cache_prune_test PRIVATE
    gtest_main
    luminumbra_common
)

# This large test translation unit also needs room for its COFF sections on MSVC.
# Keep the option source-local, as for the headless session regressions.
if(MSVC)
    set_source_files_properties(rendering/render_smoke_test.cpp PROPERTIES
        COMPILE_OPTIONS "/bigobj")
endif()

add_executable(render_smoke_test
    ${GPU_FRAME_ARENA_TEST_SOURCES}
    rendering/diagnostic_attribution_test.cpp
    rendering/rhi_8r_test.cpp
    rendering/rhi_8d_test.cpp
    rendering/rhi_8b_test.cpp
    rendering/rhi_8t_test.cpp
    rendering/rhi_10q_test.cpp
    rendering/rhi_program_inspection_test.cpp
    rendering/RuntimeBootShaderCache_test.cpp
    rendering/RuntimeRecorderArtifactWrite_test.cpp
    rendering/render_smoke_test.cpp
    rendering/FarWorldLegacyIsolation_test.cpp
    rendering/FarWorldShadow_test.cpp
    rendering/FarWorldFogGl_test.cpp
    rendering/TerrainCoverageCaptureGl_test.cpp
    rendering/WaterfallSiteSheetGl_test.cpp
    rendering/FarWorldWaterGl_test.cpp
    rendering/SkyAtmosphereLutGl_test.cpp
    rendering/rhi_atmosphere_test.cpp
    rendering/AsyncReadbackRingTestPeer.h
    rendering/TerrainCullingTestPeer.h
)

target_compile_definitions(render_smoke_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(render_smoke_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(render_smoke_test PRIVATE
    # The controlled comparison-atmosphere probe calls the QA weather helpers.
    luminumbra_client_qa
    luminumbra_client
    glm::glm
    gtest_main
    glfw
    glad
)

if(WIN32)
    target_link_libraries(render_smoke_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(render_smoke_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(render_smoke_test PRIVATE OpenGL::GL)
endif()

add_executable(shader_uniform_lookup_test rendering/shader_uniform_lookup_test.cpp)
target_compile_definitions(shader_uniform_lookup_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(shader_uniform_lookup_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(shader_uniform_lookup_test PRIVATE luminumbra_client gtest_main glad glm::glm)

# Share the GL-free capture bridge across the headless and context tests.
add_library(capture_hooks_test_support STATIC
    ../src/luminumbra_client/rendering/CaptureHooks.cpp
)
target_include_directories(capture_hooks_test_support PRIVATE ../src/luminumbra_client ../vendor)
target_link_libraries(capture_hooks_test_support PRIVATE ${CMAKE_DL_LIBS})
luminumbra_configure_first_party_target(capture_hooks_test_support)

add_executable(rhi_gpu_profiling_test
    rendering/rhi_gpu_profiling_test.cpp
    ../src/luminumbra_client/rendering/rhi/GpuProfiling.cpp
)
target_include_directories(rhi_gpu_profiling_test PRIVATE
    ../src ../src/luminumbra_client ../vendor ../include
)
target_link_libraries(rhi_gpu_profiling_test PRIVATE
    capture_hooks_test_support gtest_main nlohmann_json::nlohmann_json entt glm
)
luminumbra_configure_first_party_target(rhi_gpu_profiling_test)

add_executable(render_capture_test
    rendering/render_capture_test.cpp
    rendering/capture_forward_presence_test.cpp
    rendering/glass_reveal_target_test.cpp
)

target_compile_definitions(render_capture_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(render_capture_test PRIVATE
../src
../src/luminumbra_client
../vendor
)

target_link_libraries(render_capture_test PRIVATE
    capture_hooks_test_support
    gtest_main
    capture_launch_test_support
    luminumbra_common
    nlohmann_json::nlohmann_json
    glfw
    glad
)

if(WIN32)
    target_link_libraries(render_capture_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(render_capture_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(render_capture_test PRIVATE OpenGL::GL)
endif()

# the PIX + Nsight trigger legs, driven through the
# CaptureHooks test seams against injected api doubles. CaptureHooks.cpp is
# GL-free (module detection + function pointers only), so unlike
# render_capture_test this target needs no glfw/glad/OpenGL link.
add_executable(capture_sdk_trigger_test
    rendering/capture_sdk_trigger_test.cpp
)

target_compile_definitions(capture_sdk_trigger_test PRIVATE
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(capture_sdk_trigger_test PRIVATE
../src
../src/luminumbra_client
../vendor
)

target_link_libraries(capture_sdk_trigger_test PRIVATE
    capture_hooks_test_support
    gtest_main
    luminumbra_common
)

# the registry OWNED-resource contract against
# a real hidden GL context — frame-boundary survival, resize re-attach, destroy.
add_executable(registry_ownership_test
    rendering/registry_ownership_test.cpp
../src/luminumbra_client/rendering/RenderResourceRegistry.cpp
../src/luminumbra_client/rendering/rhi/gl/ResourceStorage.cpp
)

target_compile_definitions(registry_ownership_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(registry_ownership_test PRIVATE
../src
../src/luminumbra_client
../src/luminumbra_common
)

target_link_libraries(registry_ownership_test PRIVATE
    gl_debug_groups_test_support
    gtest_main
    glfw
    glad
    luminumbra_common
)

if(WIN32)
    target_link_libraries(registry_ownership_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(registry_ownership_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(registry_ownership_test PRIVATE OpenGL::GL)
endif()

add_executable(canopy_render_test rendering/canopy_render_test.cpp)
add_dependencies(canopy_render_test canopy_fixture)
target_compile_definitions(canopy_render_test PRIVATE
    KIT_FIXTURE_DIR="${kit_fixture_dir}" LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(canopy_render_test PRIVATE ../src ../src/luminumbra_client ../src/luminumbra_common)
target_link_libraries(canopy_render_test PRIVATE gtest_main luminumbra_client ${OPENGL_LIBRARIES})

# Finite reversed-Z precision and frustum coverage on a hidden GL 4.5 target.
add_executable(reversed_z_depth_test rendering/reversed_z_depth_test.cpp)
target_link_libraries(reversed_z_depth_test PRIVATE gtest_main luminumbra_client)
if(WIN32)
    target_link_libraries(reversed_z_depth_test PRIVATE opengl32)
elseif(APPLE)
    target_link_libraries(reversed_z_depth_test PRIVATE ${OPENGL_LIBRARIES})
else()
    target_link_libraries(reversed_z_depth_test PRIVATE OpenGL::GL)
endif()

# Box decals against a synthetic G-buffer on a hidden GL 4.5 target: receiver mask, angle fade,
# normal reorientation, roughness delta, byte-identity without decals and the per-frame cap.
add_executable(decal_box_gl_test rendering/decal_box_gl_test.cpp)
target_compile_definitions(decal_box_gl_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(decal_box_gl_test PRIVATE gtest_main luminumbra_client)
if(WIN32)
    target_link_libraries(decal_box_gl_test PRIVATE opengl32)
elseif(APPLE)
    target_link_libraries(decal_box_gl_test PRIVATE ${OPENGL_LIBRARIES})
else()
    target_link_libraries(decal_box_gl_test PRIVATE OpenGL::GL)
endif()

add_executable(glass_motion_test rendering/glass_motion_test.cpp)
target_compile_definitions(glass_motion_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(glass_motion_test PRIVATE ../src/luminumbra_client ../src/luminumbra_common)
target_link_libraries(glass_motion_test PRIVATE gtest_main luminumbra_client motion_fixture_support)
if(WIN32)
    target_link_libraries(glass_motion_test PRIVATE opengl32)
elseif(APPLE)
    target_link_libraries(glass_motion_test PRIVATE ${OPENGL_LIBRARIES})
else()
    target_link_libraries(glass_motion_test PRIVATE OpenGL::GL)
endif()
luminumbra_configure_first_party_target(glass_motion_test)
luminumbra_stamp_performance_executable(glass_motion_test)
add_test(NAME glass-over-moving-object COMMAND glass_motion_test
    --gtest_filter=GlassMotion.GlassOverMovingObject)
add_test(NAME glass-history-rejection COMMAND glass_motion_test
    --gtest_filter=GlassMotion.StableWeightAndRejectionAtOpaqueDepthEdges)
add_test(NAME temporal-reset-sequences COMMAND glass_motion_test
    --gtest_filter=GlassMotion.HiddenResetSequences)
set_tests_properties(glass-over-moving-object glass-history-rejection temporal-reset-sequences
    PROPERTIES TIMEOUT 30
    RESOURCE_LOCK luminumbra_gl_context
    ENVIRONMENT "LUMINUMBRA_SHADER_CACHE=0;LIBGL_ALWAYS_SOFTWARE=1")

# the pilot-pass seam contract — DebugView + GroundDecal
# execute(RenderContext&) active paths against a real hidden GL context (both are
# default-OFF, so a headless flip is vacuous — this is the non-vacuous proof).
add_executable(pass_context_test
    rendering/pass_context_test.cpp
    rendering/draw_history_test.cpp
    rendering/water_motion_gl_test.cpp
    rendering/rhi_fullscreen_test.cpp
    rendering/rhi_compute_test.cpp
    rendering/rhi_draw_test.cpp
    rendering/rhi_7m_test.cpp
    rendering/rhi_7c_test.cpp
    rendering/rhi_7d_test.cpp
    rendering/rhi_7s_test.cpp
    rendering/rhi_7h_test.cpp
    rendering/rhi_7n_test.cpp
    rendering/rhi_7l_test.cpp
    rendering/rhi_7a_test.cpp
    rendering/rhi_7o_test.cpp
    rendering/rhi_7i_test.cpp
    rendering/rhi_7f_test.cpp
    rendering/rhi_7p_test.cpp
    rendering/rhi_7w_test.cpp
    rendering/rhi_7g1_test.cpp
    rendering/rhi_7g2_test.cpp
    rendering/motion_draw_test.cpp
    rendering/rhi_7g3_test.cpp
    rendering/rhi_7g4_test.cpp
    rendering/rhi_8u_test.cpp
    rendering/rhi_8f_test.cpp
    rendering/rhi_8j_test.cpp
    rendering/rhi_loading_test.cpp
    rendering/rhi_10cp_test.cpp
    rendering/rhi_adapter_identity_test.cpp
    rendering/rhi_asset_texture_test.cpp
    rendering/rhi_10x_test.cpp
    rendering/rhi_10re_test.cpp
    rendering/skinned_page_test.cpp
    rendering/synthetic_mesh_fixture.cpp
    rendering/diagnostic_inspector_test.cpp
    rendering/diagnostic_contributions_test.cpp
    # Evidence reuse, stable surface slots and column-local invalidation on both backends.
    rendering/foliage_rebuild_test.cpp
    rendering/ground_cover_test.cpp
    rendering/trace_field_test.cpp
    rendering/atlas_layers_test.cpp
    rendering/plant_bake_test.cpp
    rendering/plant_visual_test.cpp
    rendering/plant_growth_motion_test.cpp
    rendering/plant_life_stage_test.cpp
    # Includes deterministic CPU/compute work budgets, idle zero and stale results.
    # Fresh-pass equivalence and moving horizons on both scatter backends.
    rendering/foliage_invalidation_test.cpp
    # Consolidated foliage sway motion vectors and ghosting threshold verification on software-GL.
    rendering/foliage_motion_gl_test.cpp
    # Hi-Z depth pyramid: CPU reference unit tests and the GPU-vs-CPU bit-exact check.
    rendering/hiz_pyramid_test.cpp
    rendering/instance_submission_test.cpp
    # Clip choice, facing, newborns, the dead and the ant trail of normal play.
    rendering/wildlife_presentation_test.cpp
    rendering/wildlife_viewfinder_test.cpp
)

add_dependencies(pass_context_test world_content_fixture canopy_fixture kit_material_fixture
    moving_model_fixture)
target_compile_definitions(pass_context_test PRIVATE
    KIT_FIXTURE_DIR="${kit_fixture_dir}"
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(pass_context_test PRIVATE
../src
../src/luminumbra_client
../src/luminumbra_common
)

target_link_libraries(pass_context_test PRIVATE
    gtest_main
    luminumbra_client
    motion_fixture_support
    nlohmann_json::nlohmann_json
)

if(WIN32)
    target_link_libraries(pass_context_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(pass_context_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(pass_context_test PRIVATE OpenGL::GL)
endif()
luminumbra_stamp_performance_executable(pass_context_test)

# async GPU readback ring. Exercises the ring's submit/poll/
# consume contract against a real hidden GL context. The ring asks the current device
# for its storage, so this links the client library.
add_executable(async_readback_ring_test
    rendering/async_readback_ring_test.cpp
)

target_compile_definitions(async_readback_ring_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(async_readback_ring_test PRIVATE
../include
../src
../src/luminumbra_client
)

target_link_libraries(async_readback_ring_test PRIVATE
    luminumbra_client
    glm::glm
    entt
    gtest_main
    glfw
    glad
)

if(WIN32)
    target_link_libraries(async_readback_ring_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(async_readback_ring_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(async_readback_ring_test PRIVATE OpenGL::GL)
endif()

#  ( ;   / ): the in-process dual-backend
# FLIP parity harness. Renders a temporally-deterministic pass (basic.vert/frag)
# into an in-memory framebuffer and diffs two framebuffers produced in ONE process
# with the same perceptual metric as tools/flip_diff.py (rendering/InProcessFlip.h,
# header-only + GL-free). GL-only, self-contained (no luminumbra_common); the
# second-backend parity cases live in rhi_pilot_flip_test below, enabled by
# LUMINUMBRA_ENABLE_DILIGENT and exercised by the dedicated software GL/Vulkan CI lane.
add_executable(dual_backend_flip_test
    rendering/dual_backend_flip_test.cpp
)

target_compile_definitions(dual_backend_flip_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(dual_backend_flip_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(dual_backend_flip_test PRIVATE
    gtest_main
    glfw
    glad
    glm
)

if(WIN32)
    target_link_libraries(dual_backend_flip_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(dual_backend_flip_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(dual_backend_flip_test PRIVATE OpenGL::GL)
endif()

# Generate the test mirror at configure time so syntax-only jobs see it too.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/tools/ci/test_shader_layouts.py"
    "${CMAKE_SOURCE_DIR}/tools/ci/generate_shader_layouts.py"
    "${CMAKE_SOURCE_DIR}/tools/ci/reflect_shader.py"
    "${CMAKE_SOURCE_DIR}/tools/ci/shader_layout.schema.json")
execute_process(COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_shader_layouts.py"
    --generate-fixture "${CMAKE_CURRENT_BINARY_DIR}/ShaderFixture.gen.h"
    COMMAND_ERROR_IS_FATAL ANY)

# shader-resource reflection + layout validation. Compiles small
# known programs in a hidden GL context and asserts the introspected layout +
# pass-expectation validation (incl. the hot-reload rollback predicate). Links the
# reflection TU under test directly (GL-only, no luminumbra_client dependency).
add_executable(shader_reflection_test
    rendering/shader_reflection_test.cpp
    rendering/rhi_shader_abi_test.cpp
    ../src/luminumbra_client/rendering/rhi/gl/ShaderBlock.cpp
)

target_compile_definitions(shader_reflection_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(shader_reflection_test PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}"
    ../include
    ../src/luminumbra_common
../src
../src/luminumbra_client
)

target_link_libraries(shader_reflection_test PRIVATE
    luminumbra_client
    spdlog::spdlog
    entt
    glm::glm
    gtest_main
    glfw
    glad
)

if(WIN32)
    target_link_libraries(shader_reflection_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(shader_reflection_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(shader_reflection_test PRIVATE OpenGL::GL)
endif()

#   /   + /F.3: PilotShaderReflectionParity.
# A SINGLE slangc invocation both compiles the pilot pair's single-source HLSL to
# SPIR-V (-target spirv) AND emits its reflection (-reflection-json); the ctest
# asserts that reflection == the GL-introspected GLSL layout == the declared
# ExpectedLayout. Slang replaces the former dxc + spirv-cross two-tool chain (one
# tool that compiles for every backend and emits reflection data. slangc is
# a STANDALONE binary (no mingw linkage), bundled with the Vulkan SDK since 1.3.296,
# so gate generation and the GPU ctest on finding it. Keep the executable in
# compile databases without slangc, excluded from the default build in that case.
find_program(LUMINUMBRA_SLANGC slangc HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
set(_pilot_reflect_dir "${CMAKE_BINARY_DIR}/pilot_shaders")
add_executable(pilot_shader_reflection_test EXCLUDE_FROM_ALL
    rendering/pilot_shader_reflection_test.cpp
../src/luminumbra_client/rendering/ShaderReflection.cpp
../src/luminumbra_client/rendering/rhi/gl/ShaderReflection.cpp
../src/luminumbra_client/rendering/ShaderReflectionSpirv.cpp
../src/luminumbra_client/rendering/PassShaderLayouts.cpp
)
target_compile_definitions(pilot_shader_reflection_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    PILOT_SHADER_REFLECT_DIR="${_pilot_reflect_dir}"
)
target_include_directories(pilot_shader_reflection_test PRIVATE
../src
../src/luminumbra_client
)
target_link_libraries(pilot_shader_reflection_test PRIVATE
    gtest_main
    glfw
    glad
    nlohmann_json::nlohmann_json
)
if(WIN32)
    target_link_libraries(pilot_shader_reflection_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(pilot_shader_reflection_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(pilot_shader_reflection_test PRIVATE OpenGL::GL)
endif()

if(LUMINUMBRA_SLANGC)
    file(MAKE_DIRECTORY "${_pilot_reflect_dir}")
    set(_pilot_reflect_jsons "")
    foreach(_p ssao debug_view)
        set(_hlsl "${CMAKE_SOURCE_DIR}/res/shaders/pilot/${_p}.frag.hlsl")
        set(_spv "${_pilot_reflect_dir}/${_p}.frag.spv")
        set(_json "${_pilot_reflect_dir}/${_p}.frag.reflect.json")
        # -profile ps_6_0 selects the HLSL pixel stage (do NOT also pass -stage: it
        # double-specifies the stage and warns). -emit-spirv-directly uses Slang's
        # direct SPIR-V backend (1.3+; its 1.0-1.2 emission is experimental, but the
        # RTX/Vulkan target supports 1.3 trivially).
        add_custom_command(
            OUTPUT "${_json}" "${_spv}"
            COMMAND "${LUMINUMBRA_SLANGC}" "${_hlsl}"
                    -profile ps_6_0 -entry main
                    -target spirv -emit-spirv-directly -O0
                    -o "${_spv}" -reflection-json "${_json}"
            DEPENDS "${_hlsl}"
            COMMENT ": slangc ${_p}.frag.hlsl -> SPIR-V + reflection JSON"
            VERBATIM
        )
        list(APPEND _pilot_reflect_jsons "${_json}")
    endforeach()
    add_custom_target(pilot_shader_reflect DEPENDS ${_pilot_reflect_jsons})

    set_target_properties(pilot_shader_reflection_test PROPERTIES EXCLUDE_FROM_ALL FALSE)
    add_dependencies(pilot_shader_reflection_test pilot_shader_reflect)
    set(LUMINUMBRA_PILOT_SHADER_TEST_AVAILABLE ON)
    message(STATUS " PilotShaderReflectionParity enabled (slangc=${LUMINUMBRA_SLANGC})")
else()
    message(STATUS " PilotShaderReflectionParity SKIPPED (slangc not found in VULKAN_SDK)")
endif()

# Backend parsing and injected startup run without a graphics library or display.
add_executable(rhi_backend_test
    rendering/rhi_backend_test.cpp
    ../src/luminumbra_client/rendering/rhi/RhiBackend.cpp
)

target_include_directories(rhi_backend_test PRIVATE
    ../src
    ../src/luminumbra_client
)

target_link_libraries(rhi_backend_test PRIVATE gtest_main luminumbra_rhi_startup)

# Adapter rules and the GLSL rewrite of the Vulkan backend. Neither needs
# Diligent or a GPU, so every configuration tests them.
add_executable(rhi_vulkan_rewrite_test rendering/rhi_vulkan_rewrite_test.cpp)
target_compile_definitions(rhi_vulkan_rewrite_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_link_libraries(rhi_vulkan_rewrite_test PRIVATE luminumbra_rhi_vulkan_rules gtest_main)

# Device-creation coverage for RhiDeviceBringupGpu. This target and
# rhi_pilot_flip_test link Diligent (GL + Vk static engines). GLFW backs a headless GL
# context; Device.cpp + RhiBackend.cpp are compiled directly. Guarded by LUMINUMBRA_ENABLE_DILIGENT so a Diligent-less
# configure still builds the rest of the suite.
if(LUMINUMBRA_ENABLE_DILIGENT)
    add_executable(rhi_device_bringup_test
        rendering/rhi_device_bringup_test.cpp
../src/luminumbra_client/rendering/rhi/Device.cpp
../src/luminumbra_client/rendering/rhi/RhiBackend.cpp
    )
    target_include_directories(rhi_device_bringup_test PRIVATE
../src
../src/luminumbra_client
    )
    add_dependencies(rhi_device_bringup_test asset_processor)
    add_test(NAME WorldContentKitDiligent COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_SOURCE_DIR}/tools/blender/test_kit_textures.py" --processor "$<TARGET_FILE:asset_processor>"
        --diligent "$<TARGET_FILE:rhi_device_bringup_test>")
    set_tests_properties(WorldContentKitDiligent PROPERTIES RESOURCE_LOCK luminumbra_gl_context)
    target_link_libraries(rhi_device_bringup_test PRIVATE
        kit_texture
        gtest_main
        glfw
        Diligent-Common
        Diligent-GraphicsEngineOpenGL-static
        Diligent-GraphicsEngineVk-static
    )
    if(WIN32)
        target_link_libraries(rhi_device_bringup_test PRIVATE opengl32 gdi32 user32)
    endif()

    #   + leg B: RhiPilotParityGpu -- the RHI pilot's
    # backend-fidelity go/no-go. Renders the  calibration cube raw-GL (glad) and
    # GL-via-Diligent (dual_backend_diligent.cpp -- the only render TU that includes
    # Diligent) in one process and FLIP-compares with the SAME in-process metric
    # calibrated. Links Diligent (GL + Vk) like the bringup test; guarded by the same
    # LUMINUMBRA_ENABLE_DILIGENT so a Diligent-less configure still builds the suite.
    add_executable(rhi_pilot_flip_test
        rendering/rhi_pilot_flip_test.cpp
        rendering/dual_backend_diligent.cpp
    )
    target_compile_definitions(rhi_pilot_flip_test PRIVATE
        LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
        LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
    )
    target_include_directories(rhi_pilot_flip_test PRIVATE
        ../include
        ../src
        ../src/luminumbra_client
        # The GL/Vk engine targets propagate only their own interface/ dirs; the
        # shared public headers (RefCntAutoPtr.hpp etc.) live under Common/Platforms,
        # reached via the FetchContent source dir set by cmake/diligent.cmake.
        "${diligentcore_SOURCE_DIR}/Common/interface"
        "${diligentcore_SOURCE_DIR}/Platforms/interface"
        "${diligentcore_SOURCE_DIR}/Platforms/Basic/interface"
    )
    target_link_libraries(rhi_pilot_flip_test PRIVATE
        entt
        gtest_main
        glfw
        glad
        glm
        Diligent-GraphicsEngineOpenGL-static
        Diligent-GraphicsEngineVk-static
    )
    if(WIN32)
        target_link_libraries(rhi_pilot_flip_test PRIVATE opengl32 gdi32 user32)
    elseif(APPLE)
        find_package(OpenGL REQUIRED)
        target_link_libraries(rhi_pilot_flip_test PRIVATE ${OPENGL_LIBRARIES})
    else()
        find_package(OpenGL REQUIRED)
        target_link_libraries(rhi_pilot_flip_test PRIVATE OpenGL::GL)
    endif()

    # The headless Vulkan device, and production passes compared between OpenGL
    # and Vulkan. It links the same library as the client.
    add_executable(rhi_vulkan_pass_test
        rendering/rhi_vulkan_compute_test.cpp
        rendering/rhi_vulkan_device_test.cpp
        rendering/rhi_vulkan_module_test.cpp
        rendering/rhi_vulkan_pass_test.cpp
        rendering/rhi_vulkan_profiling_test.cpp
        rendering/rhi_vulkan_scene_test.cpp
        rendering/rhi_vulkan_particle_test.cpp
        rendering/rhi_vulkan_atlas_test.cpp
        rendering/rhi_vulkan_foliage_test.cpp
        rendering/rhi_vulkan_water_test.cpp
        rendering/rhi_vulkan_far_test.cpp
        rendering/rhi_vulkan_lighting_test.cpp
        rendering/rhi_vulkan_post_test.cpp
        rendering/rhi_vulkan_gbuffer_test.cpp
        rendering/rhi_vulkan_scene_draw_test.cpp
        rendering/rhi_vulkan_shadow_test.cpp
        rendering/rhi_vulkan_static_test.cpp
        rendering/rhi_vulkan_decal_test.cpp
        rendering/rhi_vulkan_glass_test.cpp
        rendering/rhi_vulkan_waterfall_test.cpp
        rendering/rhi_vulkan_window_test.cpp
        rendering/rhi_vulkan_loss_test.cpp
        rendering/rhi_vulkan_storage_test.cpp
        rendering/rhi_vulkan_program_test.cpp
        rendering/rhi_vulkan_registry_test.cpp
        rendering/rhi_vulkan_contents_test.cpp
        rendering/rhi_vulkan_scene_texture_test.cpp
        rendering/rhi_vulkan_atmosphere_test.cpp
        rendering/rhi_vulkan_ground_test.cpp
        rendering/rhi_vulkan_ui_test.cpp
        rendering/rhi_vulkan_client_test.cpp
        rendering/synthetic_mesh_fixture.cpp
        rendering/rhi_vulkan_diagnostic_test.cpp
        rendering/rhi_vulkan_capture_test.cpp
        rendering/rhi_vulkan_scene_mesh_test.cpp
        rendering/rhi_vulkan_streams_test.cpp
    )
    target_compile_definitions(rhi_vulkan_pass_test PRIVATE
        LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    )
    target_link_libraries(rhi_vulkan_pass_test PRIVATE
        luminumbra_rhi_vulkan
        gtest_main
    )
    # The suite draws with the modules that ship, and compiles only its own shaders.
    target_compile_definitions(rhi_vulkan_pass_test PRIVATE
        LUMINUMBRA_VULKAN_MODULES="${LUMINUMBRA_VULKAN_MODULES}")
    target_compile_definitions(rhi_vulkan_pass_test PRIVATE KIT_FIXTURE_DIR="${kit_fixture_dir}")
    add_dependencies(rhi_vulkan_pass_test vulkan_modules moving_model_fixture)
    add_test(NAME RhiVulkanModuleFile.MatchesTheShaders COMMAND luminumbra_vulkan_modules
        --root "${CMAKE_SOURCE_DIR}" --check "${LUMINUMBRA_VULKAN_MODULES}")
endif()

#  GL-free particle determinism unit tests (emitter descriptor surface).
add_executable(particle_determinism_test
    rendering/particle_determinism_test.cpp
    rendering/effect_host_test.cpp
    rendering/effect_anchors_test.cpp
    rendering/waterfall_adoption_test.cpp
    rendering/WaterfallSurvey_test.cpp
)

add_executable(far_lod_worker_test
    rendering/far_lod_worker_test.cpp
    rendering/far_lod_persistence_test.cpp
    rendering/terrain_culling_test.cpp
    rendering/loading_overlay_test.cpp
    rendering/texture_file_test.cpp
    rendering/render_clock_test.cpp
    rendering/graphics_runtime_test.cpp
)

target_include_directories(far_lod_worker_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(far_lod_worker_test PRIVATE
    gtest_main
    luminumbra_client
    glfw
    glad
)

if(WIN32)
    target_link_libraries(far_lod_worker_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(far_lod_worker_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(far_lod_worker_test PRIVATE OpenGL::GL)
endif()

target_compile_definitions(particle_determinism_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(particle_determinism_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(particle_determinism_test PRIVATE
    gtest_main
    luminumbra_client
    glfw
    glad
)

if(WIN32)
    target_link_libraries(particle_determinism_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(particle_determinism_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(particle_determinism_test PRIVATE OpenGL::GL)
endif()

# WaterfallVisual gate. Determinism (DetectWaterfalls same-seed ->
# same-sites) + a sheet/spray/foam render capture at a detected site. Links the
# render-side WaterfallDetect.cpp through waterfall_detect_test_support (it
# depends only on luminumbra_common's world queries + glm), plus a GL context.
add_executable(waterfall_visual_test
    rendering/waterfall_visual_test.cpp
)

target_compile_definitions(waterfall_visual_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(waterfall_visual_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(waterfall_visual_test PRIVATE
    gtest_main
    waterfall_detect_test_support
    glfw
    glad
    glm
)

if(WIN32)
    target_link_libraries(waterfall_visual_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(waterfall_visual_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(waterfall_visual_test PRIVATE OpenGL::GL)
endif()

# The serializer has no window, renderer or GL linkage and always runs headlessly.
add_executable(ui_layout_test
    ui/ui_layout_test.cpp
    ../src/luminumbra_client/ui/UiLayout.cpp
)
target_include_directories(ui_layout_test PRIVATE ../src/luminumbra_client)
target_link_libraries(ui_layout_test PRIVATE gtest_main nlohmann_json::nlohmann_json)

# Pure CPU localization and accessibility policy tests (no GL or RmlUi linkage).
add_executable(accessibility_localization_test
    ui/accessibility_localization_test.cpp
)
target_compile_definitions(accessibility_localization_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(accessibility_localization_test PRIVATE ../src/luminumbra_client)
target_link_libraries(accessibility_localization_test PRIVATE gtest_main nlohmann_json::nlohmann_json)
luminumbra_configure_first_party_target(accessibility_localization_test)

# In-game display layout rules: default places, limits, moves and reset (no GL or RmlUi linkage).
add_executable(hud_layout_test ui/hud_layout_test.cpp)
target_include_directories(hud_layout_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(hud_layout_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(hud_layout_test)

add_executable(ui_smoke_test
    ui/ui_smoke_test.cpp
    ui/graphics_preset_startup_test.cpp
    ui/graphics_blur_style_test.cpp
    ui/text_input_codepoint_test.cpp
    ui/rml_renderer_layer_failure_test.cpp
../src/luminumbra_client/ui/core/UIComponent.cpp
../src/luminumbra_client/ui/core/UIStateManager.cpp
)

target_compile_definitions(ui_smoke_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(ui_smoke_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(ui_smoke_test PRIVATE
    gtest_main
    luminumbra_client
)

if(WIN32)
    target_link_libraries(ui_smoke_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(ui_smoke_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(ui_smoke_test PRIVATE OpenGL::GL)
endif()

add_library(needs_use_test_support STATIC
    ../src/luminumbra_client/app/NeedsUse.cpp)
target_include_directories(needs_use_test_support PUBLIC ../src ../src/luminumbra_client)
target_link_libraries(needs_use_test_support PUBLIC luminumbra_client)

# UI page-load test. Mirrors ui_smoke_test: live headless RmlUi context
# (hidden GL window), loads every shipped data/ui/*.rml and asserts a populated body.
add_executable(ui_page_load_test
    ui/ui_page_load_test.cpp
    ui/player_choices_screen_test.cpp
    ui/needs_panel_test.cpp
    ../src/luminumbra_client/app/NeedsPanel.cpp
    ui/shell_test.cpp
../src/luminumbra_client/ui/core/UIComponent.cpp
../src/luminumbra_client/ui/core/UIStateManager.cpp
)

target_compile_definitions(ui_page_load_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(ui_page_load_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(ui_page_load_test PRIVATE
    needs_use_test_support
    gtest_main
    luminumbra_client
)

if(WIN32)
    target_link_libraries(ui_page_load_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(ui_page_load_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(ui_page_load_test PRIVATE OpenGL::GL)
endif()

# the create-world LIVE WORLD-PREVIEW DIORAMA. Drives the real
# RenderPipeline headlessly through the WorldgenPreview controller (offscreen FBO
# render of a bounded candidate world). GL-required: SKIP -> ctest FAILURE (3a).
add_executable(worldgen_preview_test
    ui/worldgen_preview_test.cpp
)

target_compile_definitions(worldgen_preview_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(worldgen_preview_test PRIVATE
../src
../src/luminumbra_client
)

target_link_libraries(worldgen_preview_test PRIVATE
    gtest_main
    luminumbra_client
)

if(WIN32)
    target_link_libraries(worldgen_preview_test PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(worldgen_preview_test PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(worldgen_preview_test PRIVATE OpenGL::GL)
endif()

add_executable(environment_brdf_test rendering/environment_brdf_test.cpp)
target_include_directories(environment_brdf_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(environment_brdf_test PRIVATE gtest_main luminumbra_client)
if(WIN32)
    target_link_libraries(environment_brdf_test PRIVATE opengl32)
elseif(APPLE)
    target_link_libraries(environment_brdf_test PRIVATE ${OPENGL_LIBRARIES})
else()
    target_link_libraries(environment_brdf_test PRIVATE OpenGL::GL)
endif()

# Entry scheduling is CPU-only: injected stages, no GL context or clock.
add_executable(world_entry_test client/world_entry_test.cpp)
target_include_directories(world_entry_test PRIVATE ../src)
target_compile_definitions(world_entry_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(world_entry_test PRIVATE gtest_main luminumbra_common luminumbra_save_fixture_support)
luminumbra_configure_first_party_target(world_entry_test)

# The local player on a real session. No window or GL context is opened.
add_executable(local_body_session_test client/LocalBodySession_test.cpp client/CharacterPicker_test.cpp)
target_include_directories(local_body_session_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(local_body_session_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(local_body_session_test PRIVATE gtest_main asset_import_test_support
    luminumbra_client_qa luminumbra_save_fixture_support)
luminumbra_configure_first_party_target(local_body_session_test)

# Scan lifecycle is CPU-only: no renderer, window or real world.
add_executable(background_world_scan_state_test
    client/background_world_scan_state_test.cpp
    ../src/luminumbra_client/app/BackgroundWorldScanState.cpp
)
target_include_directories(background_world_scan_state_test PRIVATE ../src ../src/luminumbra_client)
target_link_libraries(background_world_scan_state_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(background_world_scan_state_test)

# Native-call interception is isolated from engine definitions of the journal.
add_executable(created_world_artifacts_test
    persistence/created_world_artifacts_test.cpp
    ../src/luminumbra_common/core/FilesystemPath.cpp
)
target_include_directories(created_world_artifacts_test PRIVATE ../src)
target_link_libraries(created_world_artifacts_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(created_world_artifacts_test)

add_executable(initial_world_loading_perf_test
    performance/initial_world_loading_perf_test.cpp
)

target_compile_definitions(initial_world_loading_perf_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(initial_world_loading_perf_test PRIVATE
../src
)

target_link_libraries(initial_world_loading_perf_test PRIVATE
    gtest_main
    luminumbra_common
)

# Gtest-free worldgen timing probe. Uses public engine APIs only. It is not a
# gtest target, so its smoke run is a direct add_test rather than discovery.
add_executable(worldgen_probe
    diagnostics/worldgen_probe.cpp
)

target_compile_definitions(worldgen_probe PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)

target_include_directories(worldgen_probe PRIVATE
../src
)

target_link_libraries(worldgen_probe PRIVATE
    luminumbra_common
)

luminumbra_configure_first_party_target(worldgen_probe)

if(NOT Python3_EXECUTABLE)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
endif()
add_test(NAME WorldgenProbeSmoke
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/ci/check_worldgen_probe_smoke.py"
            --probe "$<TARGET_FILE:worldgen_probe>"
            --out "${CMAKE_CURRENT_BINARY_DIR}/worldgen_probe_smoke.json")
set_tests_properties(WorldgenProbeSmoke PROPERTIES LABELS "perf" TIMEOUT 120)

# The survey and its fixtures are diagnostic only. Keep the CLI free of gtest.
add_library(mountain_survey STATIC diagnostics/MountainSurvey.cpp)
target_include_directories(mountain_survey PUBLIC ../src ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(mountain_survey PUBLIC LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(mountain_survey PUBLIC luminumbra_common nlohmann_json)
luminumbra_configure_first_party_target(mountain_survey)
luminumbra_pin_fp_determinism(mountain_survey)

add_executable(mountain_probe diagnostics/mountain_probe.cpp)
target_link_libraries(mountain_probe PRIVATE mountain_survey)
luminumbra_configure_first_party_target(mountain_probe)
luminumbra_pin_fp_determinism(mountain_probe)

add_executable(mountain_survey_test shield/mountain_survey_test.cpp)
target_link_libraries(mountain_survey_test PRIVATE mountain_survey gtest_main)
luminumbra_configure_first_party_target(mountain_survey_test)
add_test(NAME MountainSurvey COMMAND mountain_survey_test --gtest_filter=MountainSurvey.*)
add_test(NAME MountainProbeSmoke
    COMMAND mountain_probe --out "${CMAKE_CURRENT_BINARY_DIR}/mountain-smoke"
            --seed 424242 --size-m 640 --step-m 16
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/worldgen/mountains/bold.json")
set_tests_properties(MountainProbeSmoke PROPERTIES LABELS "perf" TIMEOUT 120)
add_test(NAME MountainProbeCreaseSmoke
    COMMAND mountain_probe --out "${CMAKE_CURRENT_BINARY_DIR}/mountain-crease-smoke"
            --seed 424242 --size-m 640 --step-m 16
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/worldgen/mountains/ridgeline.json"
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/worldgen/mountains/massif.json"
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/worldgen/mountains/stepped.json")
set_tests_properties(MountainProbeCreaseSmoke PROPERTIES LABELS "perf" TIMEOUT 120)
add_test(NAME MountainCapturePlan
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/test_mountain_capture_plan.py")
add_test(NAME MountainSurveyMap
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/test_mountain_survey_map.py")

# Manual cold-load latency diagnostic. It exercises twenty interactive loads at
# radius 12/4 with the watchdog armed, but deliberately makes no machine-speed
# claim. The required performance workflow uses paired relative observations.
add_executable(world_load_bounded_test
    performance/world_load_bounded_test.cpp
)

target_compile_definitions(world_load_bounded_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)

target_include_directories(world_load_bounded_test PRIVATE
../src
)

target_link_libraries(world_load_bounded_test PRIVATE
    gtest_main
    luminumbra_common
)

# per-species behaviour data (IAUS "brain" overrides +
# "genome_ranges" in the species JSON schema). Pure CPU (registry parse + brain
# arbiter + breeding operators; no GL, no world) — pins the byte-identical-defaults
# law: absent/default JSON resolves the compiled constants exactly, an override
# changes the loaded table. Cloned from the world_load_bounded_test block above.
add_executable(species_behavior_overrides_test
    sim/species_behavior_overrides_test.cpp
)

target_compile_definitions(species_behavior_overrides_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)

target_include_directories(species_behavior_overrides_test PRIVATE
../src
../src/luminumbra_common
)

target_link_libraries(species_behavior_overrides_test PRIVATE
    gtest_main
    luminumbra_common
)

# perf-lane-and-ecology-tick ( / ): the EcologyTickPerf gate exe. A
# standalone target (NOT folded into common_tests) so the validator gate can run
# JUST this measurement (300 ticks x 3 roster sizes) without dragging the whole
# common test suite, and so it can be built in release for representative numbers.
# Links luminumbra_common (PUBLIC entt + nlohmann_json) + gtest; no world/GL.
add_executable(ecology_tick_perf_test
    sim/ecology_tick_perf_test.cpp
)

target_compile_definitions(ecology_tick_perf_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(ecology_tick_perf_test PRIVATE
../src
../src/luminumbra_common
)

target_link_libraries(ecology_tick_perf_test PRIVATE
    gtest_main
    luminumbra_common
)

add_executable(runtime_world_visual_validation_test
    performance/runtime_world_visual_validation_test.cpp
    ../src/luminumbra_server/modes/ModeHelpers.cpp
    ../src/luminumbra_server/modes/Replay.cpp
)

target_compile_definitions(runtime_world_visual_validation_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(runtime_world_visual_validation_test PRIVATE
../src
)

target_link_libraries(runtime_world_visual_validation_test PRIVATE
    gtest_main
    server_world_test_support
    luminumbra_common
    luminumbra_client_qa
    glfw
    glad
)

# Calls the production artifact writer with synthetic captures, without a GL
# context or scenario execution. PowerShell validates both emitted schemas.
add_executable(far_ladder_oracle_writer_fixture
    client/far_ladder_oracle_writer_fixture.cpp
)
target_link_libraries(far_ladder_oracle_writer_fixture PRIVATE luminumbra_client_qa)
luminumbra_configure_first_party_target(far_ladder_oracle_writer_fixture)

if(WIN32)
    target_link_libraries(runtime_world_visual_validation_test PRIVATE opengl32)
    target_link_libraries(storm_lighting_test PRIVATE opengl32)
    target_link_libraries(far_ladder_oracle_writer_fixture PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(runtime_world_visual_validation_test PRIVATE ${OPENGL_LIBRARIES})
    target_link_libraries(storm_lighting_test PRIVATE ${OPENGL_LIBRARIES})
    target_link_libraries(far_ladder_oracle_writer_fixture PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(runtime_world_visual_validation_test PRIVATE OpenGL::GL)
    target_link_libraries(storm_lighting_test PRIVATE OpenGL::GL)
    target_link_libraries(far_ladder_oracle_writer_fixture PRIVATE OpenGL::GL)
endif()

#   spike benchmark (manual/excluded-by-default: Debug runtime
# can exceed 60s; evidence-only, not a required gate). Registered with add_test
# under a "manual" label below so it stays out of the default ctest selection
# (run explicitly: ctest -L manual -R ShieldRtSpike).
add_executable(shieldrt_spike_bench
    performance/shieldrt_spike_bench.cpp
)

target_compile_definitions(shieldrt_spike_bench PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(shieldrt_spike_bench PRIVATE
../src
)

target_link_libraries(shieldrt_spike_bench PRIVATE
    gtest_main
    luminumbra_common
)

#   GPU tracer micro-profile (manual/GPU: needs a real GL
# context + GPU. Debug SDF-volume build can exceed 60s.) Re-runs the same two
# far-field tracers as compute kernels and times them with GL_TIME_ELAPSED to
# confirm the  spike's heightfield-primary conclusion on hardware;
# emits shieldrt-tracer-profile.json. Shares shieldrt_far_field.h with the spike.
add_executable(shieldrt_tracer_profile_gpu
    performance/shieldrt_tracer_profile_gpu.cpp
)

target_compile_definitions(shieldrt_tracer_profile_gpu PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(shieldrt_tracer_profile_gpu PRIVATE
../src
)

target_link_libraries(shieldrt_tracer_profile_gpu PRIVATE
    gtest_main
    luminumbra_common
    glfw
    glad
)

if(WIN32)
    target_link_libraries(shieldrt_tracer_profile_gpu PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_tracer_profile_gpu PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_tracer_profile_gpu PRIVATE OpenGL::GL)
endif()

# Standalone far-field ground-truth parity gate (manual/GPU). It proves the
# heightfield max-mip march hits the real analytic surface and emits
# shieldrt-far-field-parity.json. Shares the harness + builders with the profile.
add_executable(shieldrt_far_field_parity_gpu
    performance/shieldrt_far_field_parity_gpu.cpp
)

target_compile_definitions(shieldrt_far_field_parity_gpu PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(shieldrt_far_field_parity_gpu PRIVATE
../src
)

target_link_libraries(shieldrt_far_field_parity_gpu PRIVATE
    gtest_main
    luminumbra_common
    glfw
    glad
)

if(WIN32)
    target_link_libraries(shieldrt_far_field_parity_gpu PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_far_field_parity_gpu PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_far_field_parity_gpu PRIVATE OpenGL::GL)
endif()

# far-field G-buffer raymarch validated offscreen.
# Manual/GPU. Proves the fullscreen far-field raymarch writes correct deferred
# G-buffer values (view-space position, octahedral normal, gl_FragDepth) before
# live RenderPipeline wiring; emits shieldrt-far-field-gbuffer.json.
add_executable(shieldrt_far_field_gbuffer_gpu
    performance/shieldrt_far_field_gbuffer_gpu.cpp
)

target_compile_definitions(shieldrt_far_field_gbuffer_gpu PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(shieldrt_far_field_gbuffer_gpu PRIVATE
../src
)

target_link_libraries(shieldrt_far_field_gbuffer_gpu PRIVATE
    gtest_main
    luminumbra_common
    glfw
    glad
)

if(WIN32)
    target_link_libraries(shieldrt_far_field_gbuffer_gpu PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_far_field_gbuffer_gpu PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_far_field_gbuffer_gpu PRIVATE OpenGL::GL)
endif()

# GPU max-mip reduction parity. Manual/GPU. Proves the
# GPU max-reduction acceleration-structure build matches the CPU BuildHeightMaxMip
# reference byte-for-byte; emits shieldrt-far-field-maxmip.json.
add_executable(shieldrt_far_field_maxmip_gpu
    performance/shieldrt_far_field_maxmip_gpu.cpp
)

target_compile_definitions(shieldrt_far_field_maxmip_gpu PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(shieldrt_far_field_maxmip_gpu PRIVATE
../src
)

target_link_libraries(shieldrt_far_field_maxmip_gpu PRIVATE
    gtest_main
    luminumbra_common
    glfw
    glad
)

if(WIN32)
    target_link_libraries(shieldrt_far_field_maxmip_gpu PRIVATE opengl32)
elseif(APPLE)
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_far_field_maxmip_gpu PRIVATE ${OPENGL_LIBRARIES})
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(shieldrt_far_field_maxmip_gpu PRIVATE OpenGL::GL)
endif()

# Allocation replacement stays isolated from the other test executables.
add_executable(regional_scent_allocation_test common/regional_scent_allocation_test.cpp)
target_include_directories(regional_scent_allocation_test PRIVATE ../src)
target_link_libraries(regional_scent_allocation_test PRIVATE gtest_main luminumbra_common)

add_executable(replication_delta_allocation_test common/replication_delta_allocation_test.cpp
    support/AllocationScope.cpp)
target_link_libraries(replication_delta_allocation_test PRIVATE gtest_main luminumbra_common)

# Keep throwing allocation replacement isolated from every other test executable.
add_executable(native_file_ownership_test common/native_file_ownership_test.cpp)
target_include_directories(native_file_ownership_test PRIVATE ../src ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(native_file_ownership_test PRIVATE gtest_main luminumbra_common)

# Frontier gate fixtures: the lua-api-manifest and scalar-field-diffusion gates
# assert at static initialization, the instinct and loopback gates are called
# from the gtest cases in network_state_hash_gate_test.cpp.
add_executable(frontier_gates_test
    ${_authority_profile_test_seam}
    common/RegionConsumerGate_test.cpp
    ai/creature_secondary_region_gates_test.cpp
    network/network_state_hash_gate_test.cpp
    network/network_loopback_authority_gate_test.cpp
    ai/instinct_planner_gate_test.cpp
    ai/instinct_system_test.cpp
    ai/instinct_locomotion_test.cpp
    ai/astar_grid_test.cpp
    ai/scent_field_test.cpp
    ai/scent_field_gates_test.cpp
    ai/deterministic_rng_test.cpp
    ai/perception_test.cpp
    ai/evolution_test.cpp
    ai/plant_growth_test.cpp
    ai/utility_ai_test.cpp
    ai/creature_brain_test.cpp
    ai/creature_brain_system_test.cpp
    ai/creature_flight_test.cpp
    ai/creature_wounds_test.cpp
    ai/creature_reproduction_test.cpp
    ai/creature_identity_test.cpp
    ai/flocking_test.cpp
    ai/foraging_test.cpp
    ai/resource_order_test.cpp
    ai/creature_divergence_test.cpp
    ai/awareness_test.cpp
    ai/perception_system_test.cpp
    ai/perception_identity_order_test.cpp
    ai/perception_substrate_test.cpp
    ai/creature_brain_substrate_test.cpp
    ai/scent_steering_system_test.cpp
    ai/scent_deposit_system_test.cpp
    ai/traversal_identity_permutation_test.cpp
    ai/ecology_demo_test.cpp
    ai/stimulus_channel_gate_test.cpp
    ai/aether_stimulus_test.cpp
    ai/perception_scent_hardening_test.cpp
    ai/utility_instinct_hardening_test.cpp
    ai/flocking_evolution_hardening_test.cpp
    scripting/SimScriptDeterminism_test.cpp
    scripting/lua_api_manifest_gate_test.cpp
    scripting/lua_sandbox_escape_test.cpp
    scripting/aether_script_binding_test.cpp
    fields/scalar_field_diffusion_gate_test.cpp
    fields/energy_field_state_test.cpp
    fields/source_identity_test.cpp
    persistence/world_save_service_test.cpp
    persistence/creature_body_codec_test.cpp
    persistence/creature_persistence_test.cpp
    ai/creature_body_mirror_test.cpp
    ai/creature_tier_transfer_test.cpp
    persistence/plant_persistence_test.cpp
    persistence/plant_v2_test.cpp
    persistence/world_save_region_format_test.cpp
    persistence/persistence_hardening_test.cpp
    persistence/water_cursor_hash_test.cpp
    persistence/save_load_corruption_corpus_test.cpp
    persistence/SaveTransaction_test.cpp
    persistence/recovery_durability_test.cpp
    persistence/native_recovery_fixture.cpp
    persistence/native_recovery_fixture_test.cpp
)

# The save service and world-open refusal regressions also exceed the default COFF
# section count on both Windows toolchains.
if(MSVC)
    set_source_files_properties(persistence/world_save_service_test.cpp PROPERTIES
        COMPILE_OPTIONS "/bigobj")
elseif(MINGW)
    set_source_files_properties(persistence/world_save_service_test.cpp PROPERTIES
        COMPILE_OPTIONS "-Wa,-mbig-obj")
endif()
if(MSVC)
    set_source_files_properties(persistence/world_open_refusal_test.cpp PROPERTIES
        COMPILE_OPTIONS "/bigobj")
elseif(MINGW)
    set_source_files_properties(persistence/world_open_refusal_test.cpp PROPERTIES
        COMPILE_OPTIONS "-Wa,-mbig-obj")
endif()

# The region consumer regressions also exceed the default COFF section count.
if(MSVC)
    set_source_files_properties(common/RegionConsumerGate_test.cpp PROPERTIES
        COMPILE_OPTIONS "/bigobj")
elseif(MINGW)
    set_source_files_properties(common/RegionConsumerGate_test.cpp PROPERTIES
        COMPILE_OPTIONS "-Wa,-mbig-obj")
endif()

target_compile_definitions(frontier_gates_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)

target_include_directories(frontier_gates_test PRIVATE
../src
${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(frontier_gates_test PRIVATE
    gtest_main
    luminumbra_common
)

add_executable(save_format_v1_freeze_test persistence/save_format_v1_freeze_test.cpp)
target_link_libraries(save_format_v1_freeze_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(save_format_v1_freeze_test)

# Exercise the shipping server runner and the client's GameSession open paths.
add_executable(world_open_refusal_test
    ${_authority_profile_test_seam}
    persistence/world_open_refusal_test.cpp
    persistence/requested_subhash_test.cpp
    ../src/luminumbra_client/ui/core/UIHotReload.cpp
    common/SimBudgetWorldParity_test.cpp
    common/EffectivePresetIdentity_test.cpp
    common/ExtractionCompatibility_test.cpp
    common/ReplayModeAdmission_test.cpp
    common/BenchArtifactMode_test.cpp
    common/SurfaceWorkBudget_test.cpp
    # One owner per tick: the session and runner hosts.
    simulation/BodyHosts_test.cpp
    simulation/BodyServerCutover_test.cpp
    simulation/BalancedBodies_test.cpp
    simulation/DurableBodies_test.cpp
    simulation/BipedRoster_test.cpp
    simulation/RaceBodies_test.cpp
    simulation/SettledEye_test.cpp
    net/BodyPredictionHistory_test.cpp
    net/BodyPredictionSoak_test.cpp
    common/BodyReplayCheckpoints_test.cpp
    persistence/PlayerBodyContinuation_test.cpp
    ../src/luminumbra_server/modes/Replicate.cpp
    ../src/luminumbra_client/world/WorldgenOverride.cpp
    persistence/async_saved_world_catalog_test.cpp
    persistence/saved_world_catalog_responsiveness_test.cpp
    persistence/host_scheduler_fault_test.cpp
    persistence/verified_snapshot_region_test.cpp
    ../src/luminumbra_server/modes/ModeHelpers.cpp
    ../src/luminumbra_server/modes/Replay.cpp
    ../src/luminumbra_server/modes/Heavy.cpp
    ../src/luminumbra_server/modes/Lockstep.cpp
    ../src/luminumbra_server/modes/AetherBench.cpp
    ../src/luminumbra_server/modes/WindBench.cpp
)
target_include_directories(world_open_refusal_test PRIVATE ../src ../src/luminumbra_common ../src/luminumbra_client)
target_compile_definitions(world_open_refusal_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(world_open_refusal_test PRIVATE gtest_main server_world_test_support luminumbra_common luminumbra_save_fixture_support server_smoke_artifact_test_support)

# Surface admission exercises both shipping launch parsers without a device.
add_executable(runtime_surface_options_test
    client/runtime_surface_options_test.cpp
)
target_include_directories(runtime_surface_options_test PRIVATE
    ../src
    ../src/luminumbra_client
)
target_link_libraries(runtime_surface_options_test PRIVATE
    capture_launch_test_support
    gtest_main
    luminumbra_common
    nlohmann_json
    glm
)

# Second-class adversarial pass: Jolt tunneling / penetration test. A fast
# dynamic sphere fired at a thin static heightfield floor must not pass through it.
# Drives the real PhysicsSystem (luminumbra_common carries Jolt) -- no GL needed.
add_executable(jolt_tunneling_test
    physics/jolt_tunneling_test.cpp
)

target_include_directories(jolt_tunneling_test PRIVATE
../src
../src/luminumbra_common
../include
)

target_link_libraries(jolt_tunneling_test PRIVATE
    gtest_main
    luminumbra_common
)

# Physical material wiring into Jolt body creation: friction, restitution and mass land on real
# bodies, unmarked bodies keep Jolt's defaults. Real PhysicsSystem, no GL.
add_executable(physical_material_body_test physics/physical_material_body_test.cpp)
target_compile_definitions(physical_material_body_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(physical_material_body_test PRIVATE ../src ../src/luminumbra_common ../include)
target_link_libraries(physical_material_body_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(physical_material_body_test)

# Destructible props: fracture sidecar loader, staged break/support/debris/settle
# simulation, persistence and replication codecs. The synthetic wall fixture is
# generated at build time by the same script the Python contract tests use.
set(fracture_fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/fracture")
set(fracture_fixture_script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/fracture/make_fracture_fixture.py")
add_custom_command(
    OUTPUT "${fracture_fixture_dir}/synthetic_wall.glb" "${fracture_fixture_dir}/synthetic_wall.fracture.json"
    COMMAND "${Python3_EXECUTABLE}" -B "${fracture_fixture_script}" "${fracture_fixture_dir}"
    DEPENDS "${fracture_fixture_script}" "${CMAKE_SOURCE_DIR}/tools/blender/fixtures/make_fixtures.py"
            "${CMAKE_SOURCE_DIR}/tools/blender/validate_glb.py"
    VERBATIM)
add_custom_target(fracture_fixture DEPENDS
    "${fracture_fixture_dir}/synthetic_wall.glb" "${fracture_fixture_dir}/synthetic_wall.fracture.json")
add_dependencies(world_content_kit_test fracture_fixture)
target_compile_definitions(world_content_kit_test PRIVATE FRACTURE_FIXTURE_DIR="${fracture_fixture_dir}")
add_executable(destruction_test destruction/destruction_test.cpp)
add_dependencies(destruction_test fracture_fixture)
target_compile_definitions(destruction_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    FRACTURE_FIXTURE_DIR="${fracture_fixture_dir}")
target_include_directories(destruction_test PRIVATE
../src
../src/luminumbra_common
../include
)
target_link_libraries(destruction_test PRIVATE
    gtest_main
    luminumbra_common
)
add_test(NAME FractureContractPython COMMAND "${Python3_EXECUTABLE}" -B
    ${CMAKE_SOURCE_DIR}/tools/blender/test_validate_fracture.py)

# Physics surface queries for audio raycasts: real Jolt surface normals
# (flat/ramp/from-below opposition flip, dynamic-sphere radial) + the worldgen
# material seam (SurfaceVertexMaterial vs the legacy Y-band fallback). Drives
# the real PhysicsSystem + a headless SHIELD_WorldSystem -- no GL needed.
add_executable(surface_query_test
    physics/CaveCollision_test.cpp
    physics/CaveRoute_test.cpp
    physics/surface_query_test.cpp
)

target_compile_definitions(surface_query_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")

target_include_directories(surface_query_test PRIVATE
../src
../src/luminumbra_common
../include
)

target_link_libraries(surface_query_test PRIVATE
    gtest_main
    luminumbra_common
)

# real physics-raycast audio occlusion. Compiles AudioSpatialCluster.cpp
# directly (now decoupled from miniaudio) + links luminumbra_common for the Jolt
# PhysicsSystem::calculate_audio_occlusion raycast; no client/GL link needed.
add_executable(audio_occlusion_test
    audio/audio_occlusion_test.cpp
../src/luminumbra_client/audio/AudioSpatialCluster.cpp
)
target_include_directories(audio_occlusion_test PRIVATE
../src
../src/luminumbra_client
../src/luminumbra_common
../include
)
target_link_libraries(audio_occlusion_test PRIVATE
    gtest_main
    luminumbra_common
)

# Bounded library occlusion, multi-wall transmission, doorway diffraction, ray budget,
# hysteresis, and device-free miniaudio level + low-pass DSP verification.
add_executable(acoustic_occlusion_test
    audio/acoustic_occlusion_test.cpp
)
target_compile_definitions(acoustic_occlusion_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(acoustic_occlusion_test PRIVATE
    ../src
    ../src/luminumbra_client
    ../src/luminumbra_common
    ../include
)
target_link_libraries(acoustic_occlusion_test PRIVATE
    gtest_main
    luminumbra_audio
    luminumbra_common
    miniaudio
    nlohmann_json
    glm
)
luminumbra_deploy_steam_audio(acoustic_occlusion_test)
luminumbra_configure_first_party_target(acoustic_occlusion_test)

# Bounded ray-probe acoustic environment estimator (synthetic room ordering,
# material-table absorption, amortised per-frame ray budget, hysteresis,
# authored biome/zone overrides, and Jolt PhysicsSystem probe integration).
add_library(acoustic_environment_test_support STATIC
    ../src/luminumbra_client/audio/AcousticEnvironmentEstimator.cpp
)
target_include_directories(acoustic_environment_test_support PRIVATE
    ../src
    ../src/luminumbra_client
    ../src/luminumbra_common
    ../include
)
target_link_libraries(acoustic_environment_test_support PRIVATE luminumbra_common)
luminumbra_configure_first_party_target(acoustic_environment_test_support)

add_executable(acoustic_environment_estimator_test
    audio/acoustic_environment_estimator_test.cpp
)
target_compile_definitions(acoustic_environment_estimator_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(acoustic_environment_estimator_test PRIVATE
    ../src
    ../src/luminumbra_client
    ../src/luminumbra_common
    ../include
)
target_link_libraries(acoustic_environment_estimator_test PRIVATE
    gtest_main
    acoustic_environment_test_support
    luminumbra_common
)
luminumbra_configure_first_party_target(acoustic_environment_estimator_test)

# Exercise real weather records and physics hits without a renderer or audio device.
add_executable(thunder_propagation_test audio/thunder_propagation_test.cpp)
target_compile_definitions(thunder_propagation_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(thunder_propagation_test PRIVATE
    ../include ../src ../src/luminumbra_common ../src/luminumbra_client)
target_link_libraries(thunder_propagation_test PRIVATE
    gtest_main luminumbra_audio luminumbra_common glm::glm nlohmann_json)
luminumbra_deploy_steam_audio(thunder_propagation_test)
luminumbra_configure_first_party_target(thunder_propagation_test)

# Metrics regressions exercise the production propagation API without an audio device.
add_executable(audio_propagation_metrics_test
    audio/audio_propagation_metrics_test.cpp
    ../src/luminumbra_client/audio/AudioPropagationSystem.cpp
)
target_include_directories(audio_propagation_metrics_test PRIVATE
    ../src
    ../src/luminumbra_client
    ../src/luminumbra_common
)
target_link_libraries(audio_propagation_metrics_test PRIVATE
    luminumbra_audio
    gtest_main
    luminumbra_common
    miniaudio
    nlohmann_json
    glm
)
luminumbra_deploy_steam_audio(audio_propagation_metrics_test)
target_compile_definitions(audio_propagation_metrics_test PRIVATE
    LUMINUMBRA_AUDIO_PROPAGATION_TESTING=1
)
luminumbra_configure_first_party_target(audio_propagation_metrics_test)

# prune guard — compile-sentinel that the SURVIVING audio headers still build
# (fails if anything leans on a deleted orphan) + asserts the 7 retired bank manifests are
# gone. Includes MiniaudioManager.h so needs the miniaudio + nlohmann_json link interface.
add_executable(audio_prune_guard_test
    audio/audio_prune_guard_test.cpp
)
target_compile_definitions(audio_prune_guard_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(audio_prune_guard_test PRIVATE
../src
../src/luminumbra_client
)
target_link_libraries(audio_prune_guard_test PRIVATE
    gtest_main
    luminumbra_common
    miniaudio
    nlohmann_json
    glm
)

# The early --version scan skips option values; it is header-only (no GL/device).
add_executable(engine_version_scan_test
    core/engine_version_scan_test.cpp
)
target_include_directories(engine_version_scan_test PRIVATE
    ../src
)
target_link_libraries(engine_version_scan_test PRIVATE
    gtest_main
    luminumbra_common
)

# Saved spawn anchors are stance-independent; tree impostor policy uses the
# shared LUMIN_TREE_IMPOSTORS predicate (header-only; no GL/device).
add_executable(client_policy_test
    client/client_policy_test.cpp
)
target_include_directories(client_policy_test PRIVATE
    ../src
    ../src/luminumbra_client
)
target_link_libraries(client_policy_test PRIVATE
    luminumbra_client_shipping
    gtest_main
    glm::glm
    luminumbra_common
)

add_executable(component_presentation_test
    client/component_presentation_test.cpp
    ../src/luminumbra_client/app/ComponentPresentation.cpp
)
target_include_directories(component_presentation_test PRIVATE
    ../src
    ../src/luminumbra_client
)
target_link_libraries(component_presentation_test PRIVATE
    gtest_main
    glm::glm
    luminumbra_common
    Luminumbra::ModuleContracts
)
target_compile_definitions(component_presentation_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(component_presentation_test)

# Real key callback + ownership router + developer console + LocalBodyHost: a one-shot
# Jump/Crouch queued before a capture opens must never replay after it closes. Uses a
# hidden no-API window (no GL context) and the shared client library.
add_executable(input_capture_one_shot_test
    client/input_capture_one_shot_test.cpp
    client/player_choices_test.cpp
    client/free_camera_test.cpp
    client/BodyDeviceParity_test.cpp
    client/BodyPredictionHost_test.cpp
    client/BodyTuning_test.cpp
    client/BodyView_test.cpp
    client/CameraClearance_test.cpp
    client/BodyAimView_test.cpp
    client/BodyHostCutover_test.cpp
    client/BodyFeelMatrix_test.cpp
    client/BodyHandsInput_test.cpp
    rendering/BodyCapture_test.cpp
)
target_include_directories(input_capture_one_shot_test PRIVATE
../src
../src/luminumbra_client
)
target_link_libraries(input_capture_one_shot_test PRIVATE
    gtest_main
    luminumbra_client_qa
    luminumbra_client
)

# edge-triggered physics binding log. Links the shared device-free audio manager
# (constructor only; Init() never opens a device).
add_executable(audio_physics_binding_test
    audio/audio_physics_binding_test.cpp
    # FrameAudioState owns the cave voices, so its Reset() needs them, and they need
    # the cave content, its part sounds and its scene placement.
    ../src/luminumbra_client/app/CaveContent.cpp
    ../src/luminumbra_client/app/CaveDressing.cpp
    ../src/luminumbra_client/app/CaveLive.cpp
    ../src/luminumbra_client/audio/PropAudio.cpp
    ../src/luminumbra_client/rendering/static_scene/StaticScene.cpp
    ../src/luminumbra_common/authoring/PrefabScene.cpp
)
target_include_directories(audio_physics_binding_test PRIVATE
../src
../src/luminumbra_client
../src/luminumbra_common
../include
)
target_link_libraries(audio_physics_binding_test PRIVATE
    gtest_main
    luminumbra_audio
    luminumbra_common
    miniaudio
    nlohmann_json
    glm
    spdlog::spdlog
)
luminumbra_deploy_steam_audio(audio_physics_binding_test)

find_package(Threads REQUIRED)

add_test(NAME NativeMeasurements COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/qualify/test_native_measurements.py")

# Keep the wake reproduction small and instrument the actual pool, including
# its IO workers, when checking races. Never link an uninstrumented engine copy.
add_executable(job_dispatch_probe EXCLUDE_FROM_ALL common/JobSystem_test.cpp)
target_include_directories(job_dispatch_probe PRIVATE ../src ../src/luminumbra_common ../include)
target_link_libraries(job_dispatch_probe PRIVATE gtest_main luminumbra_common Threads::Threads)
luminumbra_configure_first_party_target(job_dispatch_probe)
luminumbra_stamp_performance_executable(job_dispatch_probe)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # The thread sanitizer cannot share a process with the address sanitizer of an ASan build.
    add_executable(job_wake_tsan EXCLUDE_FROM_ALL
        common/JobSystem_test.cpp
        ../src/luminumbra_common/core/JobSystem.cpp
        ../src/luminumbra_common/core/IoExecutor.cpp
        ../src/luminumbra_common/core/Log.cpp
        ../src/luminumbra_common/core/BoundedConsoleSink.cpp)
    target_include_directories(job_wake_tsan PRIVATE ../src ../src/luminumbra_common ../include)
    target_link_libraries(job_wake_tsan PRIVATE gtest_main Threads::Threads spdlog::spdlog entt glm::glm)
    luminumbra_configure_first_party_target(job_wake_tsan NO_ADDRESS_SANITIZER)
    luminumbra_stamp_performance_executable(job_wake_tsan)
    target_compile_options(job_wake_tsan PRIVATE -fsanitize=thread -fno-omit-frame-pointer -g)
    target_link_options(job_wake_tsan PRIVATE -fsanitize=thread)
endif()

add_executable(local_capture_test client/local_capture_test.cpp)
target_compile_definitions(local_capture_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(local_capture_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(local_capture_test)
luminumbra_stamp_performance_executable(local_capture_test)

add_executable(inspector_registry_test common/InspectorRegistry_test.cpp)
target_include_directories(inspector_registry_test PRIVATE ../src/luminumbra_common)
target_link_libraries(inspector_registry_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(inspector_registry_test)

# Developer foundations compile directly, without the client or graphics libraries.
add_library(command_registry_test_support STATIC
    ../src/luminumbra_client/app/UiInputService.cpp
    ../src/luminumbra_client/app/UiInputRouter.cpp
)
target_link_libraries(command_registry_test_support PRIVATE Luminumbra::Commands)
target_include_directories(command_registry_test_support
    PUBLIC ../src/luminumbra_common
    PRIVATE ../src/luminumbra_client)
luminumbra_configure_first_party_target(command_registry_test_support)

add_executable(developer_console_pure_test
    client/developer_console_pure_test.cpp
    client/ui_input_service_test.cpp
    ../src/luminumbra_client/app/RegisterDeveloperWidgets.cpp
    ../src/luminumbra_client/debug/DeveloperWidgetRegistry.cpp
    ../src/luminumbra_client/debug/DeveloperCommandRegistry.cpp
    ../src/luminumbra_client/debug/DeveloperConsole.cpp
    ../src/luminumbra_client/debug/DeveloperLogSink.cpp
)
target_include_directories(developer_console_pure_test PRIVATE
    ../src/luminumbra_client ../src/luminumbra_common ../include)
target_link_libraries(developer_console_pure_test PRIVATE
    gtest_main entt glm::glm Threads::Threads spdlog::spdlog command_registry_test_support)
luminumbra_configure_first_party_target(developer_console_pure_test)

# Backend-neutral gamepad seam driven through a fake backend: dead zones, hot-plug,
# keyboard-equivalent ownership gating and one-shot replay suppression. Pure CPU.
# GLFW uses a scripted reader. GameInput conversion is portable even with the option off.
add_executable(gamepad_input_test
    client/gamepad_input_test.cpp
    ../src/luminumbra_client/input/GameInputGamepadBackend.cpp
    ../src/luminumbra_client/input/GamepadInput.cpp
    ../src/luminumbra_client/input/GlfwGamepadBackend.cpp
)
target_include_directories(gamepad_input_test PRIVATE
    ../src/luminumbra_client ../src/luminumbra_common)
target_link_libraries(gamepad_input_test PRIVATE
    gtest_main glfw Threads::Threads spdlog::spdlog command_registry_test_support)
if(LUMINUMBRA_ENABLE_GAMEINPUT)
    target_link_libraries(gamepad_input_test PRIVATE luminumbra_gameinput)
endif()
luminumbra_configure_first_party_target(gamepad_input_test)

# Gamepad frames through the real LocalBodyHost (no window, no physics).
add_executable(gamepad_player_controller_test client/gamepad_player_controller_test.cpp)
target_include_directories(gamepad_player_controller_test PRIVATE
    ../src ../src/luminumbra_client)
target_link_libraries(gamepad_player_controller_test PRIVATE gtest_main luminumbra_client)
target_compile_definitions(gamepad_player_controller_test PRIVATE
    LUMINUMBRA_UI_DIR="${CMAKE_SOURCE_DIR}/data/ui")

# CPU-only ImGui acceptance compiles the pinned core directly, without GL backends
# or the complete client. The ordinary imgui target also links graphics libraries.
FetchContent_GetProperties(imgui_src SOURCE_DIR _developer_imgui_source)
add_executable(developer_console_imgui_test
    client/developer_console_imgui_test.cpp
    ../src/luminumbra_client/app/RegisterDeveloperWidgets.cpp
    ../src/luminumbra_client/debug/DeveloperWidgetRegistry.cpp
    ../src/luminumbra_client/debug/DeveloperCommandRegistry.cpp
    ../src/luminumbra_client/debug/DeveloperConsole.cpp
    ../src/luminumbra_client/debug/DeveloperConsoleUi.cpp
    ../src/luminumbra_client/debug/DeveloperLogSink.cpp
    ../src/luminumbra_client/debug/widgets/DeveloperWidgetUi.cpp
    ../src/luminumbra_client/debug/widgets/PassiveDeveloperWidgets.cpp
    ../src/luminumbra_client/debug/widgets/RenderControlWidgets.cpp
    # The inspector conversion needs only the ImGui core and the borrowed view.
    ../src/luminumbra_client/rendering/rhi/gl/InspectorImage.cpp
    "${_developer_imgui_source}/imgui.cpp"
    "${_developer_imgui_source}/imgui_draw.cpp"
    "${_developer_imgui_source}/imgui_tables.cpp"
    "${_developer_imgui_source}/imgui_widgets.cpp"
)
target_include_directories(developer_console_imgui_test PRIVATE
    ../src/luminumbra_client ../src/luminumbra_common ../src)
target_compile_definitions(developer_console_imgui_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_include_directories(developer_console_imgui_test SYSTEM PRIVATE "${_developer_imgui_source}")
target_link_libraries(developer_console_imgui_test PRIVATE
    gtest_main Threads::Threads command_registry_test_support luminumbra_common)
luminumbra_configure_first_party_target(developer_console_imgui_test)

# User-overlay persistence uses common services only; no client or GL linkage.
add_executable(developer_settings_test common/developer_settings_test.cpp)
target_include_directories(developer_settings_test PRIVATE ../src)
target_compile_definitions(developer_settings_test PRIVATE
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts"
)
target_link_libraries(developer_settings_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(developer_settings_test)

# main-loop stall detector (pure std; no window/GL/device). Fires once per
# stall episode, re-arms when the heartbeat resumes.
add_executable(hang_watchdog_test
    client/hang_watchdog_test.cpp
../src/luminumbra_client/app/HangWatchdog.cpp
)
target_include_directories(hang_watchdog_test PRIVATE
../src/luminumbra_client
)
target_link_libraries(hang_watchdog_test PRIVATE
    gtest_main
    Threads::Threads
)

# Process crash capture (core/CrashReport). Runs the child crash case by re-executing
# this binary, so it is its own executable rather than part of common_tests.
add_executable(crash_report_test
    common/crash_report_test.cpp
)
target_include_directories(crash_report_test PRIVATE
    ../src
    ../src/luminumbra_common
)
target_link_libraries(crash_report_test PRIVATE
    gtest_main
    luminumbra_common
)
luminumbra_configure_first_party_target(crash_report_test)
# Bounded console sink: separate executable so the logging-stall cases can run
# without the rest of common_tests. Fake outputs are stalled on purpose; the
# tests release them before returning.
add_executable(bounded_console_sink_test
    common/bounded_console_sink_test.cpp
)
target_include_directories(bounded_console_sink_test PRIVATE
../src
../src/luminumbra_common
)
target_link_libraries(bounded_console_sink_test PRIVATE
    gtest_main
    luminumbra_common
    Threads::Threads
)
luminumbra_configure_first_party_target(bounded_console_sink_test)

# Isolate logger first use from all engine and test-suite initialization.
add_executable(log_initialization_test common/log_initialization_test.cpp)
target_include_directories(log_initialization_test PRIVATE ../src/luminumbra_common)
target_compile_definitions(log_initialization_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(log_initialization_test PRIVATE gtest_main luminumbra_common Threads::Threads)
luminumbra_configure_first_party_target(log_initialization_test)

#  implementation note: occlusion read-back onto ma_sound volume. Pure test of the
# ComputeFinalVolume helper; includes MiniaudioManager.h so needs miniaudio + nlohmann_json.
add_executable(audio_volume_readback_test
    audio/audio_volume_readback_test.cpp
)
target_include_directories(audio_volume_readback_test PRIVATE
../src
../src/luminumbra_client
)
target_link_libraries(audio_volume_readback_test PRIVATE
    gtest_main
    luminumbra_common
    miniaudio
    nlohmann_json
    glm
)

# Default-off launch policy, null playback and explicitly requested telemetry.
# The real CLI parser and null manager run without a client, GL or audio device.
add_executable(audio_disabled_test
    audio/audio_disabled_test.cpp
)
target_include_directories(audio_disabled_test PRIVATE
../src
../src/luminumbra_client
)
target_link_libraries(audio_disabled_test PRIVATE
    capture_launch_test_support
    gtest_main
    luminumbra_common
    nlohmann_json
    glm
)

# Steady-state callback allocation/lock probe and audio-agnostic simulation digest parity.
# Runs device-free against ma_backend_null with synthetic temporary fixtures.
add_executable(audio_determinism_hygiene_test
    audio/audio_determinism_hygiene_test.cpp
    ../src/luminumbra_client/audio/EnvironmentalAudioSystem.cpp
    support/AllocationScope.cpp
)
target_compile_definitions(audio_determinism_hygiene_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_include_directories(audio_determinism_hygiene_test PRIVATE
    ../src
    ../src/luminumbra_client
    ../src/luminumbra_common
    ../include
)
target_link_libraries(audio_determinism_hygiene_test PRIVATE
    gtest_main
    acoustic_environment_test_support
    luminumbra_audio
    soundscape_test_support
    luminumbra_common
    miniaudio
    nlohmann_json
    glm
)
luminumbra_deploy_steam_audio(audio_determinism_hygiene_test)
luminumbra_configure_first_party_target(audio_determinism_hygiene_test)
luminumbra_pin_fp_determinism(audio_determinism_hygiene_test)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(audio_determinism_hygiene_test PRIVATE LUMINUMBRA_WRAP_PTHREAD)
    target_link_options(audio_determinism_hygiene_test PRIVATE
        "LINKER:--wrap=pthread_mutex_lock" "LINKER:--wrap=pthread_mutex_trylock")
endif()

# Exercise the smoke's manifest reader without linking a renderer or creating a window.
add_executable(far_horizon_stations_test client/FarHorizonStations_test.cpp
    ../src/luminumbra_client/core/scenarios/FarHorizonStations.cpp)
target_include_directories(far_horizon_stations_test PRIVATE ../src/luminumbra_client)
target_link_libraries(far_horizon_stations_test PRIVATE gtest_main nlohmann_json)
luminumbra_configure_first_party_target(far_horizon_stations_test)

# Capture pinning and size admission are pure policies without a GL dependency.
add_executable(capture_size_policy_test rendering/capture_size_policy_test.cpp)
target_include_directories(capture_size_policy_test PRIVATE ../src/luminumbra_client)
target_link_libraries(capture_size_policy_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(capture_size_policy_test)

#  capture-native update the baseline: resolution-relative gate-threshold scaling unit
# tests (core/CaptureScale.h is dependency-free, so this needs no GL/common libs).
add_executable(capture_scale_test
    rendering/capture_scale_test.cpp
)
target_include_directories(capture_scale_test PRIVATE
../src/luminumbra_client
)
target_link_libraries(capture_scale_test PRIVATE
    gtest_main
)

#  isolation/layer mode: pure config-parse unit test (core/IsolationConfig.h is
# dependency-free, so this needs no GL/common libs). Runs in the default ctest gate.
add_executable(isolation_config_test
    rendering/isolation_config_test.cpp
)
target_include_directories(isolation_config_test PRIVATE
../src/luminumbra_client
)
target_link_libraries(isolation_config_test PRIVATE
    gtest_main
)

add_executable(cloth_asset_test rendering/cloth_asset_test.cpp support/AllocationScope.cpp)
target_link_libraries(cloth_asset_test PRIVATE gtest_main luminumbra_cloth luminumbra_common)
target_compile_definitions(cloth_asset_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(cloth_asset_test)
luminumbra_pin_fp_determinism(cloth_asset_test)

add_executable(cloth_solver_test rendering/cloth_solver_test.cpp support/AllocationScope.cpp)
target_link_libraries(cloth_solver_test PRIVATE gtest_main luminumbra_cloth luminumbra_common)
luminumbra_configure_first_party_target(cloth_solver_test)
luminumbra_pin_fp_determinism(cloth_solver_test)

# Exercise the visual scenario's real asset producer without a GL context.
add_executable(skinned_test_assets_test
    rendering/skinned_test_assets_test.cpp
    ../src/luminumbra_client/core/scenarios/SkinnedMeshTestAssets.cpp
)
target_include_directories(skinned_test_assets_test PRIVATE ../src)
target_link_libraries(skinned_test_assets_test PRIVATE gtest_main luminumbra_common)

# Headless storm quit/reload continuity: drives the client scenario's real capture module
# against two GameSession instances that share one saved-world directory (issue #1870).
add_executable(storm_reload_evidence_test
    common/storm_reload_evidence_test.cpp
    ../src/luminumbra_client/core/scenarios/StormReloadEvidence.cpp
)
target_include_directories(storm_reload_evidence_test PRIVATE ../src ../src/luminumbra_common)
target_compile_definitions(storm_reload_evidence_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(storm_reload_evidence_test PRIVATE gtest_main luminumbra_common)

# Standalone main gate programs registered directly with CTest.
add_executable(eventbus_order_gate_test
    simulation/eventbus_order_gate_test.cpp
)

target_include_directories(eventbus_order_gate_test PRIVATE
../src
)

target_link_libraries(eventbus_order_gate_test PRIVATE
    luminumbra_common
)

add_executable(prop_foundations_test
    common/Ecotope_test.cpp
    common/EcotopeLandmarks_test.cpp
    common/EcotopePreview_test.cpp
    common/PropIslandFoundation_test.cpp
    common/PropStateFoundation_test.cpp
    common/Vignette_test.cpp
    common/PropModFoundation_test.cpp
)
target_compile_definitions(prop_foundations_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(prop_foundations_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(prop_foundations_test PRIVATE
    VIGNETTE_FIXTURES="${CMAKE_SOURCE_DIR}/test/fixtures/world_content")
luminumbra_configure_first_party_target(prop_foundations_test)
luminumbra_pin_fp_determinism(prop_foundations_test)

add_executable(ecotope_graph_test common/EcotopeGraph_test.cpp)
target_compile_definitions(ecotope_graph_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(ecotope_graph_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(ecotope_graph_test)
luminumbra_pin_fp_determinism(ecotope_graph_test)

add_executable(sdk_services_test sdk/Services_test.cpp sdk/Registration_test.cpp)
target_link_libraries(sdk_services_test PRIVATE
    gtest_main Luminumbra::Runtime Luminumbra::SimulationClock Luminumbra::Fields)
luminumbra_configure_first_party_target(sdk_services_test)
luminumbra_pin_fp_determinism(sdk_services_test)

# Mode selection without a world: the test supplies every mode function itself.
add_executable(server_modes_test server/ServerModes_test.cpp
    ../src/luminumbra_server/modes/ServerModes.cpp
    ../src/luminumbra_server/modes/SessionModes.cpp)
target_include_directories(server_modes_test PRIVATE ../src)
target_link_libraries(server_modes_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(server_modes_test)

add_executable(authority_contributor_test common/AuthorityContributor_test.cpp)
target_include_directories(authority_contributor_test PRIVATE ../src)
target_link_libraries(authority_contributor_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(authority_contributor_test)

add_executable(container_test common/Container_test.cpp)
target_include_directories(container_test PRIVATE ../src)
target_link_libraries(container_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(container_test PRIVATE
    CONTAINER_KIT_FIXTURE="${CMAKE_SOURCE_DIR}/test/fixtures/prop_containers/container_kit.json")
luminumbra_configure_first_party_target(container_test)

# World-save integration for container state; its own executable so the container wiring is
# exercised without building the rest of common_tests.
add_executable(game_session_container_persistence_test common/GameSessionContainerPersistence_test.cpp)
target_include_directories(game_session_container_persistence_test PRIVATE ../src)
target_link_libraries(game_session_container_persistence_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(game_session_container_persistence_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    CONTAINER_KIT_FIXTURE="${CMAKE_SOURCE_DIR}/test/fixtures/prop_containers/container_kit.json")
luminumbra_configure_first_party_target(game_session_container_persistence_test)

add_executable(simulated_trace_field_test common/SimulatedTraceField_test.cpp)
target_include_directories(simulated_trace_field_test PRIVATE ../src)
target_link_libraries(simulated_trace_field_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(simulated_trace_field_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(simulated_trace_field_test)

add_executable(explored_area_record_test common/ExploredAreaRecord_test.cpp)
target_include_directories(explored_area_record_test PRIVATE ../src)
target_link_libraries(explored_area_record_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(explored_area_record_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(explored_area_record_test)

add_executable(discovered_places_test common/DiscoveredPlaces_test.cpp)
target_include_directories(discovered_places_test PRIVATE ../src)
target_link_libraries(discovered_places_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(discovered_places_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(discovered_places_test)

add_executable(place_arranger_test common/PlaceArranger_test.cpp)
target_include_directories(place_arranger_test PRIVATE ../src)
target_link_libraries(place_arranger_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(place_arranger_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(place_arranger_test)

add_executable(module_components_test common/ModuleComponents_test.cpp)
target_include_directories(module_components_test PRIVATE ../src)
target_link_libraries(module_components_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(module_components_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(module_components_test)

add_executable(hearths_test common/Hearths_test.cpp)
target_include_directories(hearths_test PRIVATE ../src)
target_link_libraries(hearths_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(hearths_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(hearths_test)

add_executable(cooking_test common/Cooking_test.cpp)
target_include_directories(cooking_test PRIVATE ../src)
target_link_libraries(cooking_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(cooking_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(cooking_test)

add_executable(hearth_sites_test common/HearthSites_test.cpp)
target_include_directories(hearth_sites_test PRIVATE ../src)
target_link_libraries(hearth_sites_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(hearth_sites_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(hearth_sites_test)

add_executable(body_needs_test common/BodyNeeds_test.cpp)
target_include_directories(body_needs_test PRIVATE ../src ../src/luminumbra_common ../include)
target_link_libraries(body_needs_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(body_needs_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(body_needs_test)

add_executable(body_health_test
    common/BodyHealth_test.cpp
    common/BodyHealthEdges_test.cpp
    common/BodyHealthReturn_test.cpp)
target_include_directories(body_health_test PRIVATE ../src ../src/luminumbra_common ../include)
target_link_libraries(body_health_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(body_health_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(body_health_test)

add_executable(hunter_attacks_test common/HunterAttacks_test.cpp)
target_include_directories(hunter_attacks_test PRIVATE ../src ../src/luminumbra_common ../include)
target_link_libraries(hunter_attacks_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(hunter_attacks_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(hunter_attacks_test)

add_executable(living_danger_test common/LivingDanger_test.cpp)
target_include_directories(living_danger_test PRIVATE ../src ../src/luminumbra_common ../include)
target_link_libraries(living_danger_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(living_danger_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(living_danger_test)

add_executable(hearth_use_test
    client/hearth_use_test.cpp
    ../src/luminumbra_client/app/HearthUse.cpp)
target_include_directories(hearth_use_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(hearth_use_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(hearth_use_test PRIVATE gtest_main glfw luminumbra_common)
luminumbra_configure_first_party_target(hearth_use_test)

add_executable(plant_use_test
    client/plant_use_test.cpp
    ../src/luminumbra_client/app/PlantUse.cpp)
target_include_directories(plant_use_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(plant_use_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(plant_use_test PRIVATE gtest_main luminumbra_common luminumbra_save_fixture_support)
luminumbra_configure_first_party_target(plant_use_test)

add_executable(trace_stamps_test rendering/trace_stamps_test.cpp)
target_include_directories(trace_stamps_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(trace_stamps_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(trace_stamps_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(trace_stamps_test)

add_executable(hearth_look_test
    client/hearth_look_test.cpp
    client/wildfire_look_test.cpp
    client/hearth_capture_test.cpp)
target_include_directories(hearth_look_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(hearth_look_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(hearth_look_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(hearth_look_test)

# A chest's prompt, screen, sounds and look, and the plain shapes of items.
add_executable(container_use_test client/container_use_test.cpp)
target_include_directories(container_use_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(container_use_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(container_use_test PRIVATE
    gtest_main
    luminumbra_client
    luminumbra_session_world
    server_world_test_support
    luminumbra_common
    luminumbra_save_fixture_support
)
luminumbra_configure_first_party_target(container_use_test)

add_executable(loose_prop_test
    client/loose_prop_test.cpp
    ../src/luminumbra_client/app/PropUse.cpp)
target_include_directories(loose_prop_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(loose_prop_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(loose_prop_test PRIVATE gtest_main luminumbra_client)
luminumbra_configure_first_party_target(loose_prop_test)

add_executable(needs_use_test
    client/needs_use_test.cpp)
target_include_directories(needs_use_test PRIVATE ../src ../src/luminumbra_client)
target_compile_definitions(needs_use_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(needs_use_test PRIVATE gtest_main needs_use_test_support)
luminumbra_configure_first_party_target(needs_use_test)

add_executable(declared_component_test common/DeclaredComponent_test.cpp)
target_include_directories(declared_component_test PRIVATE ../src)
target_link_libraries(declared_component_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(declared_component_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(declared_component_test)

add_executable(bounded_script_test scripting/BoundedScript_test.cpp)
target_include_directories(bounded_script_test PRIVATE ../src)
target_link_libraries(bounded_script_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(bounded_script_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(bounded_script_test)

add_executable(script_module_test
    scripting/ScriptModule_test.cpp
    scripting/ScriptPackages_test.cpp)
target_include_directories(script_module_test PRIVATE ../src)
target_link_libraries(script_module_test PRIVATE gtest_main luminumbra_common)
target_compile_definitions(script_module_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(script_module_test)

add_executable(world_persistence_roundtrip_gate_test
    persistence/world_persistence_roundtrip_gate_test.cpp
)

target_include_directories(world_persistence_roundtrip_gate_test PRIVATE
../src
)

target_link_libraries(world_persistence_roundtrip_gate_test PRIVATE
    luminumbra_common
)

set(LUMINUMBRA_GATE_BUILD_PRESET "${CMAKE_BUILD_TYPE}")
string(TOLOWER "${LUMINUMBRA_GATE_BUILD_PRESET}" LUMINUMBRA_GATE_BUILD_PRESET)

add_test(NAME SimulationEventBusOrderGate COMMAND eventbus_order_gate_test)
add_test(
    NAME WorldPersistenceRoundtripGate
    COMMAND world_persistence_roundtrip_gate_test
        "${CMAKE_BINARY_DIR}/test-artifacts/persistence/world-persistence-roundtrip.json"
        "${LUMINUMBRA_GATE_BUILD_PRESET}"
)

# Discover and add the tests to CTest for running.
# DISCOVERY_TIMEOUT: the default (5s) is too short for the COLD first launch of
# these large statically-linked exes on Windows (AV scan + page-in of 100 MB+
# binaries), which spuriously failed the build with "Process terminated due to
# timeout" during the post-build gtest_discover_tests step (no test actually ran).
# 120 s is generous headroom; it only affects the one-time list-tests probe.
include(GoogleTest)
if(UNIX)
    # Isolate allocation replacement used to observe alternate-stack release.
    add_executable(crash_report_teardown_test
        common/crash_report_teardown_test.cpp
        ../src/luminumbra_common/core/CrashReport.cpp)
    target_include_directories(crash_report_teardown_test PRIVATE
        ../src
        ../src/luminumbra_common)
    target_link_libraries(crash_report_teardown_test PRIVATE gtest_main Threads::Threads)
    luminumbra_configure_first_party_target(crash_report_teardown_test)
    gtest_discover_tests(crash_report_teardown_test)
endif()
if(LUMINUMBRA_ENABLE_STATIC_PREVIEW)
    add_executable(viewport_protocol_test static_preview/viewport_protocol_test.cpp
        ../tools/static_preview/ViewportProtocol.cpp)
    target_include_directories(viewport_protocol_test PRIVATE ../tools/static_preview)
    target_link_libraries(viewport_protocol_test PRIVATE luminumbra_prefab_runtime gtest_main)
    luminumbra_configure_first_party_target(viewport_protocol_test)
    gtest_discover_tests(viewport_protocol_test PROPERTIES LABELS "authoring;tools" TIMEOUT 30)
endif()
# Renderer-independent: it builds only the failure-report unit, so every configuration runs it.
add_executable(failure_report_test static_preview/failure_report_test.cpp
    ../tools/static_preview/FailureReport.cpp)
target_include_directories(failure_report_test PRIVATE ../tools/static_preview)
target_link_libraries(failure_report_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(failure_report_test)
gtest_discover_tests(failure_report_test PROPERTIES LABELS "authoring;tools" TIMEOUT 30)
add_executable(frame_attribution_test rendering/frame_attribution_test.cpp)
target_include_directories(frame_attribution_test PRIVATE ../src)
target_link_libraries(frame_attribution_test PRIVATE frame_attribution_test_support
    gtest_main)
luminumbra_configure_first_party_target(frame_attribution_test)

add_executable(upload_budget_test rendering/upload_budget_test.cpp
    rendering/terrain_stream_ring_test.cpp)
target_include_directories(upload_budget_test PRIVATE ../src)
target_link_libraries(upload_budget_test PRIVATE gtest_main)
luminumbra_configure_first_party_target(upload_budget_test)

add_executable(effect_budgets_quotas_test rendering/effect_budgets_quotas_test.cpp)
target_include_directories(effect_budgets_quotas_test PRIVATE ../src)
target_link_libraries(effect_budgets_quotas_test PRIVATE gtest_main luminumbra_common)
luminumbra_configure_first_party_target(effect_budgets_quotas_test)

add_executable(menu_presentation_test rendering/menu_presentation_test.cpp)
target_include_directories(menu_presentation_test PRIVATE ../src)
target_link_libraries(menu_presentation_test PRIVATE frame_attribution_test_support
    gtest_main)
luminumbra_configure_first_party_target(menu_presentation_test)

add_executable(jolt_startup_test physics/jolt_startup_test.cpp)
target_include_directories(jolt_startup_test PRIVATE ../src)
target_link_libraries(jolt_startup_test PRIVATE gtest_main Jolt luminumbra_common ${CMAKE_DL_LIBS})
luminumbra_configure_first_party_target(jolt_startup_test)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(jolt_startup_test PRIVATE
        "-Wl,--export-dynamic-symbol=pthread_create"
        "-Wl,--export-dynamic-symbol=pthread_join"
        "-Wl,--export-dynamic-symbol=sem_init"
        "-Wl,--export-dynamic-symbol=sem_destroy")
endif()
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME LumfxCli
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/authoring/lumfx_cli.py"
        "$<TARGET_FILE:lumfx>" "${CMAKE_SOURCE_DIR}/docs/schemas/particle-system.v1.schema.json"
        "${CMAKE_BINARY_DIR}/generated/particles/ParticleSchema.h")
set_tests_properties(LumfxCli PROPERTIES LABELS "authoring;tools" TIMEOUT 120)
add_test(NAME JoltStartupPatchContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_jolt_startup.py")
set_tests_properties(JoltStartupPatchContract PROPERTIES LABELS "ci;tools" TIMEOUT 30)
add_test(NAME DevelIssueSyncContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_devel_issue_sync.py")
set_tests_properties(DevelIssueSyncContract PROPERTIES LABELS "ci;tools" TIMEOUT 30)
add_test(NAME ChecklistXrefContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_checklist_xref.py")
set_tests_properties(ChecklistXrefContract PROPERTIES LABELS "ci;tools" TIMEOUT 30)
add_test(NAME GeneratedHeaderTemplateContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_generated_header_templates.py")
set_tests_properties(GeneratedHeaderTemplateContract PROPERTIES LABELS "ci;tools" TIMEOUT 30)
# Windows A/W macro names (LoadLibrary, CreateFile, ...) as first-party calls
# link on Linux but rename to LoadLibraryA under <windows.h> on Windows.
add_test(NAME Win32MacroNamesContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_check_win32_macro_names.py")
set_tests_properties(Win32MacroNamesContract PROPERTIES LABELS "ci;tools" TIMEOUT 30)
# scripts/lint.sh --changed-from must format-check files directly under src/ and tools/.
add_test(NAME LintChangedFormatContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_lint_changed_format.py")
set_tests_properties(LintChangedFormatContract PROPERTIES LABELS "ci;tools" TIMEOUT 60)
add_test(NAME InlineTextureQualification COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/tools/test_inline_texture_qualification.py")
set_tests_properties(InlineTextureQualification PROPERTIES LABELS "tools" TIMEOUT 30)
# Compile database coverage for the independent fixture, without default outputs.
add_library(installed_sdk_abi_compile OBJECT EXCLUDE_FROM_ALL sdk/installed_consumer/abi.c)
target_link_libraries(installed_sdk_abi_compile PRIVATE Luminumbra::ABI)
set_target_properties(installed_sdk_abi_compile PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
add_library(installed_sdk_modules_compile OBJECT EXCLUDE_FROM_ALL sdk/installed_consumer/main.cpp)
target_link_libraries(installed_sdk_modules_compile PRIVATE Luminumbra::ModuleContracts)
luminumbra_configure_first_party_target(installed_sdk_modules_compile)
add_library(installed_sdk_session_compile OBJECT EXCLUDE_FROM_ALL sdk/session_consumer/main.cpp)
target_link_libraries(installed_sdk_session_compile PRIVATE Luminumbra::SessionHost)
luminumbra_configure_first_party_target(installed_sdk_session_compile)
# Keep independent Python cases below the existing loaded-runner deadline.
add_test(NAME InstalledSdkPackageContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 0)
set_tests_properties(InstalledSdkPackageContract PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract2 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 1)
set_tests_properties(InstalledSdkPackageContract2 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract3 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 2)
set_tests_properties(InstalledSdkPackageContract3 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract4 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 3)
set_tests_properties(InstalledSdkPackageContract4 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract5 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 4)
set_tests_properties(InstalledSdkPackageContract5 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract6 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 5)
set_tests_properties(InstalledSdkPackageContract6 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract7 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 6)
set_tests_properties(InstalledSdkPackageContract7 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract8 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 7)
set_tests_properties(InstalledSdkPackageContract8 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract9 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 8)
set_tests_properties(InstalledSdkPackageContract9 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract10 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 9)
set_tests_properties(InstalledSdkPackageContract10 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract11 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 10)
set_tests_properties(InstalledSdkPackageContract11 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract12 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 11)
set_tests_properties(InstalledSdkPackageContract12 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract13 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 12)
set_tests_properties(InstalledSdkPackageContract13 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract14 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 13)
set_tests_properties(InstalledSdkPackageContract14 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract15 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 14)
set_tests_properties(InstalledSdkPackageContract15 PROPERTIES TIMEOUT 300)
add_test(NAME InstalledSdkPackageContract16 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --contract-partition 15)
set_tests_properties(InstalledSdkPackageContract16 PROPERTIES TIMEOUT 300)
# Nested compiler startup has little margin on loaded Windows runners. Keep the
# build/run fixture on Linux; configure/install contracts run on every platform.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME InstalledSdkConsumer COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --consume)
    set_tests_properties(InstalledSdkConsumer PROPERTIES TIMEOUT 30)
    add_test(NAME InstalledSdkSession COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --session
        "${CMAKE_BINARY_DIR}" "${CMAKE_CXX_COMPILER}" "$<CONFIG>")
    set_tests_properties(InstalledSdkSession PROPERTIES TIMEOUT 300)
    add_test(NAME InstalledSdkEngine COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --engine
        "${CMAKE_BINARY_DIR}" "${CMAKE_CXX_COMPILER}" "$<CONFIG>"
        "$<TARGET_FILE:luminumbra_engine_headless>")
    set_tests_properties(InstalledSdkEngine PROPERTIES TIMEOUT 300)
    add_test(NAME InstalledSdkRuntimePackage COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --prepare-runtime)
    set_tests_properties(InstalledSdkRuntimePackage PROPERTIES TIMEOUT 30 FIXTURES_SETUP SdkRuntimePackage)
    add_test(NAME InstalledSdkRuntime COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --hosts --prepared)
    set_tests_properties(InstalledSdkRuntime PROPERTIES TIMEOUT 30 FIXTURES_REQUIRED SdkRuntimePackage)
    add_test(NAME InstalledSdkSurface COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/test/sdk/test_installed_sdk.py" --surface)
    set_tests_properties(InstalledSdkSurface PROPERTIES TIMEOUT 300)
    add_library(installed_sdk_hosts_compile OBJECT EXCLUDE_FROM_ALL
        sdk/runtime_hosts/headless.cpp sdk/runtime_hosts/graphical.cpp sdk/runtime_hosts/surface.cpp)
    target_link_libraries(installed_sdk_hosts_compile PRIVATE
        Luminumbra::Runtime Luminumbra::SimulationClock Luminumbra::Commands Luminumbra::Fields)
    luminumbra_configure_first_party_target(installed_sdk_hosts_compile)
endif()
add_test(NAME DiagnosticCapturePython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_diagnostic_capture.py")
set_tests_properties(DiagnosticCapturePython PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME DiagnosticRoisPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_diagnostic_rois.py")
set_tests_properties(DiagnosticRoisPython PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME DiagnosticChecksPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_diagnostic_checks.py")
set_tests_properties(DiagnosticChecksPython PROPERTIES LABELS "tools" TIMEOUT 60)
# Keep independent Python cases below the existing loaded-runner deadline.
add_test(NAME TemporalCapturePython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 0)
set_tests_properties(TemporalCapturePython PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython2 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 1)
set_tests_properties(TemporalCapturePython2 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython3 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 2)
set_tests_properties(TemporalCapturePython3 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython4 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 3)
set_tests_properties(TemporalCapturePython4 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython5 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 4)
set_tests_properties(TemporalCapturePython5 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython6 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 5)
set_tests_properties(TemporalCapturePython6 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython7 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 6)
set_tests_properties(TemporalCapturePython7 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython8 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 7)
set_tests_properties(TemporalCapturePython8 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython9 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 8)
set_tests_properties(TemporalCapturePython9 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython10 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 9)
set_tests_properties(TemporalCapturePython10 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython11 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 10)
set_tests_properties(TemporalCapturePython11 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython12 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 11)
set_tests_properties(TemporalCapturePython12 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython13 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 12)
set_tests_properties(TemporalCapturePython13 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython14 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 13)
set_tests_properties(TemporalCapturePython14 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython15 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 14)
set_tests_properties(TemporalCapturePython15 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython16 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 15)
set_tests_properties(TemporalCapturePython16 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython17 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 16)
set_tests_properties(TemporalCapturePython17 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython18 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 17)
set_tests_properties(TemporalCapturePython18 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython19 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 18)
set_tests_properties(TemporalCapturePython19 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython20 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 19)
set_tests_properties(TemporalCapturePython20 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython21 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 20)
set_tests_properties(TemporalCapturePython21 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython22 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 21)
set_tests_properties(TemporalCapturePython22 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython23 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 22)
set_tests_properties(TemporalCapturePython23 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython24 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 23)
set_tests_properties(TemporalCapturePython24 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython25 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 24)
set_tests_properties(TemporalCapturePython25 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython26 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 25)
set_tests_properties(TemporalCapturePython26 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython27 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 26)
set_tests_properties(TemporalCapturePython27 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython28 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 27)
set_tests_properties(TemporalCapturePython28 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython29 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 28)
set_tests_properties(TemporalCapturePython29 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython30 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 29)
set_tests_properties(TemporalCapturePython30 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython31 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 30)
set_tests_properties(TemporalCapturePython31 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython32 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 31)
set_tests_properties(TemporalCapturePython32 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython33 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 32)
set_tests_properties(TemporalCapturePython33 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython34 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 33)
set_tests_properties(TemporalCapturePython34 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython35 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 34)
set_tests_properties(TemporalCapturePython35 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython36 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 35)
set_tests_properties(TemporalCapturePython36 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython37 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 36)
set_tests_properties(TemporalCapturePython37 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython38 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 37)
set_tests_properties(TemporalCapturePython38 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython39 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 38)
set_tests_properties(TemporalCapturePython39 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalCapturePython40 COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_capture.py" --contract-partition 39)
set_tests_properties(TemporalCapturePython40 PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME TemporalMontagesPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_montages.py")
set_tests_properties(TemporalMontagesPython PROPERTIES LABELS "tools" TIMEOUT 60)

set(LUMINUMBRA_GTEST_TARGETS
    cave_dressing_test
    runtime_join_test
    session_visit_test
    atlas_features_test
    inspector_registry_test
    local_capture_test
    lumpack_test
    content_vfs_test
    mod_dependency_solver_test
    native_plugin_loader_test
    authority_contributor_test
    server_modes_test
    sdk_services_test
    container_test
    game_session_container_persistence_test
    simulated_trace_field_test
    explored_area_record_test
    discovered_places_test
    place_arranger_test
    module_components_test
    hearths_test
    cooking_test
    hearth_sites_test
    body_needs_test
    body_health_test
    hunter_attacks_test
    hearth_use_test
    container_use_test
    hearth_look_test
    plant_use_test
    trace_stamps_test
    loose_prop_test
    needs_use_test
    declared_component_test
    bounded_script_test
    script_module_test
    prop_foundations_test
    upload_budget_test
    jolt_startup_test
    frame_attribution_test
    menu_presentation_test
    graphics_capability_settings_test
    graphics_preset_classifier_test
    palette_table_test
    hardware_info_test
    client_services_test
    pix_profiler_test
    far_volume_tile_test
    far_volume_mesher_test
    far_volume_facade_test
    far_pristine_field_test
    far_frozen_water_mesh_test
    world_generation_test
    worldgen_layer_snapshot_test
    asset_processor_round_trip_test
    morph_asset_test
    client_body_kit_test
    game_assets_test
    biome_environment_test
    common_tests
    creature_continuation_test
    net_sockets_transport_test
    server_discovery_directory_test
    protocol_v1_negotiation_test
    filesystem_path_test
    unique_temp_path_test
    cloth_asset_test
    cloth_solver_test
    skinned_test_assets_test
    storm_reload_evidence_test
    tree_lod_test
    rendering_defaults_test
    look_model_test
    lighting_capabilities_test
    lighting_settings_test
    lighting_runtime_test
    light_and_effect_submission_test
    dlss_ray_reconstruction_test
    rhi_acceleration_structure_test
    hybrid_rt_shadows_test
    hybrid_rt_gi_test
    raster_reflections_test
    hybrid_rt_reflections_test
    nrd_denoiser_test
    motion_history_test
    render_history_ownership_test
    sky_deck_metrics_test
    sky_band_metrics_test
    sky_irradiance_test
    water_mesh_audit_test
    capture_manifest_test
    capture_verdict_test
    frame_health_test
    diagnostic_bundle_test
    capture_feature_profile_test
    clustered_lights_test
    storm_lighting_test
    temporal_sweep_test
    # the hemi-octa mapping test was built but never
    # registered — the atlas-bake/shader shared source of truth had zero
    # executing coverage. GL-free pure math, safe in the default lane.
    octa_impostor_test
    # mixer/ducking envelope math (CPU-only, GL-free).
    mixer_model_test
    # voice management and stylised/cinematic mix policy (CPU-only, GL-free).
    voice_mix_policy_test
    # day/night soundscape + reverb mapping math
    # (CPU-only, GL-free, no audio device).
    environmental_audio_model_test
    diffuse_reverb_test
    diffuse_reverb_hygiene_test
    creature_pose_parity_test
    soundscape_test
    audio_loudness_spectral_regression_test
    sample_field_effect_test
    accessibility_localization_test
    hud_layout_test
    ecotope_graph_test
    effect_budgets_quotas_test
    acoustic_material_table_test
    audio_device_recovery_test
    sound_engine_test
    world_sounds_test
    audio_output_test
    voice_pack_test
    acoustic_paths_test
    acoustic_spatializer_test
    soundscape_space_test
    hrtf_spatializer_test
    frame_audio_state_test
    prop_feedback_test
    # world-dressing placement determinism (CPU-only).
    places_in_world_test
    world_dressing_test
    world_anomaly_sweep_test
    foliage_cache_prune_test
    foliage_surface_slots_test
    foliage_ground_work_test
    shadow_cascade_schedule_test
    shadow_atlas_budget_test
    foliage_visual_contract_test
    render_view_test
    render_smoke_test
    render_capture_test
    capture_sdk_trigger_test
    rhi_gpu_profiling_test
    async_readback_ring_test
    dual_backend_flip_test
    registry_ownership_test
    environment_brdf_test
    pass_context_test
    canopy_render_test
    reversed_z_depth_test
    decal_box_gl_test
    shader_reflection_test
    rhi_backend_test
    rhi_vulkan_rewrite_test
    waterfall_visual_test
    particle_format_test
    particle_determinism_test
    particle_motion_test
    far_lod_worker_test
    ui_smoke_test
    ui_layout_test
    ui_page_load_test
    worldgen_preview_test
    world_entry_test
    local_body_session_test
    background_world_scan_state_test
    created_world_artifacts_test
    initial_world_loading_perf_test
    world_load_bounded_test
    # species JSON behaviour overrides — byte-identical
    # defaults + override round-trip (pure CPU, default lane).
    species_behavior_overrides_test
    runtime_world_visual_validation_test
    frontier_gates_test
    regional_scent_allocation_test
    replication_delta_allocation_test
    shader_uniform_lookup_test
    native_file_ownership_test
    save_format_v1_freeze_test
    world_open_refusal_test
    runtime_surface_options_test
    jolt_tunneling_test
    physical_material_body_test
    destruction_test
    surface_query_test
    audio_occlusion_test
    acoustic_occlusion_test
    headless_audio_harness_test
    acoustic_environment_estimator_test
    thunder_propagation_test
    audio_propagation_metrics_test
    audio_prune_guard_test
    client_policy_test
    component_presentation_test
    gamepad_input_test
    gamepad_player_controller_test
    engine_version_scan_test
    input_capture_one_shot_test
    audio_physics_binding_test
    hang_watchdog_test
    crash_report_test
    bounded_console_sink_test
    log_initialization_test
    developer_console_pure_test
    developer_console_imgui_test
    developer_settings_test
    audio_volume_readback_test
    audio_disabled_test
    audio_determinism_hygiene_test
    capture_scale_test
    capture_size_policy_test
    far_horizon_stations_test
    isolation_config_test
)

# CTest discovers each GoogleTest case as a separate process. Without -noreset,
# Xvfb resets when its last client disconnects; a new connection during that reset
# window can fail XOpenDisplay / glfwInit. Launch Xvfb with -noreset to keep the
# server up between clients. Admit one hidden-GL test at a time to limit Mesa
# memory use, while keeping CPU-only tests parallel.
set(LUMINUMBRA_GL_GTEST_TARGETS
    render_smoke_test
    input_capture_one_shot_test
    render_capture_test
    async_readback_ring_test
    dual_backend_flip_test
    registry_ownership_test
    environment_brdf_test
    pass_context_test
    canopy_render_test
    reversed_z_depth_test
    decal_box_gl_test
    shader_reflection_test
    waterfall_visual_test
    particle_determinism_test
    particle_motion_test
    far_lod_worker_test
    ui_smoke_test
    ui_page_load_test
    worldgen_preview_test
    runtime_world_visual_validation_test
    pilot_shader_reflection_test
    rhi_device_bringup_test
    rhi_pilot_flip_test
    rhi_vulkan_pass_test
    gamepad_player_controller_test
)
# register the RHI device-bringup GPU ctest only when Diligent is
# vendored in (the target does not exist otherwise).
if(LUMINUMBRA_ENABLE_DILIGENT)
    list(APPEND LUMINUMBRA_GTEST_TARGETS rhi_device_bringup_test)
    list(APPEND LUMINUMBRA_GTEST_TARGETS rhi_pilot_flip_test)
    list(APPEND LUMINUMBRA_GTEST_TARGETS rhi_vulkan_pass_test)
endif()
# register the pilot reflection-parity GPU ctest only when the
# slangc toolchain was found at configure time.
if(LUMINUMBRA_PILOT_SHADER_TEST_AVAILABLE)
    list(APPEND LUMINUMBRA_GTEST_TARGETS pilot_shader_reflection_test)
endif()
# Gate honesty: a GTEST_SKIP exits 0, so ctest counts it as PASS — meaning a suite that
# skips without a GL context could go GREEN with zero coverage on a gate runner that lacks
# GL. Skip honesty is NOT enforced here in CMake: CI post-processes the JUnit output with
# tools/ci/check_ctest_junit.py, which fails the lane on any skipped or disabled test not
# present in the script's hard-coded ALLOWED_SKIPS set.
# Manual capture tools live beside the tests they reuse and stay DISABLED_ so a
# plain run never writes review images; test/ui/theme_c.sh and mockups.sh run them
# with --gtest_also_run_disabled_tests. CTest must not register them: the JUnit
# merge refuses any disabled total. Exclude exact names only, so a real test that
# someone disables still reaches the gate and fails it.
# Invoked once per process by GnsFaultSmoke and gns_fault_matrix with a role file.
set(LUMINUMBRA_MANUAL_GTESTS_runtime_join_test
    "GnsProcessTest.DISABLED_Peer")
set(LUMINUMBRA_MANUAL_GTESTS_worldgen_preview_test
    "WorldgenPreviewTest.DISABLED_MenuPlate")
set(LUMINUMBRA_MANUAL_GTESTS_ui_smoke_test
    "Ui/ThemeCReview.DISABLED_Capture/*:UiSmokeTest.DISABLED_ThemeMockups")
# The process that BackendRestart.StartsTheSameProgramOnOpenGl starts.
set(LUMINUMBRA_MANUAL_GTESTS_rhi_vulkan_pass_test
    "BackendRestart.DISABLED_IsTheNewProcess")
if(CMAKE_VERSION VERSION_LESS 3.22)
    message(STATUS "CMake ${CMAKE_VERSION} cannot filter discovery; manual capture "
                   "cases register as disabled CTest entries")
endif()
foreach(_lum_gtest_target ${LUMINUMBRA_GTEST_TARGETS})
    set(_lum_discovery_filter)
    if(DEFINED LUMINUMBRA_MANUAL_GTESTS_${_lum_gtest_target}
            AND NOT CMAKE_VERSION VERSION_LESS 3.22)
        set(_lum_discovery_filter
            TEST_FILTER "-${LUMINUMBRA_MANUAL_GTESTS_${_lum_gtest_target}}")
    endif()
    # common_tests is parallel-safe by construction: its temp-dir fixtures use
    # per-instance unique roots and its socket tests bind ephemeral ports
    # (Listen(0)), so no RESOURCE_LOCK is needed. New tests in the aggregate
    # must keep it that way.
    if(_lum_gtest_target STREQUAL native_plugin_loader_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/native-plugins/$<CONFIG>"
            TEST_LIST ${_lum_gtest_target}_TESTS)
    elseif(_lum_gtest_target STREQUAL acoustic_occlusion_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            PROPERTIES TIMEOUT 30
            TEST_LIST ${_lum_gtest_target}_TESTS)
    elseif(_lum_gtest_target STREQUAL world_load_bounded_test)
        # This machine-sensitive latency observation is opt-in. Keep it out of
        # normal correctness lanes; the paired relative workflow is the gate.
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            PROPERTIES LABELS manual TIMEOUT 3600 RUN_SERIAL TRUE)
    elseif(_lum_gtest_target STREQUAL initial_world_loading_perf_test)
        # These measurements already run a four-thread JobSystem. Sharing the
        # runner with software GL and other world builds measures contention;
        # UCRT64 exceeded the unchanged 120-second horizon-preparation bound.
        # Keep every case in the required suite and give its measurement the CPU.
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            PROPERTIES RUN_SERIAL TRUE)
    elseif(_lum_gtest_target STREQUAL render_history_ownership_test OR
           _lum_gtest_target STREQUAL biome_environment_test OR
           _lum_gtest_target STREQUAL storm_lighting_test OR
           _lum_gtest_target STREQUAL octa_impostor_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            TEST_LIST ${_lum_gtest_target}_TESTS
            PROPERTIES TIMEOUT 30)
    elseif(_lum_gtest_target STREQUAL world_open_refusal_test)
        # Carries the populated 3,600-tick telemetry parity runs, which execute
        # three full simulations per parameter. They take about four minutes each
        # in Debug and about eight under the sanitizer on a developer machine, so
        # the workflow's 300-second default expires on a slower runner. The tick
        # count is the evidence, not the runtime: it is what proves the world hash
        # is unmoved by telemetry across both switches, so raise the bound rather
        # than shorten the run. Everything else in this target is fast; the cost of
        # the wider bound is only that a genuine hang here surfaces later.
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            NO_PRETTY_VALUES
            TEST_LIST LUMINUMBRA_WORLD_OPEN_TESTS
            PROPERTIES TIMEOUT 1800)
    elseif(_lum_gtest_target STREQUAL audio_loudness_spectral_regression_test OR
           _lum_gtest_target STREQUAL headless_audio_harness_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            PROPERTIES LABELS "audio" TIMEOUT 30
            TEST_LIST ${_lum_gtest_target}_TESTS)
    elseif(_lum_gtest_target STREQUAL voice_mix_policy_test OR
           _lum_gtest_target STREQUAL sound_engine_test OR
           _lum_gtest_target STREQUAL world_sounds_test OR
           _lum_gtest_target STREQUAL voice_pack_test OR
           _lum_gtest_target STREQUAL thunder_propagation_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            TEST_LIST ${_lum_gtest_target}_TESTS
            PROPERTIES LABELS "audio" TIMEOUT 30)
    elseif(_lum_gtest_target STREQUAL acoustic_environment_estimator_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            TEST_LIST ${_lum_gtest_target}_TESTS
            PROPERTIES TIMEOUT 30)
    elseif(_lum_gtest_target STREQUAL particle_motion_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            ${_lum_discovery_filter}
            TEST_LIST ${_lum_gtest_target}_TESTS
            PROPERTIES RESOURCE_LOCK luminumbra_gl_context
                       ENVIRONMENT "LUMINUMBRA_SHADER_CACHE=0"
                       TIMEOUT 30)
    elseif(_lum_gtest_target STREQUAL canopy_render_test OR _lum_gtest_target STREQUAL ui_smoke_test)
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            ${_lum_discovery_filter}
            TEST_LIST ${_lum_gtest_target}_TESTS
            PROPERTIES TIMEOUT 30 RESOURCE_LOCK luminumbra_gl_context
                       ENVIRONMENT "LUMINUMBRA_SHADER_CACHE=0")
    elseif(_lum_gtest_target IN_LIST LUMINUMBRA_GL_GTEST_TARGETS)
        # GL tests read attached shader sources and inject link failures, which a
        # program binary cache hit skips, and must not write the user's cache
        # directory. ProgramBinaryCache_test covers the cache with explicit paths.
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            ${_lum_discovery_filter}
            TEST_LIST ${_lum_gtest_target}_TESTS
            PROPERTIES RESOURCE_LOCK luminumbra_gl_context
                       ENVIRONMENT "LUMINUMBRA_SHADER_CACHE=0")
    else()
        gtest_discover_tests(${_lum_gtest_target} DISCOVERY_TIMEOUT 120
            ${_lum_discovery_filter}
            TEST_LIST ${_lum_gtest_target}_TESTS)
    endif()
endforeach()

# GoogleTest's discovery includes must run before case labeling and COST hints.
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/HeavyTestsCTest.cmake")

# In lab builds (Linux, no ASan) the native recovery controller runs this cell, and registers
# the other seventeen RecoveryQualification.<case>.<mechanism> cells further down.
option(LUMINUMBRA_RECOVERY_LAB "Build the native recovery guest for lab qualification" OFF)
set(_lum_recovery_lab_controller OFF)
set(_lum_matching_restore_runner frontier_gates_test)
if(LUMINUMBRA_RECOVERY_LAB AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT LUMINUMBRA_ENABLE_ASAN)
    set(_lum_recovery_lab_controller ON)
    set(_lum_matching_restore_runner native_recovery_controller_test)
endif()
# Recovery evidence accepts only this exact case/mechanism command. Other
# interruption observers are not implemented and cannot qualify matrix cells.
add_test(NAME RecoveryQualification.matching_restore.injected_fault
    COMMAND ${_lum_matching_restore_runner}
        --gtest_filter=RecoveryQualification_matching_restore.injected_fault)

# The deterministic forest geometry harness is manual because it validates a
# pinned 16k-tree workload rather than ordinary unit behavior. It guards the
# production impostor fold with draw-call and triangle-count ceilings; it makes
# no machine-specific timing claim.
add_test(NAME ForestPerfBudget COMMAND forest_perf_budget_test)
set_tests_properties(ForestPerfBudget PROPERTIES
    LABELS "manual;perf;budget"
    TIMEOUT 300)

# Over-the-wire N=32 replication soak (real TCP loopback, 32 client threads,
# ~10s wall-clock, freezes net_soak.v1). Keep the manual label so this remains
# excluded from the parallel default suite; Linux CI gates it explicitly by name
# in a serial step.
#   run: ctest -R NetSoak --output-on-failure
add_executable(net_soak_over_the_wire_test
    net/net_soak_over_the_wire_test.cpp
)
target_compile_definitions(net_soak_over_the_wire_test PRIVATE
    LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    LUMINUMBRA_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/test-artifacts")
target_include_directories(net_soak_over_the_wire_test PRIVATE
../src
../src/luminumbra_common)
target_link_libraries(net_soak_over_the_wire_test PRIVATE
    gtest_main
    luminumbra_common)
add_test(NAME NetSoak COMMAND net_soak_over_the_wire_test)
set_tests_properties(NetSoak PROPERTIES
    LABELS "manual;net;soak"
    TIMEOUT 120
    RUN_SERIAL TRUE)

# register the spike benchmark under the "manual" label. It is
# evidence-only (not a required gate) and its Debug runtime (~25s, and can exceed
# 60s under build contention) makes it a manual/excluded-by-default bench:
# exclude it from a default gate run with label-exclusion, run it deliberately by
# name or label:
#   default gate (skip it):   ctest -LE manual
#   run only the spike:       ctest -L manual -R ShieldRtSpike --output-on-failure
add_test(NAME ShieldRtSpike COMMAND shieldrt_spike_bench)
set_tests_properties(ShieldRtSpike PROPERTIES
    LABELS "manual;perf;spike"
    TIMEOUT 600)

# Simulation telemetry captures require the standard-library Python validator.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME RegionFixtureCaptureContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/test/tools/test_region_fixture_capture_contract.py")
add_test(NAME RegionFixtureRegeneratorContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/test/tools/test_regenerate_region_fixtures.py")

add_test(NAME SystemConfigIdentityPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/tools/test_system_config_identity.py")
set_tests_properties(SystemConfigIdentityPython PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME WorldEntryFilesystemWiringPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/persistence/test_world_entry_filesystem_wiring.py")
add_test(NAME FrameAttributionWiringPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/rendering/test_frame_attribution_wiring.py")
add_test(NAME ReplayWorkspacePython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/ci/test_replay_workspace.py")
add_test(NAME UploadBudgetWiringPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/rendering/test_upload_budget_wiring.py")
add_test(NAME CaveFlourishWorldResetContractPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/rendering/test_cave_flourish_world_reset_contract.py")
add_test(NAME GlNameScanWiringPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/rendering/test_gl_name_scan_wiring.py")
add_test(NAME LightingAdrContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/rendering/test_lighting_adr.py")
set_tests_properties(LightingAdrContract PROPERTIES LABELS "rendering;tools" TIMEOUT 30)
set(_common_isa_compiler_args --compiler "${CMAKE_CXX_COMPILER}")
if(MSVC)
    list(APPEND _common_isa_compiler_args --msvc)
endif()
add_test(NAME CommonLibraryIsaContract
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/gates/test_common_library_isa.py"
        ${_common_isa_compiler_args} --cmake "${CMAKE_COMMAND}")
set_tests_properties(CommonLibraryIsaContract PROPERTIES LABELS "world;tools" TIMEOUT 30)
add_test(NAME StationDiscoveryContract
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/gates/test_station_discovery.py")
add_test(NAME StationDiscoveryCliSmoke
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/gates/test_station_discovery.py"
        --cli "$<TARGET_FILE:luminumbra_station_discovery>")
add_test(NAME StationDiscoveryNumericRefusals
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/gates/test_station_discovery.py"
        --numeric-cli "$<TARGET_FILE:station_discovery_numeric_environment>")
set_tests_properties(StationDiscoveryNumericRefusals PROPERTIES LABELS "world;tools" TIMEOUT 120)
set_tests_properties(StationDiscoveryContract StationDiscoveryCliSmoke
    PROPERTIES LABELS "world;tools" TIMEOUT 120)

add_test(NAME ActiveRegionTourCaptureContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_active_region_tour.py")
add_test(NAME ActiveRegionTourEvidenceContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_tour.py"
        PacketTests)
add_test(NAME ActiveRegionTourBundleContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_tour.py"
        BundleTests)
set_tests_properties(ActiveRegionTourCaptureContract ActiveRegionTourEvidenceContract
    ActiveRegionTourBundleContract
    PROPERTIES LABELS "simulation;tools" TIMEOUT 30)

# Each independent capture case keeps the same deadline with Windows headroom.
add_test(NAME ActiveRegionCaptureContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_active_regions.py"
        ActiveRegionCaptureContract.test_capture_complete_and_environment_unchanged)
foreach(active_region_capture_case IN ITEMS
    incomplete_artifact_captures_never_publish_manifest
    changed_source_or_snapshot_libraries_refuse_publication
    commands_cover_enabled_record_replay_and_moving_flags
    destinations_and_existing_evidence_refused
    each_invocation_isolates_inherited_loader_environment
    failed_and_incomplete_captures_never_publish_manifest
    final_publication_failure_keeps_only_diagnostic_pending_file
    library_and_content_scans_share_entry_and_byte_bounds
    library_identity_binds_names_empty_sets_and_additions
    linux_interpreter_reads_are_bounded_and_fail_closed
    linux_interpreters_and_static_objects_in_both_elf_classes_and_byte_orders
    linux_loader_checks_both_executables_and_libraries_before_publication
    linux_loader_metadata_and_import_refusals
    linux_runpath_allows_only_literal_staged_directory
    linux_runpath_checks_both_elf_classes_endians_and_tag_orders
    linux_runpath_metadata_reads_are_bounded_and_fail_closed
    linux_runpath_refuses_external_paths_without_probing
    loader_platform_and_directory_refusals
    missing_and_mixed_tour_stages_refused
    optional_placement_defaults_and_escape_in_runtime_snapshot
    refuses_timeout_dirty_source_changed_identity_and_export_mismatch
    replaced_and_restored_sources_never_change_executed_snapshots
    snapshot_refuses_partial_unreadable_oversized_and_changed_inputs
    source_identities_refuse_oversized_content_before_capture
    staged_libraries_are_copied_and_bound_for_both_executables
    suite_is_registered_for_ctest_and_standalone_ci
    write_and_flush_failure_do_not_publish_manifest
)
    add_test(NAME ActiveRegionCaptureContract_${active_region_capture_case}
        COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_active_regions.py"
        ActiveRegionCaptureContract.test_${active_region_capture_case})
    set_tests_properties(ActiveRegionCaptureContract_${active_region_capture_case}
        PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
endforeach()
# Each loader matrix cell is independent; retain all three executable/library sites.
foreach(active_region_loader_source IN ITEMS binary dump_binary library)
    foreach(active_region_loader_case IN ITEMS
        linux_runpath_refusals_precede_invocations_and_publication
        linux_interpreter_refusals_precede_invocations_and_publication)
        add_test(NAME ActiveRegionCaptureContract_${active_region_loader_case}_${active_region_loader_source}
            COMMAND "${Python3_EXECUTABLE}" -I -B
            "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_active_regions.py"
            --loader-source ${active_region_loader_source}
            ActiveRegionCaptureContract.test_${active_region_loader_case})
        set_tests_properties(ActiveRegionCaptureContract_${active_region_loader_case}_${active_region_loader_source}
            PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
    endforeach()
endforeach()
add_test(NAME ActiveRegionEvidenceContract_artifact_read_checks_containment_once_through_the_owning_reader
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_artifact_read_checks_containment_once_through_the_owning_reader)
set_tests_properties(ActiveRegionEvidenceContract_artifact_read_checks_containment_once_through_the_owning_reader PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_valid_deterministic_output_and_convergent_availability)
set_tests_properties(ActiveRegionEvidenceContract PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_saved_member_and_receipt_must_match_edited_payload_at_every_stage
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_saved_member_and_receipt_must_match_edited_payload_at_every_stage)
set_tests_properties(ActiveRegionEvidenceContract_saved_member_and_receipt_must_match_edited_payload_at_every_stage PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_reconciled_header_tick_remains_valid
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_reconciled_header_tick_remains_valid)
set_tests_properties(ActiveRegionEvidenceContract_reconciled_header_tick_remains_valid PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_boolean_and_integer_metadata_cannot_be_replaced_by_equal_numbers
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_boolean_and_integer_metadata_cannot_be_replaced_by_equal_numbers)
set_tests_properties(ActiveRegionEvidenceContract_boolean_and_integer_metadata_cannot_be_replaced_by_equal_numbers PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_cross_worker_authority_and_schedule_mismatch
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_cross_worker_authority_and_schedule_mismatch)
set_tests_properties(ActiveRegionEvidenceContract_cross_worker_authority_and_schedule_mismatch PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_missing_trace_dump_receipt_logs_and_inventory
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_missing_trace_dump_receipt_logs_and_inventory)
set_tests_properties(ActiveRegionEvidenceContract_missing_trace_dump_receipt_logs_and_inventory PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_missing_moving_dump_and_ledger_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_missing_moving_dump_and_ledger_refused)
set_tests_properties(ActiveRegionEvidenceContract_missing_moving_dump_and_ledger_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_missing_save_receipts_and_moving_log_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_missing_save_receipts_and_moving_log_refused)
set_tests_properties(ActiveRegionEvidenceContract_missing_save_receipts_and_moving_log_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_trace_refuses_partial_reordered_duplicate_and_corrupt_samples
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_trace_refuses_partial_reordered_duplicate_and_corrupt_samples)
set_tests_properties(ActiveRegionEvidenceContract_trace_refuses_partial_reordered_duplicate_and_corrupt_samples PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_process_commands_and_worker_receipts_are_bound
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_process_commands_and_worker_receipts_are_bound)
set_tests_properties(ActiveRegionEvidenceContract_process_commands_and_worker_receipts_are_bound PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_missing_disabled_or_mixed_effective_flags_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_missing_disabled_or_mixed_effective_flags_refused)
set_tests_properties(ActiveRegionEvidenceContract_missing_disabled_or_mixed_effective_flags_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_disabled_systems_config_cannot_be_overridden_by_effective_flags
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_disabled_systems_config_cannot_be_overridden_by_effective_flags)
set_tests_properties(ActiveRegionEvidenceContract_disabled_systems_config_cannot_be_overridden_by_effective_flags PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_malformed_evidence_and_unsupported_metadata
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_malformed_evidence_and_unsupported_metadata)
set_tests_properties(ActiveRegionEvidenceContract_malformed_evidence_and_unsupported_metadata PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_configuration_and_identity_bounds
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_configuration_and_identity_bounds)
set_tests_properties(ActiveRegionEvidenceContract_configuration_and_identity_bounds PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_tampering_traversal_special_files_and_bounds_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_tampering_traversal_special_files_and_bounds_refused)
set_tests_properties(ActiveRegionEvidenceContract_tampering_traversal_special_files_and_bounds_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_authority_digest_shapes_match_shipping_artifacts
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_authority_digest_shapes_match_shipping_artifacts)
set_tests_properties(ActiveRegionEvidenceContract_authority_digest_shapes_match_shipping_artifacts PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_tour_stage_identity_receipts_and_dump_are_required
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_tour_stage_identity_receipts_and_dump_are_required)
set_tests_properties(ActiveRegionEvidenceContract_tour_stage_identity_receipts_and_dump_are_required PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_tour_payload_exporter_dump_and_ledger_are_required
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_tour_payload_exporter_dump_and_ledger_are_required)
set_tests_properties(ActiveRegionEvidenceContract_tour_payload_exporter_dump_and_ledger_are_required PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_save_receipt_failure_inputs
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_save_receipt_failure_inputs)
set_tests_properties(ActiveRegionEvidenceContract_save_receipt_failure_inputs PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_replay_and_moving_refuse_partial_success_claims
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_replay_and_moving_refuse_partial_success_claims)
set_tests_properties(ActiveRegionEvidenceContract_replay_and_moving_refuse_partial_success_claims PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_moving_refuses_partial_success_claims
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        ActiveRegionEvidenceContract.test_moving_refuses_partial_success_claims)
set_tests_properties(ActiveRegionEvidenceContract_moving_refuses_partial_success_claims PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_consecutive_noop_setups_never_rewrite_clean_evidence
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        EvidenceFixtureContract.test_consecutive_noop_setups_never_rewrite_clean_evidence)
set_tests_properties(ActiveRegionEvidenceContract_consecutive_noop_setups_never_rewrite_clean_evidence PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_setup_restores_only_changed_or_missing_files_and_resets_manifest
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        EvidenceFixtureContract.test_setup_restores_only_changed_or_missing_files_and_resets_manifest)
set_tests_properties(ActiveRegionEvidenceContract_setup_restores_only_changed_or_missing_files_and_resets_manifest PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionEvidenceContract_restore_refuses_unreadable_or_partial_evidence
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_regions.py"
        EvidenceFixtureContract.test_restore_refuses_unreadable_or_partial_evidence)
set_tests_properties(ActiveRegionEvidenceContract_restore_refuses_unreadable_or_partial_evidence PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionRecordEvidenceContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_records.py"
        ActiveRegionRecordEvidenceContract.test_edit_survives_other_chunk_and_water_changes_at_each_boundary)
set_tests_properties(ActiveRegionRecordEvidenceContract PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionRecordEvidenceContract_edit_proof_decodes_record_when_compression_and_water_change
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_records.py"
        ActiveRegionRecordEvidenceContract.test_edit_proof_decodes_record_when_compression_and_water_change)
set_tests_properties(ActiveRegionRecordEvidenceContract_edit_proof_decodes_record_when_compression_and_water_change PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionRecordEvidenceContract_region_and_lz4_framing_refusals_and_overlap
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_records.py"
        ActiveRegionRecordEvidenceContract.test_region_and_lz4_framing_refusals_and_overlap)
set_tests_properties(ActiveRegionRecordEvidenceContract_region_and_lz4_framing_refusals_and_overlap PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionRecordEvidenceContract_saved_member_range_receipt_and_artifact_failures_at_saved
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_records.py"
        ActiveRegionRecordEvidenceContract.test_saved_member_range_receipt_and_artifact_failures_at_saved)
set_tests_properties(ActiveRegionRecordEvidenceContract_saved_member_range_receipt_and_artifact_failures_at_saved PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionRecordEvidenceContract_saved_member_range_receipt_and_artifact_failures_at_revisited
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_records.py"
        ActiveRegionRecordEvidenceContract.test_saved_member_range_receipt_and_artifact_failures_at_revisited)
set_tests_properties(ActiveRegionRecordEvidenceContract_saved_member_range_receipt_and_artifact_failures_at_revisited PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionRecordEvidenceContract_saved_member_range_receipt_and_artifact_failures_at_reopened
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_records.py"
        ActiveRegionRecordEvidenceContract.test_saved_member_range_receipt_and_artifact_failures_at_reopened)
set_tests_properties(ActiveRegionRecordEvidenceContract_saved_member_range_receipt_and_artifact_failures_at_reopened PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME ActiveRegionRecordEvidenceContract_edited_payload_size_must_be_known_positive_and_bounded
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_check_active_region_records.py"
        ActiveRegionRecordEvidenceContract.test_edited_payload_size_must_be_known_positive_and_bounded)
set_tests_properties(ActiveRegionRecordEvidenceContract_edited_payload_size_must_be_known_positive_and_bounded PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
set_tests_properties(ActiveRegionCaptureContract PROPERTIES LABELS "simulation;tools" TIMEOUT 30)

# Keep every unittest method in one registration; the roster test pins this list.
add_test(NAME RegionalCadenceCaptureContract_anchor_matrix_identities_commands_and_bound
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_anchor_matrix_identities_commands_and_bound)
set_tests_properties(RegionalCadenceCaptureContract_anchor_matrix_identities_commands_and_bound PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_archive_paths_require_safe_labels_or_legacy_absolute_bindings
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_archive_paths_require_safe_labels_or_legacy_absolute_bindings)
set_tests_properties(RegionalCadenceCaptureContract_archive_paths_require_safe_labels_or_legacy_absolute_bindings PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_capture_and_comparison_publish_only_safe_paths
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_capture_and_comparison_publish_only_safe_paths)
set_tests_properties(RegionalCadenceCaptureContract_capture_and_comparison_publish_only_safe_paths PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_capture_bounds_logs_and_records_truncation_on_all_outcomes
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_capture_bounds_logs_and_records_truncation_on_all_outcomes)
set_tests_properties(RegionalCadenceCaptureContract_capture_bounds_logs_and_records_truncation_on_all_outcomes PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_cell_timeout_is_bounded_and_reaches_every_cell
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_cell_timeout_is_bounded_and_reaches_every_cell)
set_tests_properties(RegionalCadenceCaptureContract_cell_timeout_is_bounded_and_reaches_every_cell PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_cli_anchor_list_default_and_refusals
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_cli_anchor_list_default_and_refusals)
set_tests_properties(RegionalCadenceCaptureContract_cli_anchor_list_default_and_refusals PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_cli_capture_and_compare_success
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_cli_capture_and_compare_success)
set_tests_properties(RegionalCadenceCaptureContract_cli_capture_and_compare_success PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_cli_refusal_writes_no_json
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_cli_refusal_writes_no_json)
set_tests_properties(RegionalCadenceCaptureContract_cli_refusal_writes_no_json PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_combined_and_separate_wind_weather_coverage
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_combined_and_separate_wind_weather_coverage)
set_tests_properties(RegionalCadenceCaptureContract_combined_and_separate_wind_weather_coverage PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_compare_refuses_count_and_legacy_identity_mismatch
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_compare_refuses_count_and_legacy_identity_mismatch)
set_tests_properties(RegionalCadenceCaptureContract_compare_refuses_count_and_legacy_identity_mismatch PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_compare_requires_same_workload_content_and_gates
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_compare_requires_same_workload_content_and_gates)
set_tests_properties(RegionalCadenceCaptureContract_compare_requires_same_workload_content_and_gates PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_compare_retains_different_revisions_and_executables
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_compare_retains_different_revisions_and_executables)
set_tests_properties(RegionalCadenceCaptureContract_compare_retains_different_revisions_and_executables PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_complete_traces_gates_durations_and_unknown_metadata
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_complete_traces_gates_durations_and_unknown_metadata)
set_tests_properties(RegionalCadenceCaptureContract_complete_traces_gates_durations_and_unknown_metadata PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_count_cell_metadata_is_revalidated
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_count_cell_metadata_is_revalidated)
set_tests_properties(RegionalCadenceCaptureContract_count_cell_metadata_is_revalidated PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_each_count_requires_all_services_and_frozen_control
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_each_count_requires_all_services_and_frozen_control)
set_tests_properties(RegionalCadenceCaptureContract_each_count_requires_all_services_and_frozen_control PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_every_required_diagnostic_counter_is_checked
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_every_required_diagnostic_counter_is_checked)
set_tests_properties(RegionalCadenceCaptureContract_every_required_diagnostic_counter_is_checked PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_failed_manifest_write_or_rename_never_publishes_capture
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_failed_manifest_write_or_rename_never_publishes_capture)
set_tests_properties(RegionalCadenceCaptureContract_failed_manifest_write_or_rename_never_publishes_capture PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_invalid_anchor_matrices_refuse_before_writes
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_invalid_anchor_matrices_refuse_before_writes)
set_tests_properties(RegionalCadenceCaptureContract_invalid_anchor_matrices_refuse_before_writes PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_invalid_matrices_refuse_before_evidence_or_launch
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_invalid_matrices_refuse_before_evidence_or_launch)
set_tests_properties(RegionalCadenceCaptureContract_invalid_matrices_refuse_before_evidence_or_launch PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_legacy_comparison_redacts_bindings_commands_and_unknown_metadata
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_legacy_comparison_redacts_bindings_commands_and_unknown_metadata)
set_tests_properties(RegionalCadenceCaptureContract_legacy_comparison_redacts_bindings_commands_and_unknown_metadata PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_log_io_failures_refuse_publication_and_record_incomplete_log
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_log_io_failures_refuse_publication_and_record_incomplete_log)
set_tests_properties(RegionalCadenceCaptureContract_log_io_failures_refuse_publication_and_record_incomplete_log PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_log_setup_failure_records_unknown_status_without_launch
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_log_setup_failure_records_unknown_status_without_launch)
set_tests_properties(RegionalCadenceCaptureContract_log_setup_failure_records_unknown_status_without_launch PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_log_status_write_failure_refuses_publication
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_log_status_write_failure_refuses_publication)
set_tests_properties(RegionalCadenceCaptureContract_log_status_write_failure_refuses_publication PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_new_captures_need_two_repetitions_but_single_run_evidence_loads_unchecked
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_new_captures_need_two_repetitions_but_single_run_evidence_loads_unchecked)
set_tests_properties(RegionalCadenceCaptureContract_new_captures_need_two_repetitions_but_single_run_evidence_loads_unchecked PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_only_current_schema_accepts_single_run_workloads
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_only_current_schema_accepts_single_run_workloads)
set_tests_properties(RegionalCadenceCaptureContract_only_current_schema_accepts_single_run_workloads PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_packet_matrix_commands_and_digests_are_revalidated
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_packet_matrix_commands_and_digests_are_revalidated)
set_tests_properties(RegionalCadenceCaptureContract_packet_matrix_commands_and_digests_are_revalidated PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_parser_size_duplicate_keys_and_special_files
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_parser_size_duplicate_keys_and_special_files)
set_tests_properties(RegionalCadenceCaptureContract_parser_size_duplicate_keys_and_special_files PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_prelaunch_invalid_executable_content_and_source
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_prelaunch_invalid_executable_content_and_source)
set_tests_properties(RegionalCadenceCaptureContract_prelaunch_invalid_executable_content_and_source PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_process_failure_timeout_missing_partial_and_unreadable_packets
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_process_failure_timeout_missing_partial_and_unreadable_packets)
set_tests_properties(RegionalCadenceCaptureContract_process_failure_timeout_missing_partial_and_unreadable_packets PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_real_python_stdout_and_stderr_use_bounded_pipe
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_real_python_stdout_and_stderr_use_bounded_pipe)
set_tests_properties(RegionalCadenceCaptureContract_real_python_stdout_and_stderr_use_bounded_pipe PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_rechecks_source_binary_and_content_before_publication
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_rechecks_source_binary_and_content_before_publication)
set_tests_properties(RegionalCadenceCaptureContract_rechecks_source_binary_and_content_before_publication PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_refuses_divergent_deterministic_traces_even_with_passing_flags
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_refuses_divergent_deterministic_traces_even_with_passing_flags)
set_tests_properties(RegionalCadenceCaptureContract_refuses_divergent_deterministic_traces_even_with_passing_flags PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_refuses_exceeded_cell_caps
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_refuses_exceeded_cell_caps)
set_tests_properties(RegionalCadenceCaptureContract_refuses_exceeded_cell_caps PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_refuses_existing_evidence_and_root_overlap
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_refuses_existing_evidence_and_root_overlap)
set_tests_properties(RegionalCadenceCaptureContract_refuses_existing_evidence_and_root_overlap PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_refuses_frozen_advancement_missing_and_incomplete_observations
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_refuses_frozen_advancement_missing_and_incomplete_observations)
set_tests_properties(RegionalCadenceCaptureContract_refuses_frozen_advancement_missing_and_incomplete_observations PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_refuses_mismatched_workload_identity
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_refuses_mismatched_workload_identity)
set_tests_properties(RegionalCadenceCaptureContract_refuses_mismatched_workload_identity PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_refuses_vacuous_remote_work
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_refuses_vacuous_remote_work)
set_tests_properties(RegionalCadenceCaptureContract_refuses_vacuous_remote_work PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_registration_and_isolated_entrypoint)
set_tests_properties(RegionalCadenceCaptureContract PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_replay_comparison_ignores_durations
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_replay_comparison_ignores_durations)
set_tests_properties(RegionalCadenceCaptureContract_replay_comparison_ignores_durations PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_single_run_capture_never_compares_against_a_checked_one
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_single_run_capture_never_compares_against_a_checked_one)
set_tests_properties(RegionalCadenceCaptureContract_single_run_capture_never_compares_against_a_checked_one PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_stub_capture_smoke
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_stub_capture_smoke)
set_tests_properties(RegionalCadenceCaptureContract_stub_capture_smoke PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_total_artifact_bound_refuses_capture_and_load
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_total_artifact_bound_refuses_capture_and_load)
set_tests_properties(RegionalCadenceCaptureContract_total_artifact_bound_refuses_capture_and_load PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
add_test(NAME RegionalCadenceCaptureContract_windows_command_paths_are_single_arguments
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_regional_cadence.py"
        RegionalCadenceCaptureContract.test_windows_command_paths_are_single_arguments)
set_tests_properties(RegionalCadenceCaptureContract_windows_command_paths_are_single_arguments PROPERTIES LABELS "simulation;tools" TIMEOUT 30)

add_test(NAME SimBudgetCaptureContract_invalid_selected_preset_refuses_before_launch_or_evidence
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_invalid_selected_preset_refuses_before_launch_or_evidence)
set_tests_properties(SimBudgetCaptureContract_invalid_selected_preset_refuses_before_launch_or_evidence PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_capture_refuses_external_preset_references_before_launch
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_capture_refuses_external_preset_references_before_launch)
set_tests_properties(SimBudgetCaptureContract_capture_refuses_external_preset_references_before_launch PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_artifact_reports_every_shipping_gate_and_all_on_passes)
set_tests_properties(SimBudgetCaptureContract PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_gate_outside_original_subset_is_required
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_gate_outside_original_subset_is_required)
set_tests_properties(SimBudgetCaptureContract_gate_outside_original_subset_is_required PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_new_shipping_gate_is_automatically_required
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_new_shipping_gate_is_automatically_required)
set_tests_properties(SimBudgetCaptureContract_new_shipping_gate_is_automatically_required PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_shipping_activation_is_required
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_shipping_activation_is_required)
set_tests_properties(SimBudgetCaptureContract_shipping_activation_is_required PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_unknown_object_keys_are_ignored
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_unknown_object_keys_are_ignored)
set_tests_properties(SimBudgetCaptureContract_unknown_object_keys_are_ignored PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_absent_corrupt_future_and_mismatched_replay_are_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_absent_corrupt_future_and_mismatched_replay_are_refused)
set_tests_properties(SimBudgetCaptureContract_absent_corrupt_future_and_mismatched_replay_are_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_invalid_world_hash_types_and_formats_are_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_invalid_world_hash_types_and_formats_are_refused)
set_tests_properties(SimBudgetCaptureContract_invalid_world_hash_types_and_formats_are_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_missing_reordered_unknown_and_duplicate_stages_are_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_missing_reordered_unknown_and_duplicate_stages_are_refused)
set_tests_properties(SimBudgetCaptureContract_missing_reordered_unknown_and_duplicate_stages_are_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_invalid_counts_coverage_and_timers_are_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_invalid_counts_coverage_and_timers_are_refused)
set_tests_properties(SimBudgetCaptureContract_invalid_counts_coverage_and_timers_are_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_empty_population_is_refused
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_empty_population_is_refused)
set_tests_properties(SimBudgetCaptureContract_empty_population_is_refused PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_capture_command_pins_presets_population_audio_and_switch
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_capture_command_pins_presets_population_audio_and_switch)
set_tests_properties(SimBudgetCaptureContract_capture_command_pins_presets_population_audio_and_switch PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_capture_uses_shipping_checkout_root_and_headless_fixture_hash
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_capture_uses_shipping_checkout_root_and_headless_fixture_hash)
set_tests_properties(SimBudgetCaptureContract_capture_uses_shipping_checkout_root_and_headless_fixture_hash PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_shipping_capture_accepts_contained_dangling_optional_placement
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_shipping_capture_accepts_contained_dangling_optional_placement)
set_tests_properties(SimBudgetCaptureContract_shipping_capture_accepts_contained_dangling_optional_placement PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_optional_placement_prepare_capture_and_hash_identities_agree
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_optional_placement_prepare_capture_and_hash_identities_agree)
set_tests_properties(SimBudgetCaptureContract_optional_placement_prepare_capture_and_hash_identities_agree PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_capture_refuses_fixture_changes_during_runs
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_capture_refuses_fixture_changes_during_runs)
set_tests_properties(SimBudgetCaptureContract_capture_refuses_fixture_changes_during_runs PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME SimBudgetCaptureContract_ci_shipping_capture_pins_workload_and_requires_complete_budgets
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetCaptureTests.test_ci_shipping_capture_pins_workload_and_requires_complete_budgets)
set_tests_properties(SimBudgetCaptureContract_ci_shipping_capture_pins_workload_and_requires_complete_budgets PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME RegionalAdmissionReportContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_regional_admission_report.py")
set_tests_properties(RegionalAdmissionReportContract PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME FieldPageEvidenceContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_field_page_evidence.py")
set_tests_properties(FieldPageEvidenceContract PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME RegionPanelEvidenceContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_region_panel_evidence.py")
set_tests_properties(RegionPanelEvidenceContract PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME ActiveRegionScaleReportContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_active_region_scale.py")
set_tests_properties(ActiveRegionScaleReportContract PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
if(TARGET luminumbra_active_regions_bench)
    add_test(NAME ActiveRegionScaleProducerContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_active_region_scale.py"
            --binary "$<TARGET_FILE:luminumbra_active_regions_bench>" --records 1)
    add_test(NAME ActiveRegionScaleProducerContract_records_8
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_active_region_scale.py"
            --binary "$<TARGET_FILE:luminumbra_active_regions_bench>" --records 8)
    set_tests_properties(ActiveRegionScaleProducerContract_records_8 PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
    set_tests_properties(ActiveRegionScaleProducerContract PROPERTIES LABELS "simulation;tools" TIMEOUT 30)
    if(WIN32)
        set_tests_properties(ActiveRegionScaleProducerContract ActiveRegionScaleProducerContract_records_8
            PROPERTIES PROCESSORS 4)
    endif()
endif()
add_test(NAME DeferredStackEvidenceContract_selected_directory_aliases_preserve_artifact_checks
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_selected_directory_aliases_preserve_artifact_checks)
set_tests_properties(DeferredStackEvidenceContract_selected_directory_aliases_preserve_artifact_checks PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_capture_bounds_logs_and_records_truncation_on_all_outcomes)
set_tests_properties(DeferredStackEvidenceContract PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_bounded_log_pipe_handles_real_python_output_and_empty_output
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_bounded_log_pipe_handles_real_python_output_and_empty_output)
set_tests_properties(DeferredStackEvidenceContract_bounded_log_pipe_handles_real_python_output_and_empty_output PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_truncated_multibyte_logs_are_hashed_without_phase_parsing
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_truncated_multibyte_logs_are_hashed_without_phase_parsing)
set_tests_properties(DeferredStackEvidenceContract_truncated_multibyte_logs_are_hashed_without_phase_parsing PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_truncated_logs_still_validate_files_and_byte_caps
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_truncated_logs_still_validate_files_and_byte_caps)
set_tests_properties(DeferredStackEvidenceContract_truncated_logs_still_validate_files_and_byte_caps PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_log_drain_handles_open_writers_and_reports_io_failures
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_log_drain_handles_open_writers_and_reports_io_failures)
set_tests_properties(DeferredStackEvidenceContract_log_drain_handles_open_writers_and_reports_io_failures PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_windows_log_pipe_peeks_before_reading_and_handles_closure
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_windows_log_pipe_peeks_before_reading_and_handles_closure)
set_tests_properties(DeferredStackEvidenceContract_windows_log_pipe_peeks_before_reading_and_handles_closure PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_completed_readiness_requires_a_later_phase_breadcrumb
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_completed_readiness_requires_a_later_phase_breadcrumb)
set_tests_properties(DeferredStackEvidenceContract_completed_readiness_requires_a_later_phase_breadcrumb PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_process_map_matches_the_render_regressions
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_process_map_matches_the_render_regressions)
set_tests_properties(DeferredStackEvidenceContract_process_map_matches_the_render_regressions PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_fixed_deadlines_and_failure_receipts
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_fixed_deadlines_and_failure_receipts)
set_tests_properties(DeferredStackEvidenceContract_fixed_deadlines_and_failure_receipts PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_rejects_mixed_binary_or_source_identity
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_rejects_mixed_binary_or_source_identity)
set_tests_properties(DeferredStackEvidenceContract_rejects_mixed_binary_or_source_identity PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_synthetic_profile_report_is_deterministic
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_synthetic_profile_report_is_deterministic)
set_tests_properties(DeferredStackEvidenceContract_synthetic_profile_report_is_deterministic PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_profile_refusals_and_missing_inputs
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_profile_refusals_and_missing_inputs)
set_tests_properties(DeferredStackEvidenceContract_profile_refusals_and_missing_inputs PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_phase_and_missing_log_classification
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_phase_and_missing_log_classification)
set_tests_properties(DeferredStackEvidenceContract_phase_and_missing_log_classification PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_empty_wrong_parity_and_incomplete_capture_refuse
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_empty_wrong_parity_and_incomplete_capture_refuse)
set_tests_properties(DeferredStackEvidenceContract_empty_wrong_parity_and_incomplete_capture_refuse PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_populated_path_preserves_measurements_and_identity
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_populated_path_preserves_measurements_and_identity)
set_tests_properties(DeferredStackEvidenceContract_populated_path_preserves_measurements_and_identity PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_identity_change_retains_incomplete_bundle_and_cli_refuses
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_identity_change_retains_incomplete_bundle_and_cli_refuses)
set_tests_properties(DeferredStackEvidenceContract_identity_change_retains_incomplete_bundle_and_cli_refuses PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_source_requires_clean_sha_and_safe_artifacts
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_source_requires_clean_sha_and_safe_artifacts)
set_tests_properties(DeferredStackEvidenceContract_source_requires_clean_sha_and_safe_artifacts PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_missing_receipts_deadline_expiry_and_failure_verdicts
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_missing_receipts_deadline_expiry_and_failure_verdicts)
set_tests_properties(DeferredStackEvidenceContract_missing_receipts_deadline_expiry_and_failure_verdicts PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_source_output_and_byte_bounds_refuse_before_execution
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        DeferredStackEvidenceTests.test_source_output_and_byte_bounds_refuse_before_execution)
set_tests_properties(DeferredStackEvidenceContract_source_output_and_byte_bounds_refuse_before_execution PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_timeout_incomplete_retention_suppresses_prefix_phase
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        RenderRunnerLogTests.test_timeout_incomplete_retention_suppresses_prefix_phase)
set_tests_properties(DeferredStackEvidenceContract_timeout_incomplete_retention_suppresses_prefix_phase PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_retention_failures_mark_logs_incomplete
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        RenderRunnerLogTests.test_retention_failures_mark_logs_incomplete)
set_tests_properties(DeferredStackEvidenceContract_retention_failures_mark_logs_incomplete PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_close_failure_never_replaces_the_process_exception
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        RenderRunnerLogTests.test_close_failure_never_replaces_the_process_exception)
set_tests_properties(DeferredStackEvidenceContract_close_failure_never_replaces_the_process_exception PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME DeferredStackEvidenceContract_unexpected_drainer_failures_reach_the_receipt
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_deferred_stack.py"
        RenderRunnerLogTests.test_unexpected_drainer_failures_reach_the_receipt)
set_tests_properties(DeferredStackEvidenceContract_unexpected_drainer_failures_reach_the_receipt PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME SimBudgetNeutralityContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_neutrality_changes_only_telemetry_and_output_arguments)
set_tests_properties(SimBudgetNeutralityContract PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_neutrality_rejects_hash_or_gate_mismatch
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_neutrality_rejects_hash_or_gate_mismatch)
set_tests_properties(SimBudgetNeutralityContract_neutrality_rejects_hash_or_gate_mismatch PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_neutrality_rejects_disabled_artifact_with_telemetry
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_neutrality_rejects_disabled_artifact_with_telemetry)
set_tests_properties(SimBudgetNeutralityContract_neutrality_rejects_disabled_artifact_with_telemetry PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_failed_neutrality_does_not_publish_success_manifest
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_failed_neutrality_does_not_publish_success_manifest)
set_tests_properties(SimBudgetNeutralityContract_failed_neutrality_does_not_publish_success_manifest PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_neutrality_rejects_invalid_smoke_identity
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_neutrality_rejects_invalid_smoke_identity)
set_tests_properties(SimBudgetNeutralityContract_neutrality_rejects_invalid_smoke_identity PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_neutrality_rejects_invalid_run_matrix
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_neutrality_rejects_invalid_run_matrix)
set_tests_properties(SimBudgetNeutralityContract_neutrality_rejects_invalid_run_matrix PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_invalid_neutrality_does_not_publish_success_manifest
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_invalid_neutrality_does_not_publish_success_manifest)
set_tests_properties(SimBudgetNeutralityContract_invalid_neutrality_does_not_publish_success_manifest PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_server_crash_reports_stay_out_of_checkout_and_evidence
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_server_crash_reports_stay_out_of_checkout_and_evidence)
set_tests_properties(SimBudgetNeutralityContract_server_crash_reports_stay_out_of_checkout_and_evidence PROPERTIES LABELS "simulation;tools" TIMEOUT 5)

add_test(NAME SimBudgetNeutralityContract_all_capture_identities_include_untracked_sources_with_two_git_processes
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_all_capture_identities_include_untracked_sources_with_two_git_processes)
set_tests_properties(SimBudgetNeutralityContract_all_capture_identities_include_untracked_sources_with_two_git_processes PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_binary_change_or_unreadable_binary_refuses_publication
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_binary_change_or_unreadable_binary_refuses_publication)
set_tests_properties(SimBudgetNeutralityContract_binary_change_or_unreadable_binary_refuses_publication PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetNeutralityContract_source_state_handles_nul_paths_outputs_and_git_failure
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_capture_sim_budget.py"
        SimBudgetNeutralityTests.test_source_state_handles_nul_paths_outputs_and_git_failure)
set_tests_properties(SimBudgetNeutralityContract_source_state_handles_nul_paths_outputs_and_git_failure PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
# Keep every unittest method in one registration; the roster test pins this list.
add_test(NAME SimBudgetReportContract_report_bounds_manifest_and_both_artifact_paths
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_bounds_manifest_and_both_artifact_paths)
set_tests_properties(SimBudgetReportContract_report_bounds_manifest_and_both_artifact_paths PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_bounds_ticks_before_validating_any_artifact
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_bounds_ticks_before_validating_any_artifact)
set_tests_properties(SimBudgetReportContract_report_bounds_ticks_before_validating_any_artifact PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_covers_three_presets_and_every_stage)
set_tests_properties(SimBudgetReportContract PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_preserves_all_duration_percentiles
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_preserves_all_duration_percentiles)
set_tests_properties(SimBudgetReportContract_report_preserves_all_duration_percentiles PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_incompatible_workload_identity
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_incompatible_workload_identity)
set_tests_properties(SimBudgetReportContract_report_refuses_incompatible_workload_identity PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_accepts_ticks_at_admission_cap
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_accepts_ticks_at_admission_cap)
set_tests_properties(SimBudgetReportContract_report_accepts_ticks_at_admission_cap PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_oversized_ticks_before_artifact_reads
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_oversized_ticks_before_artifact_reads)
set_tests_properties(SimBudgetReportContract_report_refuses_oversized_ticks_before_artifact_reads PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_duration_changes_do_not_change_integer_proposal
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_duration_changes_do_not_change_integer_proposal)
set_tests_properties(SimBudgetReportContract_duration_changes_do_not_change_integer_proposal PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_unrepresentable_or_zero_duration_ratios_are_null
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_unrepresentable_or_zero_duration_ratios_are_null)
set_tests_properties(SimBudgetReportContract_unrepresentable_or_zero_duration_ratios_are_null PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_missing_neutrality_evidence
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_missing_neutrality_evidence)
set_tests_properties(SimBudgetReportContract_report_refuses_missing_neutrality_evidence PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_corrupt_or_escaping_artifacts
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_corrupt_or_escaping_artifacts)
set_tests_properties(SimBudgetReportContract_report_refuses_corrupt_or_escaping_artifacts PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_incomplete_presets_and_workloads
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_incomplete_presets_and_workloads)
set_tests_properties(SimBudgetReportContract_report_refuses_incomplete_presets_and_workloads PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_incomplete_run_matrix
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_incomplete_run_matrix)
set_tests_properties(SimBudgetReportContract_report_refuses_incomplete_run_matrix PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_invalid_process_commands
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_invalid_process_commands)
set_tests_properties(SimBudgetReportContract_report_refuses_invalid_process_commands PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_missing_workload_flags_and_mixed_roots
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_missing_workload_flags_and_mixed_roots)
set_tests_properties(SimBudgetReportContract_report_refuses_missing_workload_flags_and_mixed_roots PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_refuses_invalid_trace_duration_and_cross_revision_gates
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_refuses_invalid_trace_duration_and_cross_revision_gates)
set_tests_properties(SimBudgetReportContract_report_refuses_invalid_trace_duration_and_cross_revision_gates PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_cli_supports_isolation_and_output_failure
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_cli_supports_isolation_and_output_failure)
set_tests_properties(SimBudgetReportContract_report_cli_supports_isolation_and_output_failure PROPERTIES LABELS "simulation;tools" TIMEOUT 5)
add_test(NAME SimBudgetReportContract_report_keeps_cross_platform_command_paths_and_ignores_additive_metadata
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_report_sim_budget.py"
        SimBudgetReportTests.test_report_keeps_cross_platform_command_paths_and_ignores_additive_metadata)
set_tests_properties(SimBudgetReportContract_report_keeps_cross_platform_command_paths_and_ignores_additive_metadata PROPERTIES LABELS "simulation;tools" TIMEOUT 5)

add_test(NAME SimBudgetGateContract
    COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_sim_budget_gate.py")
set_tests_properties(SimBudgetGateContract PROPERTIES LABELS "simulation;tools" TIMEOUT 60)
add_test(NAME RecoveryDurabilityEvidenceContract
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/persistence/test_recovery_durability_evidence.py")
set_tests_properties(RecoveryDurabilityEvidenceContract PROPERTIES LABELS "persistence;tools" TIMEOUT 30)

add_test(NAME PowerlossModelContract
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/persistence/test_powerloss_model.py")
set_tests_properties(PowerlossModelContract PROPERTIES LABELS "persistence;tools" TIMEOUT 60)

add_test(NAME RecoveryCellValidatorContract
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/persistence/test_recovery_cell_validator.py")
set_tests_properties(RecoveryCellValidatorContract PROPERTIES LABELS "persistence;tools" TIMEOUT 60)

add_test(NAME RecoveryQualificationRunnerContract
    COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/persistence/test_recovery_qualification_runner.py")
set_tests_properties(RecoveryQualificationRunnerContract PROPERTIES LABELS "persistence;tools" TIMEOUT 60)

# The worker requires an isolated cell and its LD_PRELOAD observer. Register
# through the runner so an unconfigured gtest cannot report a vacuous pass.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT LUMINUMBRA_ENABLE_ASAN)
    add_executable(recovery_qualification_worker persistence/recovery_qualification_worker.cpp)
    target_link_libraries(recovery_qualification_worker PRIVATE gtest_main luminumbra_common ${CMAKE_DL_LIBS})
    luminumbra_configure_first_party_target(recovery_qualification_worker)
    add_test(NAME RecoveryQualificationWorker.Run
        COMMAND "${Python3_EXECUTABLE}" -I -B
            "${CMAKE_SOURCE_DIR}/test/persistence/test_recovery_qualification_worker.py"
            "$<TARGET_FILE:recovery_qualification_worker>")
    set_tests_properties(RecoveryQualificationWorker.Run PROPERTIES LABELS "persistence" TIMEOUT 60)
endif()

# Lab guest for native recovery qualification. It performs one fixture phase per run and can
# hold at its cut for an external interruption, so it is built only on request and is never
# registered with CTest. The safe fixture tests live in frontier_gates_test.
if(LUMINUMBRA_RECOVERY_LAB)
    add_executable(native_recovery_guest
        persistence/native_recovery_guest.cpp
        persistence/native_recovery_fixture.cpp)
    target_link_libraries(native_recovery_guest PRIVATE luminumbra_common)
    luminumbra_configure_first_party_target(native_recovery_guest)
endif()

# Native recovery controller: the host side of the bounded file exchange with the
# owner-provided lab controller. Lab builds only, under the recovery worker guard, and never
# discovered automatically: each cell CTest selects exactly one gtest. A cell runs only against
# the explicit external binding in LUMINUMBRA_RECOVERY_LAB_BINDING and otherwise fails closed
# as blocked, so lab execution stays outside general CI. The self-test runs the synthetic
# exchange, which is strictly diagnostic.
#
# Each cell runs as four host phases (cut, interruption, inspection, then the verdict under the
# cell's own name), one CTest each, ordered by DEPENDS and each under its own TIMEOUT, so no
# single timeout covers a whole reset and reboot. A phase that fails leaves a blocked verdict;
# the phases after it still run and refuse the cell as blocked, never skipped.
if(_lum_recovery_lab_controller)
    add_executable(native_recovery_controller_test
        persistence/native_recovery_controller_test.cpp
        persistence/native_recovery_fixture.cpp)
    target_link_libraries(native_recovery_controller_test PRIVATE gtest_main luminumbra_common)
    luminumbra_configure_first_party_target(native_recovery_controller_test)
    add_test(NAME RecoveryQualification.matching_restore.process_termination
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_matching_restore.process_termination)
    add_test(NAME RecoveryQualification.matching_restore.abrupt_vm_reset
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_matching_restore.abrupt_vm_reset)
    add_test(NAME RecoveryQualification.absent_create.injected_fault
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_absent_create.injected_fault)
    add_test(NAME RecoveryQualification.absent_create.process_termination
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_absent_create.process_termination)
    add_test(NAME RecoveryQualification.absent_create.abrupt_vm_reset
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_absent_create.abrupt_vm_reset)
    add_test(NAME RecoveryQualification.abort_previous_commit.injected_fault
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_abort_previous_commit.injected_fault)
    add_test(NAME RecoveryQualification.abort_previous_commit.process_termination
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_abort_previous_commit.process_termination)
    add_test(NAME RecoveryQualification.abort_previous_commit.abrupt_vm_reset
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_abort_previous_commit.abrupt_vm_reset)
    add_test(NAME RecoveryQualification.abort_initial_creation.injected_fault
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_abort_initial_creation.injected_fault)
    add_test(NAME RecoveryQualification.abort_initial_creation.process_termination
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_abort_initial_creation.process_termination)
    add_test(NAME RecoveryQualification.abort_initial_creation.abrupt_vm_reset
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_abort_initial_creation.abrupt_vm_reset)
    add_test(NAME RecoveryQualification.cleanup_committed_journal.injected_fault
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_cleanup_committed_journal.injected_fault)
    add_test(NAME RecoveryQualification.cleanup_committed_journal.process_termination
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_cleanup_committed_journal.process_termination)
    add_test(NAME RecoveryQualification.cleanup_committed_journal.abrupt_vm_reset
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_cleanup_committed_journal.abrupt_vm_reset)
    add_test(NAME RecoveryQualification.cleanup_directory_retirement.injected_fault
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_cleanup_directory_retirement.injected_fault)
    add_test(NAME RecoveryQualification.cleanup_directory_retirement.process_termination
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_cleanup_directory_retirement.process_termination)
    add_test(NAME RecoveryQualification.cleanup_directory_retirement.abrupt_vm_reset
        COMMAND native_recovery_controller_test
            --gtest_filter=RecoveryQualification_cleanup_directory_retirement.abrupt_vm_reset)
    add_test(NAME NativeRecoveryController.SelfTest
        COMMAND native_recovery_controller_test --gtest_filter=NativeRecoveryController.*)
    set(_lum_recovery_lab_tests NativeRecoveryController.SelfTest)
    foreach(_lum_case IN ITEMS matching_restore absent_create abort_previous_commit
            abort_initial_creation cleanup_committed_journal cleanup_directory_retirement)
        foreach(_lum_mechanism IN ITEMS injected_fault process_termination abrupt_vm_reset)
            list(APPEND _lum_recovery_lab_tests
                RecoveryQualification.${_lum_case}.${_lum_mechanism})
        endforeach()
    endforeach()
    foreach(_lum_case IN ITEMS matching_restore absent_create abort_previous_commit
            abort_initial_creation cleanup_committed_journal cleanup_directory_retirement)
        foreach(_lum_mechanism IN ITEMS injected_fault process_termination abrupt_vm_reset)
            set(_lum_cell RecoveryQualification.${_lum_case}.${_lum_mechanism})
            set(_lum_previous_phase "")
            foreach(_lum_phase IN ITEMS cut interruption inspection)
                add_test(NAME ${_lum_cell}.${_lum_phase}
                    COMMAND native_recovery_controller_test
                        --gtest_filter=RecoveryQualification_${_lum_case}.${_lum_mechanism}_${_lum_phase})
                if(_lum_previous_phase)
                    set_tests_properties(${_lum_cell}.${_lum_phase} PROPERTIES
                        DEPENDS ${_lum_previous_phase})
                endif()
                set(_lum_previous_phase ${_lum_cell}.${_lum_phase})
                list(APPEND _lum_recovery_lab_tests ${_lum_cell}.${_lum_phase})
            endforeach()
            set_tests_properties(${_lum_cell} PROPERTIES DEPENDS ${_lum_previous_phase})
        endforeach()
    endforeach()
    set_tests_properties(${_lum_recovery_lab_tests} PROPERTIES
        LABELS "persistence;recovery_lab" TIMEOUT 60 RESOURCE_LOCK luminumbra_recovery_lab)
endif()


# GPU tracer micro-profile. Manual/GPU — needs a real GL context and a
# hardware GPU (skips gracefully headless; writes the artifact but skips the perf
# assertion on a software renderer). Run it deliberately:
#   ctest -L manual -R ShieldRtTracerProfileGpu --output-on-failure
add_test(NAME ShieldRtTracerProfileGpu COMMAND shieldrt_tracer_profile_gpu)
set_tests_properties(ShieldRtTracerProfileGpu PROPERTIES
    LABELS "manual;perf;gpu"
    TIMEOUT 600
    RESOURCE_LOCK luminumbra_gl_context)

# far-field ground-truth parity gate (manual;perf;gpu):
#   ctest -L manual -R ShieldRtFarFieldParityGpu --output-on-failure
add_test(NAME ShieldRtFarFieldParityGpu COMMAND shieldrt_far_field_parity_gpu)
set_tests_properties(ShieldRtFarFieldParityGpu PROPERTIES
    LABELS "manual;perf;gpu"
    TIMEOUT 600
    RESOURCE_LOCK luminumbra_gl_context)

# far-field G-buffer raymarch (manual;perf;gpu):
#   ctest -L manual -R ShieldRtFarFieldGbufferGpu --output-on-failure
add_test(NAME ShieldRtFarFieldGbufferGpu COMMAND shieldrt_far_field_gbuffer_gpu)
set_tests_properties(ShieldRtFarFieldGbufferGpu PROPERTIES
    LABELS "manual;perf;gpu"
    TIMEOUT 600
    RESOURCE_LOCK luminumbra_gl_context)

# GPU max-mip reduction parity (manual;perf;gpu):
#   ctest -L manual -R ShieldRtFarFieldMaxMipGpu --output-on-failure
add_test(NAME ShieldRtFarFieldMaxMipGpu COMMAND shieldrt_far_field_maxmip_gpu)
set_tests_properties(ShieldRtFarFieldMaxMipGpu PROPERTIES
    LABELS "manual;perf;gpu"
    TIMEOUT 600
    RESOURCE_LOCK luminumbra_gl_context)

#  per-flag fixtures for the WorldVisualSweep objective
# critique (tools/visual_critique.py). Pins every objective defect flag so a
# threshold edit that stops catching a defect fails CI. Needs numpy (the fixtures
# build synthetic arrays). Multiple python installs may exist on a machine and
# only some carry numpy, so probe candidates for `import numpy` and register the
# test with the first that has it (the same strategy the validator gate uses to
# pick $VISUAL_SWEEP_PYTHON). If none has numpy, warn and skip registration.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
    add_test(NAME FrozenTerrainPresetsContract
        COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/test_frozen_terrain_presets.py)
endif()
# File-only PowerShell checks are optional on hosts without PowerShell. The Lua
# source mode only inspects source files; neither check runs the engine or graphics APIs.
if(WIN32)
    find_program(CAPTURE_VALIDATION_POWERSHELL NAMES pwsh powershell powershell.exe)
else()
    # Do not discover WSL's powershell.exe: it cannot consume Linux CTest paths.
    find_program(CAPTURE_VALIDATION_POWERSHELL NAMES pwsh powershell)
endif()
if(CAPTURE_VALIDATION_POWERSHELL)
    if(Python3_FOUND)
        add_test(NAME AcceptancePreflightContract
            COMMAND "${Python3_EXECUTABLE}" ${CMAKE_SOURCE_DIR}/tools/gates/test_acceptance_preflight.py)
        set_tests_properties(AcceptancePreflightContract PROPERTIES
            LABELS "persistence;tools" TIMEOUT 120)
    endif()
    add_test(NAME CaptureArtifactValidationContract
        COMMAND "${CAPTURE_VALIDATION_POWERSHELL}" -NoLogo -NoProfile -NonInteractive
            -ExecutionPolicy Bypass -File "${CMAKE_SOURCE_DIR}/tools/gates/test-capture-artifact-validation.ps1")
    set_tests_properties(CaptureArtifactValidationContract PROPERTIES LABELS "visual;tools" TIMEOUT 60)
    add_test(NAME RenderQualificationWrapperContract
        COMMAND "${CAPTURE_VALIDATION_POWERSHELL}" -NoLogo -NoProfile -NonInteractive
            -ExecutionPolicy Bypass -File "${CMAKE_SOURCE_DIR}/tools/gates/test-render-qualification.ps1")
    set_tests_properties(RenderQualificationWrapperContract PROPERTIES LABELS "visual;tools" TIMEOUT 60)
    add_test(NAME FarLadderOracleContract
        COMMAND "${CAPTURE_VALIDATION_POWERSHELL}" -NoLogo -NoProfile -NonInteractive
            -ExecutionPolicy Bypass -File "${CMAKE_SOURCE_DIR}/tools/gates/test-far-ladder-oracle.ps1")
    set_tests_properties(FarLadderOracleContract PROPERTIES LABELS "tools" TIMEOUT 60)
    add_test(NAME SavedWorldRoundtripArtifactsContract
        COMMAND "${CAPTURE_VALIDATION_POWERSHELL}" -NoLogo -NoProfile -NonInteractive
            -ExecutionPolicy Bypass -File "${CMAKE_SOURCE_DIR}/tools/gates/test-saved-world-roundtrip-artifacts.ps1")
    set_tests_properties(SavedWorldRoundtripArtifactsContract PROPERTIES
        LABELS "persistence;tools" TIMEOUT 60)
    add_test(NAME LuaApiManifestSourceContract
        COMMAND "${CAPTURE_VALIDATION_POWERSHELL}" -NoLogo -NoProfile -NonInteractive
            -ExecutionPolicy Bypass -File "${CMAKE_SOURCE_DIR}/tools/gates/validate-engine-frontier.ps1"
            -Mode LuaApiManifestGate -BuildPreset lua-source-contract)
    set_tests_properties(LuaApiManifestSourceContract PROPERTIES
        LABELS "scripting;tools" TIMEOUT 60 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
else()
    message(STATUS "PowerShell unavailable: AcceptancePreflightContract is not registered")
    message(STATUS "PowerShell unavailable: CaptureArtifactValidationContract is not registered")
    message(STATUS "PowerShell unavailable: RenderQualificationWrapperContract is not registered")
    message(STATUS "PowerShell unavailable: FarLadderOracleContract is not registered")
    message(STATUS "PowerShell unavailable: SavedWorldRoundtripArtifactsContract is not registered")
    message(STATUS "PowerShell unavailable: LuaApiManifestSourceContract is not registered")
endif()

# This integration requires pwsh specifically. Keep the existing discovery
# above (including its Windows PowerShell fallback) for the file-only checks.
# Linux coverage is conditional on discovering pwsh; Windows/MSVC CI requires
# this exact test with --no-tests=error.
find_program(FAR_LADDER_ORACLE_PWSH NAMES pwsh)
if(FAR_LADDER_ORACLE_PWSH)
    add_test(NAME FarLadderOracleWriterContract
        COMMAND "${FAR_LADDER_ORACLE_PWSH}" -NoLogo -NoProfile -NonInteractive
            -ExecutionPolicy Bypass -File "${CMAKE_SOURCE_DIR}/tools/gates/test-far-ladder-oracle-writer.ps1"
            -FixtureExe "$<TARGET_FILE:far_ladder_oracle_writer_fixture>")
    set_tests_properties(FarLadderOracleWriterContract PROPERTIES LABELS "tools" TIMEOUT 60)
else()
    message(STATUS "pwsh unavailable: FarLadderOracleWriterContract is not registered")
endif()
set(_vc_candidates "")
if(DEFINED ENV{VISUAL_SWEEP_PYTHON})
    list(APPEND _vc_candidates "$ENV{VISUAL_SWEEP_PYTHON}")
endif()
if(Python3_FOUND)
    add_test(NAME FarHorizonV2ValidatorContract
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/gates/test_far_ladder_oracle.py")
    set_tests_properties(FarHorizonV2ValidatorContract PROPERTIES LABELS "tools" TIMEOUT 60)
    add_test(NAME FarWorldReportPython
        COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_SOURCE_DIR}/tools/perf/test_far_world_report.py")
    set_tests_properties(FarWorldReportPython PROPERTIES LABELS "tools" TIMEOUT 60)
    if(Python3_VERSION VERSION_GREATER_EQUAL "3.10")
        add_test(NAME FoliageEvidenceContract
            COMMAND "${Python3_EXECUTABLE}" ${CMAKE_SOURCE_DIR}/tools/perf/test_foliage_evidence.py)
        set_tests_properties(FoliageEvidenceContract PROPERTIES LABELS "visual;tools" TIMEOUT 90)
    endif()
    add_test(NAME GameAssetAcquisition COMMAND "${Python3_EXECUTABLE}" -m unittest discover
        -s "${CMAKE_SOURCE_DIR}/tools/assets" -v)
    set_tests_properties(GameAssetAcquisition PROPERTIES
        ENVIRONMENT "ASSET_PROCESSOR=$<TARGET_FILE:asset_processor>;OPENBLAS_NUM_THREADS=1;OMP_NUM_THREADS=1")
    add_test(NAME ReleaseSbomInventory
        COMMAND "${Python3_EXECUTABLE}" ${CMAKE_SOURCE_DIR}/tools/release/test_sbom.py)
    set_tests_properties(ReleaseSbomInventory PROPERTIES LABELS "release;tools" TIMEOUT 120)
    add_test(NAME ReleasePackageRuntimeLayout
        COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/release/test_validate_package.py)
    set_tests_properties(ReleasePackageRuntimeLayout PROPERTIES LABELS "release;tools" TIMEOUT 120)
    add_test(NAME ReleaseVerification
        COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/release/test_verify_release.py)
    set_tests_properties(ReleaseVerification PROPERTIES LABELS "release;tools" TIMEOUT 120)
    list(APPEND _vc_candidates "${Python3_EXECUTABLE}")
    add_test(NAME RuntimeDataManifestDrift
        COMMAND "${Python3_EXECUTABLE}" ${CMAKE_SOURCE_DIR}/tools/check_runtime_data_manifest.py)
    set_tests_properties(RuntimeDataManifestDrift PROPERTIES LABELS "build;ops" TIMEOUT 30)
    add_test(NAME ItemDataContract
        COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/test_check_item_data.py)
    set_tests_properties(ItemDataContract PROPERTIES LABELS "build;ops;tools" TIMEOUT 60)
endif()
foreach(_pyname python python3 py)
    find_program(_vc_${_pyname} ${_pyname})
    if(_vc_${_pyname})
        list(APPEND _vc_candidates "${_vc_${_pyname}}")
    endif()
endforeach()
set(_vc_python "")
foreach(_cand ${_vc_candidates})
    execute_process(COMMAND "${_cand}" -c "import numpy"
        RESULT_VARIABLE _vc_rc OUTPUT_QUIET ERROR_QUIET)
    if(_vc_rc EQUAL 0)
        set(_vc_python "${_cand}")
        break()
    endif()
endforeach()
if(_vc_python)
    add_test(NAME TerrainAovDepthContract
        COMMAND "${_vc_python}" ${CMAKE_SOURCE_DIR}/tools/perf/test_terrain_aovs.py)
    set_tests_properties(TerrainAovDepthContract PROPERTIES LABELS "visual;tools" TIMEOUT 60)
    add_test(NAME StaticPreviewCaptureContract COMMAND "${Python3_EXECUTABLE}"
        ${CMAKE_SOURCE_DIR}/test/static_preview/test_capture_validation.py)
    set_tests_properties(StaticPreviewCaptureContract PROPERTIES LABELS "authoring;tools" TIMEOUT 90)
    add_test(NAME VisualCritiqueFlags
        COMMAND "${_vc_python}" ${CMAKE_SOURCE_DIR}/tools/test_visual_critique.py)
    # About 140 small frames churn numpy buffers just above glibc's mmap threshold.
    # Keeping freed memory in the heap removes the page faults, half the CPU time.
    set_tests_properties(VisualCritiqueFlags PROPERTIES LABELS "visual;critique" TIMEOUT 120
        ENVIRONMENT "MALLOC_MMAP_THRESHOLD_=1073741824;MALLOC_TRIM_THRESHOLD_=4294967296")
    add_test(NAME FrameDefectDetectors
        COMMAND "${_vc_python}" ${CMAKE_SOURCE_DIR}/tools/test_frame_defects.py)
    set_tests_properties(FrameDefectDetectors PROPERTIES LABELS "visual;critique" TIMEOUT 180)
    message(STATUS "VisualCritiqueFlags gate registered using python: ${_vc_python}")
else()
    message(FATAL_ERROR "No python with numpy found: VisualCritiqueFlags cannot be registered. Install numpy or configure with -DBUILD_TESTING=OFF.")
endif()

# Timelapse assembler self-check (tools/timelapse.py): needs Pillow. Probe the same
# candidates for `import PIL` and register with the first that has it.
set(_tl_python "")
foreach(_cand ${_vc_candidates})
    execute_process(COMMAND "${_cand}" -c "import PIL"
        RESULT_VARIABLE _tl_rc OUTPUT_QUIET ERROR_QUIET)
    if(_tl_rc EQUAL 0)
        set(_tl_python "${_cand}")
        break()
    endif()
endforeach()
if(_tl_python)
    add_test(NAME TimelapseSelftest
        COMMAND "${_tl_python}" ${CMAKE_SOURCE_DIR}/tools/timelapse.py --selftest)
    set_tests_properties(TimelapseSelftest PROPERTIES LABELS "visual;tools" TIMEOUT 120)
    add_test(NAME VisualSweepMontageEvidence
        COMMAND "${_tl_python}" ${CMAKE_SOURCE_DIR}/tools/gates/test_visual_sweep_montages.py)
    set_tests_properties(VisualSweepMontageEvidence PROPERTIES LABELS "visual;tools" TIMEOUT 120)
    message(STATUS "TimelapseSelftest registered using python: ${_tl_python}")
else()
    message(FATAL_ERROR "No python with Pillow found: TimelapseSelftest cannot be registered. Install Pillow or configure with -DBUILD_TESTING=OFF.")
endif()

add_test(NAME ShaderCacheIdentityEvidence
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/perf/test_check_shader_cache_identity.py)
set_tests_properties(ShaderCacheIdentityEvidence PROPERTIES LABELS "perf;tools" TIMEOUT 30)
add_test(NAME TimelapseVerdictCaptureIdentity
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/test_timelapse_verdict.py)
set_tests_properties(TimelapseVerdictCaptureIdentity PROPERTIES LABELS "visual;critique" TIMEOUT 30)
add_test(NAME SkyAndPondCritique
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/test_visual_critique_sky_water.py)
set_tests_properties(SkyAndPondCritique PROPERTIES LABELS "visual;critique" TIMEOUT 30)
add_test(NAME PlacementRepetition
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/test_placement_repetition.py)
set_tests_properties(PlacementRepetition PROPERTIES LABELS "visual;critique" TIMEOUT 30)

# Places worth exploring (#3051): data validator and look-guide checker.
add_test(NAME Places_validate_places
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/places/test_validate_places.py)
set_tests_properties(Places_validate_places PROPERTIES LABELS "places;tools" TIMEOUT 60)
add_test(NAME Places_check_places
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/places/test_check_places.py)
set_tests_properties(Places_check_places PROPERTIES LABELS "places;tools" TIMEOUT 60)
add_test(NAME Places_run_arrange_check
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/places/test_run_arrange_check.py)
set_tests_properties(Places_run_arrange_check PROPERTIES LABELS "places;tools" TIMEOUT 60)
add_test(NAME Places_check_start_landmarks
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/places/test_check_start_landmarks.py)
set_tests_properties(Places_check_start_landmarks PROPERTIES LABELS "places;tools" TIMEOUT 60)
add_test(NAME Places_example_data
    COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/places/validate_places.py)
set_tests_properties(Places_example_data PROPERTIES LABELS "places;tools" TIMEOUT 60)
# The built arranger over every place, three kinds of ground and many seeds, run twice for determinism.
if(TARGET luminumbra_places_arrange_dump)
    add_test(NAME Places_arrange_sweep
        COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/places/run_arrange_check.py
            $<TARGET_FILE:luminumbra_places_arrange_dump> --seeds 60)
    set_tests_properties(Places_arrange_sweep PROPERTIES LABELS "places;tools" TIMEOUT 300)
endif()

# Capture diagnostics need both image packages in the same interpreter.
set(_vl_python "")
foreach(_cand ${_vc_candidates})
    execute_process(COMMAND "${_cand}" -I -B -c "import PIL, numpy"
        RESULT_VARIABLE _vl_rc OUTPUT_QUIET ERROR_QUIET)
    if(_vl_rc EQUAL 0)
        set(_vl_python "${_cand}")
        break()
    endif()
endforeach()
if(_vl_python)
    add_test(NAME GroundTextureGenerator
        COMMAND "${_vl_python}" -I -B ${CMAKE_SOURCE_DIR}/tools/assets/test_ground_textures.py)
    set_tests_properties(GroundTextureGenerator PROPERTIES LABELS "tools" TIMEOUT 300)
    # A generated figure with one clothing fault at a time: each must turn its own check red.
    # The checker measures what the real importer wrote, so the test needs asset_processor.
    add_test(NAME CharacterLookCheck
        COMMAND "${_vl_python}" -I -B ${CMAKE_SOURCE_DIR}/tools/assets/test_character_look_check.py
            --processor "$<TARGET_FILE:asset_processor>")
    set_tests_properties(CharacterLookCheck PROPERTIES LABELS "tools" TIMEOUT 300
        ENVIRONMENT "OPENBLAS_NUM_THREADS=1")
    add_test(NAME CaptureRepetition
        COMMAND "${_vl_python}" -I -B ${CMAKE_SOURCE_DIR}/tools/test_capture_repetition.py)
    set_tests_properties(CaptureRepetition PROPERTIES LABELS "visual;critique" TIMEOUT 60)
    add_test(NAME VisualLintCaptures
        COMMAND "${_vl_python}" -I -B ${CMAKE_SOURCE_DIR}/tools/gates/test_visual_lint.py)
    set_tests_properties(VisualLintCaptures PROPERTIES LABELS "visual;tools" TIMEOUT 60)
    add_test(NAME TimelapseCritiqueFlags
        COMMAND "${_vl_python}" -I -B ${CMAKE_SOURCE_DIR}/tools/test_timelapse_critique.py)
    set_tests_properties(TimelapseCritiqueFlags PROPERTIES LABELS "visual;critique" TIMEOUT 120)
else()
    message(FATAL_ERROR "VisualLintCaptures requires a Python interpreter with Pillow and NumPy.")
endif()

# SDF-contract doc-lint. Assert docs/shield/sdf-contract.md
# enumerates both producer tiers + the malformed-SDF regeneration rule, checked against
# the contract strings quoted in test/features/sdf-contract.feature. Stdlib-only checker,
# so any python3 from the shared candidate list works (probe a trivial import).
set(_sdf_python "")
foreach(_cand ${_vc_candidates})
    execute_process(COMMAND "${_cand}" -c "import re,sys,pathlib"
        RESULT_VARIABLE _sdf_rc OUTPUT_QUIET ERROR_QUIET)
    if(_sdf_rc EQUAL 0)
        set(_sdf_python "${_cand}")
        break()
    endif()
endforeach()
if(_sdf_python)
    add_test(NAME RegionRecordingOverwrite
        COMMAND "${_sdf_python}" ${CMAKE_SOURCE_DIR}/test/persistence/region_recording_overwrite.py
            --server $<TARGET_FILE:luminumbra_server_app> --source ${CMAKE_SOURCE_DIR})
    set_tests_properties(RegionRecordingOverwrite PROPERTIES LABELS "persistence" TIMEOUT 240)
    add_test(NAME SdfContractDocLint
        COMMAND "${_sdf_python}" ${CMAKE_SOURCE_DIR}/tools/check_sdf_contract_doc.py)
    set_tests_properties(SdfContractDocLint PROPERTIES LABELS "docs;shield" TIMEOUT 60)
    message(STATUS "SdfContractDocLint registered using python: ${_sdf_python}")
else()
    message(WARNING "No python found: SdfContractDocLint (SHIELD SDF contract doc-lint) will NOT be registered.")
endif()

set(LUMINUMBRA_TEST_BASELINE_BUILD_PRESET "${CMAKE_BUILD_TYPE}")
string(TOLOWER "${LUMINUMBRA_TEST_BASELINE_BUILD_PRESET}" LUMINUMBRA_TEST_BASELINE_BUILD_PRESET)
if(LUMINUMBRA_TEST_BASELINE_BUILD_PRESET STREQUAL "")
    set(LUMINUMBRA_TEST_BASELINE_BUILD_PRESET "debug")
endif()
# The coverage preset reuses CMAKE_BUILD_TYPE=Debug but lives in build/coverage.
# Label its configure-time test manifest with the actual preset name.
if(LUMINUMBRA_ENABLE_COVERAGE)
    set(LUMINUMBRA_TEST_BASELINE_BUILD_PRESET "coverage")
endif()

set(LUMINUMBRA_TEST_ARTIFACT_ROOT "${CMAKE_BINARY_DIR}/test-artifacts")
file(MAKE_DIRECTORY
    "${LUMINUMBRA_TEST_ARTIFACT_ROOT}/testing"
    "${LUMINUMBRA_TEST_ARTIFACT_ROOT}/ui"
)

# the manifest roster + floors are DERIVED from
# LUMINUMBRA_GTEST_TARGETS (the single source of truth the gtest_discover_tests
# loop registers) instead of a hand-maintained 10-name list frozen at floor 10.
# A target added to the roster is automatically required; one silently dropped
# from the roster shrinks the floor VISIBLY in review (this block's diff).
list(LENGTH LUMINUMBRA_GTEST_TARGETS LUMINUMBRA_GTEST_TARGET_COUNT)
set(LUMINUMBRA_REQUIRED_EXECUTABLES_JSON "")
foreach(_lum_manifest_target ${LUMINUMBRA_GTEST_TARGETS})
    string(APPEND LUMINUMBRA_REQUIRED_EXECUTABLES_JSON "    \"${_lum_manifest_target}\",\n")
endforeach()
string(REGEX REPLACE ",\n$" "\n" LUMINUMBRA_REQUIRED_EXECUTABLES_JSON "${LUMINUMBRA_REQUIRED_EXECUTABLES_JSON}")

file(WRITE "${LUMINUMBRA_TEST_ARTIFACT_ROOT}/testing/ctest_manifest.json"
    "{\n"
    "  \"schema\": \"luminumbra.testing.ctest_manifest.v1\",\n"
    "  \"generated_by\": \"test/CMakeLists.txt\",\n"
    "  \"build_preset\": \"${LUMINUMBRA_TEST_BASELINE_BUILD_PRESET}\",\n"
    "  \"policy\": \"configure-time REGISTRATION manifest: records the gtest_discover_tests roster (derived from LUMINUMBRA_GTEST_TARGETS) and the pinned UI test names; execution results live in ctest, and the UiTestBaseline gate cross-checks these names against ctest --show-only reality\",\n"
    "  \"minimum_test_executables\": ${LUMINUMBRA_GTEST_TARGET_COUNT},\n"
    "  \"minimum_registered_tests\": ${LUMINUMBRA_GTEST_TARGET_COUNT},\n"
    "  \"required_executables\": [\n"
    "${LUMINUMBRA_REQUIRED_EXECUTABLES_JSON}"
    "  ],\n"
    "  \"required_ui_tests\": [\n"
    "    \"UiSmokeTest.CapturesMaintainedMenuScreenshots\",\n"
    "    \"UiSmokeTest.LayoutIncludesVisibleDocumentsDirectTextClipsAndTree\",\n"
    "    \"UiSmokeTest.AuthoredRmlDocumentsLoadAndExposeRequiredElements\",\n"
    "    \"UiSmokeTest.UiStateNavigationMaintainsDocumentAndGameState\",\n"
    "    \"UiSmokeTest.AuthoredMenuInteractionsNavigateAndInvokeCallbacks\",\n"
    "    \"UiSmokeTest.SettingsScreenRoundTripsThroughTheBridge\",\n"
    "    \"UiSmokeTest.RedesignedControlsAreFunctional\",\n"
    "    \"UiSmokeTest.CreateThenBackInOneEventPumpCancelsBeforeOpeningWorld\",\n"
    "    \"UiSmokeTest.SaveAndListUserPresetsAreFunctional\",\n"
    "    \"UiSmokeTest.PauseMenuActionsAndNavigationAreFunctional\",\n"
    "    \"UiSmokeTest.WorldSelectEmptyGuardAndHotReload\",\n"
    "    \"UiSmokeTest.UserPresetDeleteRenameAndOverwriteConfirmAreFunctional\",\n"
    "    \"UiSmokeTest.SemanticKnobsSeedDriveCallbackAndPreview\",\n"
    "    \"WorldgenOverrideTest.BuildCustomPresetAppliesOnlyRealDeltas\",\n"
    "    \"WorldgenOverrideTest.EveryCustomizeParamPathIsAKnownWorldgenKey\",\n"
    "    \"WorldgenOverrideTest.MenuImageSourcesResolveToExistingTga\",\n"
    "    \"WorldgenPreviewTest.RendersCandidateDioramaToTargetWithoutCrashing\",\n"
    "    \"WorldgenPreviewTest.ChangingParamsChangesTargetPixels\",\n"
    "    \"WorldgenPreviewTest.ChangingWeatherAndTimeOfDayChangesTargetPixels\",\n"
    "    \"WorldgenPreviewTest.OrbitChangesTheView\",\n"
    "    \"WorldgenPreviewTest.RebuildIsDebouncedAndLatestWins\",\n"
    "    \"WorldgenPreviewTest.PerFrameRenderProducesComparableObservation\"\n"
    "  ],\n"
    "  \"excluded_patterns\": [\n"
    "    \"_NOT_BUILT$\"\n"
    "  ],\n"
    "  \"passed\": true\n"
    "}\n"
)

# The hidden GLFW runtime boot harness is kept as a manual tool in
# test/performance/run_runtime_boot_metrics.ps1. It is intentionally not a
# required CTest gate because hidden-window event handling is driver-dependent
# on Windows and can exit inside the renderer without diagnostic output.

# Pure CPU measurement contract, also runnable without a GL context.
add_library(profiler_disabled_compile OBJECT core/profiler_disabled_compile.cpp)
target_include_directories(profiler_disabled_compile PRIVATE ../src/luminumbra_common)
luminumbra_configure_first_party_target(profiler_disabled_compile)
# Deliberately no link to luminumbra_common/luminumbra_profiler: this target
# checks disabled macro expansion even when the rest of the build is profiled.
if(LUMINUMBRA_ENABLE_TRACY)
    add_library(profiler_enabled_compile OBJECT core/profiler_enabled_compile.cpp)
    target_include_directories(profiler_enabled_compile PRIVATE ../src/luminumbra_common)
    target_link_libraries(profiler_enabled_compile PRIVATE luminumbra_profiler)
    luminumbra_configure_first_party_target(profiler_enabled_compile)
endif()
add_test(NAME ProfilerSourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/check_profiler_contract.py)

# Generate from the production destructor so a shutdown reversion also changes
# the native ordering probe. No access hooks are added to the production class.
set(audio_shutdown_source "${CMAKE_SOURCE_DIR}/src/luminumbra_client/audio/AudioPropagationSystem.cpp")
set(audio_shutdown_generator "${CMAKE_SOURCE_DIR}/test/tools/check_audio_shutdown_contract.py")
set(audio_shutdown_body "${CMAKE_CURRENT_BINARY_DIR}/audio_shutdown_body.inc")
# Configure-only compilation consumers need the same body before any build runs.
# Reconfigure on either input change, and retain normal build-time regeneration.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${audio_shutdown_source}" "${audio_shutdown_generator}")
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -I -B "${audio_shutdown_generator}"
        --emit-destructor "${audio_shutdown_body}"
    RESULT_VARIABLE audio_shutdown_result
    ERROR_VARIABLE audio_shutdown_error)
if(NOT "${audio_shutdown_result}" STREQUAL "0")
    message(FATAL_ERROR "Audio shutdown body generation failed (${audio_shutdown_result}): ${audio_shutdown_error}")
endif()
add_custom_command(OUTPUT "${audio_shutdown_body}"
    COMMAND "${Python3_EXECUTABLE}" -I -B "${audio_shutdown_generator}"
        --emit-destructor "${audio_shutdown_body}"
    DEPENDS "${audio_shutdown_source}" "${audio_shutdown_generator}"
    VERBATIM)
add_executable(audio_shutdown_test "audio/audio_shutdown_test.cpp" "${audio_shutdown_body}")
target_include_directories(audio_shutdown_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(audio_shutdown_test PRIVATE Threads::Threads)
luminumbra_configure_first_party_target(audio_shutdown_test)
add_test(NAME AudioShutdownTransition COMMAND audio_shutdown_test)
set_tests_properties(AudioShutdownTransition PROPERTIES TIMEOUT 15)
add_test(NAME AudioShutdownSourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/test/tools/check_audio_shutdown_contract.py")

add_executable(qualification_bake_test rendering/qualification_bake_test.cpp)
target_link_libraries(qualification_bake_test PRIVATE gtest_main luminumbra_common)
target_include_directories(qualification_bake_test PRIVATE ../src)
target_compile_definitions(qualification_bake_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(qualification_bake_test)
add_test(NAME QualificationBake COMMAND qualification_bake_test)
add_test(NAME QualificationFixturesPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/perf/test_qualification_fixtures.py)

add_executable(render_measurement_test rendering/render_measurement_test.cpp)
target_link_libraries(render_measurement_test PRIVATE gtest)
target_include_directories(render_measurement_test PRIVATE ../src)
target_compile_definitions(render_measurement_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
luminumbra_configure_first_party_target(render_measurement_test)
add_test(NAME RenderMeasurementStatistics COMMAND render_measurement_test statistics)
add_test(NAME RenderTraversalDeterministic COMMAND render_measurement_test traversal)
add_test(NAME RenderSoakTraversalFixtures COMMAND render_measurement_test soak)

# CPU traversal with the production eviction policy and pool, no window or GL context.
add_executable(traversal_soak_test
    rendering/traversal_soak_test.cpp)
target_include_directories(traversal_soak_test PRIVATE ../src ../src/luminumbra_common ../include)
# The terrain pool asks the current device where its blocks live, so it needs the whole client library.
target_link_libraries(traversal_soak_test PRIVATE luminumbra_client)
luminumbra_configure_first_party_target(traversal_soak_test)
add_test(NAME RenderTraversalSoakSmoke COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/perf/check_soak_drift.py"
    --smoke-driver "$<TARGET_FILE:traversal_soak_test>")
set_tests_properties(RenderTraversalSoakSmoke PROPERTIES LABELS "perf;rendering" TIMEOUT 30)

add_test(NAME RenderTraversalRefusal COMMAND render_measurement_test refusal)
add_test(NAME RenderWorkloadDefinitions COMMAND render_measurement_test workloads)
add_test(NAME RenderWorkloadDispatch COMMAND render_measurement_test dispatch)
add_test(NAME RenderReloadInterval COMMAND render_measurement_test reload)
add_test(NAME RenderPresentationClock COMMAND render_measurement_test presentation)
add_test(NAME RenderWorkloadWorldAuthority COMMAND render_measurement_test world-authority)
add_test(NAME RenderMenuObservations COMMAND render_measurement_test menus)
add_test(NAME RenderFoliageObservations COMMAND render_measurement_test foliage)
add_test(NAME RenderMeasurementFrameRing COMMAND render_measurement_test ring)
add_test(NAME RenderMeasurementGpuQueries COMMAND render_measurement_test queries)
add_executable(render_configuration_test rendering/render_configuration_test.cpp)
target_include_directories(render_configuration_test PRIVATE ../src)
target_compile_definitions(render_configuration_test PRIVATE LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(render_configuration_test PRIVATE luminumbra_common)
luminumbra_configure_first_party_target(render_configuration_test)
add_test(NAME RenderResolvedConfiguration COMMAND render_configuration_test)
add_test(NAME RenderObservationRecordBounds COMMAND render_configuration_test observation-records)
set_tests_properties(RenderObservationRecordBounds PROPERTIES TIMEOUT 30)
add_test(NAME RenderSavedAuthorityTampering COMMAND render_configuration_test saved-authority)
add_test(NAME RenderContentReferenceContainment COMMAND render_configuration_test content-references)
add_test(NAME RenderAudioReferenceContainment COMMAND render_configuration_test audio-references)
add_test(NAME RenderOptionalAudioContent COMMAND render_configuration_test optional-audio)
if(NOT Python3_FOUND)
    message(FATAL_ERROR "RenderContractPython requires a Python3 interpreter")
endif()
add_test(NAME BlenderReviewedRecipesPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/blender/authoring/extension_tests/test_recipes.py)
add_test(NAME BlenderRecipeOperatorPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/blender/authoring/extension_tests/test_recipe_operator.py)
add_test(NAME RenderContractPython COMMAND "${Python3_EXECUTABLE}" ${CMAKE_SOURCE_DIR}/tools/perf/test_render_contract.py)
add_test(NAME CompareRuntimeBootPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/perf/test_compare_runtime_boot.py)
add_test(NAME FarBudgetPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/perf/test_far_budget.py)
add_test(NAME FarBudgetWorldSpecsPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/perf/test_far_budget_world_specs.py)
add_test(NAME FarBudgetRunnerPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/perf/test_run_far_budget.py)
add_test(NAME StormReloadEvidencePython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/perf/test_storm_reload_evidence.py)
add_test(NAME FarBudgetReceiptPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_v03_receipt.py
    FarBudgetReceiptContract.test_missing_budget_evidence_cannot_pass
    FarBudgetReceiptContract.test_profile_or_revision_mismatch_fails
    FarBudgetReceiptContract.test_single_failed_cell_blocks_acceptance)
add_test(NAME ContainmentLinkClosurePython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_containment_link_closure.py)
add_test(NAME AsanShardContractPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_asan_shards.py)
add_test(NAME CompareRhiMigrationPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/rendering/test_compare_rhi_migration.py)
add_test(NAME RawGlCallBudget COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/check_raw_gl.py)
add_test(NAME RawGlCallBudgetFixtures COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_raw_gl.py)
add_test(NAME LiteralArraySizes COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/check_literal_arrays.py)
add_test(NAME LiteralArraySizeFixtures COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_literal_arrays.py)
add_test(NAME ShaderCompilePython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_compile_shaders.py)
add_test(NAME ShaderLayoutsPython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_shader_layouts.py)
add_test(NAME GladReproducibleContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_glad_reproducible.py)
set_tests_properties(GladReproducibleContract PROPERTIES TIMEOUT 30)
set_tests_properties(AsanShardContractPython PROPERTIES TIMEOUT 60)
add_test(NAME RuntimeConfigSourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_runtime_config_contract.py)
add_test(NAME ServerDiscoverySourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_server_discovery_wiring.py)
add_test(NAME PlayTogetherSourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_play_together_wiring.py)
add_test(NAME FramePacingSourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_frame_pacing_contract.py)
add_test(NAME GraphicsUiSourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_graphics_ui_contract.py)
# Win32 headers turn far/near/interface/... into macros; Windows-only build breaks.
add_test(NAME Win32MacroIdentifierContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_win32_macro_identifiers.py)
add_test(NAME FixtureShebangContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_fixture_shebangs.py)
set_tests_properties(FixtureShebangContract PROPERTIES TIMEOUT 60)
# MSYS2 brace-expands native argv, so Python-launched Git arguments stay brace-free.
add_test(NAME GitArgvBraceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_git_argv_braces.py)
set_tests_properties(GitArgvBraceContract PROPERTIES TIMEOUT 60)
# std::regex in a strict-warning source breaks only the Debug ASan build (GCC 13); pin the set.
add_test(NAME StrictWarningRegexContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_strict_warning_regex_guard.py)
# Native-only changes (tests, shaders, data) skip the Python lane; ratchet names there too.
add_test(NAME NamingConventionContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_naming.py)
set_tests_properties(NamingConventionContract PROPERTIES TIMEOUT 60)
# Two headers that define one qualified type differently crash only at run time.
add_test(NAME DuplicateTypeContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_duplicate_types.py)
set_tests_properties(DuplicateTypeContract PROPERTIES TIMEOUT 60)
add_test(NAME PythonFloorContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_python_floor.py)
set_tests_properties(PythonFloorContract PROPERTIES TIMEOUT 120)
add_test(NAME StaticPreviewRuntimeClosureContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/static_preview/test_runtime_closure.py)
set_tests_properties(StaticPreviewRuntimeClosureContract PROPERTIES TIMEOUT 30)
add_test(NAME StaticPreviewShaderInstallClosure COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/static_preview/test_shader_install_closure.py)
set_tests_properties(StaticPreviewShaderInstallClosure PROPERTIES LABELS "rendering;tools" TIMEOUT 30)
add_test(NAME RegionAuthorityWiringContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_region_authority_wiring.py)
set_tests_properties(RegionAuthorityWiringContract PROPERTIES TIMEOUT 30)
add_test(NAME PlantEditPublicationWiring COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_plant_edit_publication_wiring.py)
set_tests_properties(PlantEditPublicationWiring PROPERTIES TIMEOUT 30)
add_test(NAME BodyHostCutover.Writers COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_body_host_cutover.py Writers)
set_tests_properties(BodyHostCutover.Writers PROPERTIES TIMEOUT 30)
add_test(NAME ModelPackChecker COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/test/tools/test_check_model_pack.py)
set_tests_properties(ModelPackChecker PROPERTIES LABELS "tools" TIMEOUT 60)
add_test(NAME BodyAQualification.Evidence COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_body_a_evidence.py)
set_tests_properties(BodyAQualification.Evidence PROPERTIES TIMEOUT 30)
add_test(NAME BodyAQualification.CaptureIndex COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/qualify/test_body_views.py)
set_tests_properties(BodyAQualification.CaptureIndex PROPERTIES TIMEOUT 30)
add_test(NAME BlenderProbeContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/blender/authoring/probes/test_probes.py)
set_tests_properties(BlenderProbeContract PROPERTIES TIMEOUT 60)
# Clean, offline configure + build of the standalone authoring tools. It runs in every
# default ctest run where its inputs exist; otherwise it is registered as a skipped test
# (ctest prints "Skipped" and the reason) and the configure log names the missing input.
set(_standalone_skip "")
set(_standalone_basisu_env "")
if(NOT (meshoptimizer_SOURCE_DIR AND stb_SOURCE_DIR AND entt_SOURCE_DIR AND
        nlohmann_json_SOURCE_DIR AND glm_SOURCE_DIR))
    set(_standalone_skip "the dependency source directories (meshoptimizer, stb, entt, nlohmann_json, glm) are not all known to this configure")
elseif(LUMINUMBRA_BASISU_PACK)
    set(_standalone_basisu_env "LUMINUMBRA_BASISU_PACK=${LUMINUMBRA_BASISU_PACK}")
elseif(EXISTS "${CMAKE_BINARY_DIR}/_deps/basisu-2c65ed48a0b2f61991a62fe393e7c2aac7dfbce8f1b8253b2a1eee4178e13e4f-src/transcoder/basisu_transcoder.cpp")
    set(_standalone_basisu_env
        "BASISU_SOURCE_DIR=${CMAKE_BINARY_DIR}/_deps/basisu-2c65ed48a0b2f61991a62fe393e7c2aac7dfbce8f1b8253b2a1eee4178e13e4f-src")
else()
    set(_standalone_skip "no Basis Universal input: set LUMINUMBRA_BASISU_PACK or deliver the pinned source into this build directory")
endif()
if(_standalone_skip)
    message(STATUS "StandaloneAuthoringProcessor will be reported as skipped: ${_standalone_skip}")
    set(_standalone_cmd
        "${Python3_EXECUTABLE}" -I -B -c
        "raise SystemExit(print('SKIPPED: ' + __import__('sys').argv[1]) or 77)" "${_standalone_skip}")
    set(_standalone_props LABELS "tools" SKIP_RETURN_CODE 77 TIMEOUT 60)
    set(_standalone_env "")
else()
    # The build compiles the full BasisU encoder and the action tool; the test's own limit
    # for all three steps (STANDALONE_TOTAL_SECONDS in test_probes.py) stays below this.
    set(_standalone_cmd
        "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/blender/authoring/probes/test_probes.py" StandaloneToolBuild)
    set(_standalone_props LABELS "tools" TIMEOUT 1800)
    set(_standalone_env
        "LUMINUMBRA_STANDALONE_TOOL_TEST=1;LUMINUMBRA_STANDALONE_CMAKE=${CMAKE_COMMAND};LUMINUMBRA_STANDALONE_CTEST=${CMAKE_CTEST_COMMAND};LUMINUMBRA_STANDALONE_GENERATOR=${CMAKE_GENERATOR};LUMINUMBRA_STANDALONE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM};LUMINUMBRA_STANDALONE_C_COMPILER=${CMAKE_C_COMPILER};LUMINUMBRA_STANDALONE_CXX_COMPILER=${CMAKE_CXX_COMPILER};LUMINUMBRA_STANDALONE_BUILD_TYPE=${CMAKE_BUILD_TYPE};LUMINUMBRA_STANDALONE_CONFIG=$<CONFIG>;FETCHCONTENT_SOURCE_DIR_MESHOPTIMIZER=${meshoptimizer_SOURCE_DIR};FETCHCONTENT_SOURCE_DIR_STB=${stb_SOURCE_DIR};FETCHCONTENT_SOURCE_DIR_ENTT=${entt_SOURCE_DIR};FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON=${nlohmann_json_SOURCE_DIR};FETCHCONTENT_SOURCE_DIR_GLM=${glm_SOURCE_DIR};${_standalone_basisu_env}")
endif()
add_test(NAME StandaloneAuthoringProcessor COMMAND ${_standalone_cmd})
set_tests_properties(StandaloneAuthoringProcessor PROPERTIES ${_standalone_props})
if(_standalone_env)
    set_tests_properties(StandaloneAuthoringProcessor PROPERTIES ENVIRONMENT "${_standalone_env}")
endif()
add_test(NAME PythonTextEncodingContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_python_text_encoding.py)
set_tests_properties(PythonTextEncodingContract PROPERTIES TIMEOUT 120)
foreach(test_method IN ITEMS
        interrupt_at_report_flush_publishes_each_result_once
        report_write_failure_restores_interrupt_handler
        buffer_conversion_holds_at_most_two_payload_copies
        buffer_conversion_preserves_utf8_and_replaces_partial_data)
    add_test(NAME CiPythonRunner_${test_method} COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/ci/test_ci_paths.py" PythonTestsRunnerTests.test_${test_method})
    set_tests_properties(CiPythonRunner_${test_method} PROPERTIES TIMEOUT 30)
endforeach()
add_test(NAME ShaderReferenceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_shader_refs.py)
set_tests_properties(ShaderReferenceContract PROPERTIES TIMEOUT 60)
if(WIN32)
    set_tests_properties(ShaderReferenceContract PROPERTIES PROCESSORS 4)
endif()
add_test(NAME CcacheReportContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_ccache_report.py)
set_tests_properties(CcacheReportContract PROPERTIES TIMEOUT 60)
# A C++ test or source change alone skips the Python lane, so CTest runs the
# range-for temporary scan too (#1826).
add_test(NAME RangeForTemporaryContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_range_for_temporaries.py)
set_tests_properties(RangeForTemporaryContract PROPERTIES TIMEOUT 60)
# MSVC rejects json == std::string_view with error C2666, and GCC/Clang accept it, so the
# Linux build cannot catch it; this scan can.
add_test(NAME JsonStringViewCompareContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_json_string_view_compare.py)
set_tests_properties(JsonStringViewCompareContract PROPERTIES TIMEOUT 120)
add_test(NAME RelativeIncludeContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_check_relative_includes.py)
set_tests_properties(RelativeIncludeContract PROPERTIES TIMEOUT 30)
add_test(NAME RenderCrashCapturePython COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/perf/test_render_crash_capture.py)
set_tests_properties(RenderCrashCapturePython PROPERTIES TIMEOUT 30)
if(WIN32)
    # Exercise real debug events and bounded minidump I/O with tiny child
    # processes. Keep these out of the device-free Python path classifier.
    if(MSVC)
        target_compile_options(render_measurement_test PRIVATE "$<$<CONFIG:Release>:/Z7>")
        target_link_options(render_measurement_test PRIVATE "$<$<CONFIG:Release>:/DEBUG>")
    elseif(MINGW)
        target_compile_options(render_measurement_test PRIVATE "$<$<CONFIG:Release>:-g1>")
    endif()
    foreach(smoke_case IN ITEMS test_success_and_expected_refusal test_unhandled_access_violation)
        add_test(NAME RenderCrashCaptureWindows.${smoke_case}
            COMMAND "${Python3_EXECUTABLE}" -I -B
            ${CMAKE_SOURCE_DIR}/tools/perf/test_render_crash_capture.py
            --native-windows-smoke
            --crash-helper $<TARGET_FILE:render_measurement_test>
            --smoke-artifacts ${CMAKE_BINARY_DIR}/test-artifacts/render-debugger
            WindowsSmokeTests.${smoke_case})
        set_tests_properties(RenderCrashCaptureWindows.${smoke_case} PROPERTIES TIMEOUT 30)
    endforeach()
endif()
add_test(NAME AudioPropagationMetricsContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_audio_propagation_metrics.py)
add_test(NAME OfflineKitParity COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_kit_check.py" --native $<TARGET_FILE:kit_loader>)
set_tests_properties(OfflineKitParity PROPERTIES LABELS "ci;tools")

add_test(NAME EngineGameBoundarySourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_engine_game_boundary.py)
# Configures the engine from a copy of the tree without the game. Compiling it is a separate run.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_GENERATOR STREQUAL "Ninja")
    add_test(NAME EngineOnlyConfigure COMMAND "${Python3_EXECUTABLE}" -I -B
        ${CMAKE_SOURCE_DIR}/tools/ci/test_engine_only_build.py --build-dir "${CMAKE_BINARY_DIR}")
    set_tests_properties(EngineOnlyConfigure PROPERTIES TIMEOUT 600)
endif()
add_test(NAME ReplaySourceContract COMMAND "${Python3_EXECUTABLE}" -I -B
    ${CMAKE_SOURCE_DIR}/tools/ci/test_replay_source_contract.py)
add_test(NAME RenderRunnerEvidencePython COMMAND "${Python3_EXECUTABLE}" ${CMAKE_SOURCE_DIR}/tools/perf/test_render_runner_evidence.py)
set_tests_properties(RenderRunnerEvidencePython PROPERTIES TIMEOUT 60)
add_test(NAME RenderSceneMatrixPython COMMAND "${Python3_EXECUTABLE}" -B ${CMAKE_SOURCE_DIR}/tools/rendering/acceptance/test_scene_matrix.py)
add_test(NAME ReferenceWorkloadsPython COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/perf/test_reference_workloads.py)
set_tests_properties(ReferenceWorkloadsPython PROPERTIES TIMEOUT 60)
add_test(NAME CoverPatchCostPython COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/perf/test_cover_patch_cost.py)
set_tests_properties(CoverPatchCostPython PROPERTIES TIMEOUT 60)
add_test(NAME RenderLightingBaselinePython COMMAND "${Python3_EXECUTABLE}" -I -B ${CMAKE_SOURCE_DIR}/tools/rendering/acceptance/test_lighting_baseline.py)

# Opt-in advisory scenes do not enter required native test plans.
option(LUMINUMBRA_SHADER_SCENES "Register software shader reference scenes" OFF)
if(LUMINUMBRA_SHADER_SCENES)
    add_executable(shader_scene_render_test rendering/shader_scene_render_test.cpp)
    # Re-run configuration when the fixture changes so its embedded hash stays current.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/test/rendering/shader_scene_render_test.cpp"
        "${CMAKE_SOURCE_DIR}/src/luminumbra_client/rendering/Camera.h")
    file(READ "${CMAKE_SOURCE_DIR}/test/rendering/shader_scene_render_test.cpp" _shader_scene_source)
    string(REPLACE "\r\n" "\n" _shader_scene_source "${_shader_scene_source}")
    string(SHA256 _shader_scene_hash "${_shader_scene_source}")
    file(READ "${CMAKE_SOURCE_DIR}/src/luminumbra_client/rendering/Camera.h" _shader_scene_camera)
    string(REPLACE "\r\n" "\n" _shader_scene_camera "${_shader_scene_camera}")
    string(SHA256 _shader_scene_camera_hash "${_shader_scene_camera}")
    target_compile_definitions(shader_scene_render_test PRIVATE
        LUMINUMBRA_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
        LUMINUMBRA_SHADER_SCENE_INPUT_HASH="${_shader_scene_hash}"
        LUMINUMBRA_SHADER_SCENE_CAMERA_HASH="${_shader_scene_camera_hash}")
    target_include_directories(shader_scene_render_test PRIVATE ../src)
    target_link_libraries(shader_scene_render_test PRIVATE gtest_main glfw glad glm::glm nlohmann_json::nlohmann_json)
    if(WIN32)
        target_link_libraries(shader_scene_render_test PRIVATE opengl32)
    elseif(APPLE)
        target_link_libraries(shader_scene_render_test PRIVATE ${OPENGL_LIBRARIES})
    else()
        target_link_libraries(shader_scene_render_test PRIVATE OpenGL::GL)
    endif()
    luminumbra_configure_first_party_target(shader_scene_render_test)
    add_test(NAME ParticleSoftwareGl COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/static_preview/run_software_gl.py"
        --binary "$<TARGET_FILE:particle_motion_test>" --profile particles
        --output-parent "${CMAKE_BINARY_DIR}/particle-capture")
    set_tests_properties(ParticleSoftwareGl PROPERTIES TIMEOUT 180
        RESOURCE_LOCK luminumbra_gl_context)
    add_test(NAME ShaderSceneSoftwareGl COMMAND "${Python3_EXECUTABLE}" -I -B
        "${CMAKE_SOURCE_DIR}/tools/static_preview/run_software_gl.py"
        --binary "$<TARGET_FILE:shader_scene_render_test>" --profile shader-scenes
        --output-parent "${CMAKE_BINARY_DIR}/shader-scene-capture")
    set_tests_properties(ShaderSceneSoftwareGl PROPERTIES TIMEOUT 180
        RESOURCE_LOCK luminumbra_gl_context)
endif()
add_test(NAME ShaderScenesPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_shader_scenes.py")
add_test(NAME TemporalAssemblyPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/gates/test_temporal_assembly.py")
add_test(NAME ShaderBallBandCheckPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/shaderball/test_band_check.py")
add_test(NAME KitFinishPresetsPython COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_SOURCE_DIR}/tools/blender/test_kit_finish_presets.py")

# Ordinary test lanes need no downloaded game art. Generate valid synthetic
# meshes/materials and their manifest solely for the isolated runner roots.
set(_render_asset_suffix "")
set(_render_runner_priority)
# A fresh client entry runs the shared boot water settle (#1210), about 170 s
# under ASan. Scale only the sanitizer build; other builds keep 180 s and 600 s.
set(_render_runner_asan_args)
set(_render_runner_ctest_timeout 600)
if(LUMINUMBRA_ENABLE_ASAN)
    set(_render_runner_asan_args --process-timeout 540)
    set(_render_runner_ctest_timeout 1200)
    # One shared setup would join all the runners into a single shard. Rotate
    # through three independent fixtures, each with its own writable root.
    set(_render_asset_suffixes "" "-2" "-3")
    # Start the serial GL work while the second CTest slot still has other work.
    set(_render_runner_priority COST 1)
endif()
foreach(case IN ITEMS
    "RenderTraversalIntegrated;test_traversal_twice"
    "RenderWorkloadSaveLoadIntegrated;test_v4_save_load_success"
    "RenderWorkloadNoAudioIntegrated;test_v4_no_audio_success"
    "RenderBenchmarkStreamRadiusRefusal;test_stream_radius_refusal"
    "RenderEscapingAudioRefusal;test_escaping_audio_refusal"
    "RenderAbsoluteTextureRefusal;test_absolute_texture_refusal"
    "RenderParentRelativeTextureRefusal;test_parent_relative_texture_refusal"
    "RenderSceneConfigSeparateRefusal;test_scene_config_separate_refusal"
    "RenderSceneConfigAssignmentRefusal;test_scene_config_assignment_refusal"
    "RenderExistingWorldOptionFormsRefusal;test_existing_world_option_forms_refusal"
    "RenderTraversalDurationOptionFormsRefusal;test_traversal_duration_option_forms_refusal"
    "RenderCaptureOptionMissingValuesRefusal;test_capture_option_missing_values_refusal"
    "RenderTraversalOwnerOptionFormsRefusal;test_traversal_owner_option_forms_refusal"
    "RenderBenchmarkImplicitCreationFailure;test_implicit_creation_failure"
    "RenderBenchmarkMeasuredFrameBounds;test_v2_measured_frame_bounds"
    "RenderBenchmarkIsolationSubmission;test_isolation_submission_reporting"
    "RenderBenchmarkOverrideCollection;test_gl_debug_override_collection"
    "RenderTraversalEmbeddedPresetRefusal;test_embedded_preset_refusal")
    list(GET case 0 test_name)
    list(GET case 1 test_method)
    if(LUMINUMBRA_ENABLE_ASAN)
        list(POP_FRONT _render_asset_suffixes _render_asset_suffix)
        list(APPEND _render_asset_suffixes "${_render_asset_suffix}")
    endif()
    set(_render_assets "${CMAKE_BINARY_DIR}/test-artifacts/render-synthetic-content${_render_asset_suffix}")
    set(_render_fixture "render_benchmark_assets${_render_asset_suffix}")
    if(NOT TEST RenderBenchmarkAssets${_render_asset_suffix})
        add_test(NAME RenderBenchmarkAssets${_render_asset_suffix} COMMAND "${Python3_EXECUTABLE}"
            ${CMAKE_SOURCE_DIR}/tools/perf/synthetic_render_content.py --root "${_render_assets}")
        set_tests_properties(RenderBenchmarkAssets${_render_asset_suffix} PROPERTIES
            FIXTURES_SETUP ${_render_fixture} TIMEOUT 30 ${_render_runner_priority})
    endif()
    add_test(NAME ${test_name} COMMAND "${Python3_EXECUTABLE}"
        ${CMAKE_SOURCE_DIR}/tools/perf/test_render_runner.py
        --client $<TARGET_FILE:luminumbra_client_app>
        --source ${CMAKE_SOURCE_DIR}
        --assets "${_render_assets}"
        --artifacts ${CMAKE_BINARY_DIR}/test-artifacts/render-runner
        ${_render_runner_asan_args}
        RenderRunnerTests.${test_method})
    set_tests_properties(${test_name} PROPERTIES TIMEOUT ${_render_runner_ctest_timeout}
        FIXTURES_REQUIRED ${_render_fixture} ${_render_runner_priority}
        RESOURCE_LOCK luminumbra_gl_context)
endforeach()
