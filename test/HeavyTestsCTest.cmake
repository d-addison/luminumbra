# Label only the reviewed heavy cases; quick world-opening refusals stay light.
# The TEST_LIST variables are populated by the preceding GoogleTest discovery includes.
# COST hints use measured ASan seconds, rounded to the upper observed duration.
# They prioritize long cases in fresh build trees without changing selection.
# Partial builds may not have discovered every target. A defined list, including
# an empty one, must still contain its reviewed cases before properties change.
if(DEFINED LUMINUMBRA_WORLD_OPEN_TESTS)
    foreach(_lum_heavy_variant IN ITEMS Disabled Enabled)
        set(_lum_heavy_name
            "ActiveRegions/SimBudgetWorldParity.Populated3600TicksPreserveWorldHashAndReplayWork/${_lum_heavy_variant}")
        list(FIND LUMINUMBRA_WORLD_OPEN_TESTS "${_lum_heavy_name}" _lum_heavy_index)
        if(_lum_heavy_index EQUAL -1)
            message(FATAL_ERROR "Reviewed heavy correctness case missing: ${_lum_heavy_name}")
        endif()
        # CTest's handler appends LABELS; CMake's TEST object API is unavailable here.
        set_tests_properties("${_lum_heavy_name}" PROPERTIES LABELS heavy COST 830)
    endforeach()
    unset(_lum_heavy_index)
    unset(_lum_heavy_name)
    unset(_lum_heavy_variant)
endif()

foreach(_lum_case IN LISTS common_tests_TESTS)
    if(_lum_case MATCHES "^FarWorldDrift[.]")
        set_tests_properties("${_lum_case}" PROPERTIES LABELS "streaming")
    endif()
endforeach()
unset(_lum_case)

foreach(_lum_case IN LISTS native_plugin_loader_test_TESTS frontier_gates_test_TESTS)
    if(_lum_case MATCHES "^(NativeAbi|LuaApiManifest)[.]")
        set_tests_properties("${_lum_case}" PROPERTIES TIMEOUT 30)
    endif()
endforeach()
unset(_lum_case)

foreach(_lum_case IN LISTS render_smoke_test_TESTS frame_audio_state_test_TESTS)
    if(_lum_case MATCHES "^BiomeEnvironment[.]")
        set_tests_properties("${_lum_case}" PROPERTIES TIMEOUT 30)
    endif()
endforeach()
unset(_lum_case)

# This case draws every mesh level of every shipped tree against its full-detail views.
# It spends 11 CPU seconds in software rendering and takes 19 to 30 on a busy host,
# where the other canopy cases take under seven. They keep the 30-second bound.
if(DEFINED canopy_render_test_TESTS)
    set(_lum_case "CanopyRender.GeneratedTreesQualifyWithTheirOwnTexturesAndNoPack")
    list(FIND canopy_render_test_TESTS "${_lum_case}" _lum_index)
    if(_lum_index EQUAL -1)
        message(FATAL_ERROR "Reviewed canopy case missing: ${_lum_case}")
    endif()
    set_tests_properties("${_lum_case}" PROPERTIES TIMEOUT 120)
    unset(_lum_index)
    unset(_lum_case)
endif()

# These long cases remain light. Add only COST, preserving all other properties.
foreach(_lum_cost_case IN ITEMS
    "far_lod_worker_test_TESTS;FarLodWorker.CameraRegionCoveragePreservesLiveTerrainAndWaterOwnership;180"
    "common_tests_TESTS;FarWorldCaveSelection.ProductionFacadeAdjacentTilesShareBordersHalosAndVerticalBrickSamples;125"
    "common_tests_TESTS;WaterDeterminism.WaterResolutionMigrationConvergesAtLoadBothWays;120")
    list(GET _lum_cost_case 0 _lum_cost_test_list)
    list(GET _lum_cost_case 1 _lum_cost_name)
    list(GET _lum_cost_case 2 _lum_cost_seconds)
    if(NOT DEFINED ${_lum_cost_test_list})
        continue()
    endif()
    list(FIND ${_lum_cost_test_list} "${_lum_cost_name}" _lum_cost_index)
    if(_lum_cost_index EQUAL -1)
        message(FATAL_ERROR "Reviewed long correctness case missing: ${_lum_cost_name}")
    endif()
    set_tests_properties("${_lum_cost_name}" PROPERTIES COST "${_lum_cost_seconds}")
endforeach()
unset(_lum_cost_index)
unset(_lum_cost_seconds)
unset(_lum_cost_name)
unset(_lum_cost_test_list)
unset(_lum_cost_case)
