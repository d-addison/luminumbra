#!/usr/bin/env python3
"""Conservative PR path gate and standalone coverage for Python tooling."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import fnmatch
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import signal
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed


# Only reviewed, test-backed files may skip native builds. New files require
# an explicit coverage decision; directory membership never grants an exemption.
PYTHON_TESTS = (
    "tools/test_visual_critique.py",
    "tools/test_capture_repetition.py",
    "tools/test_placement_repetition.py",
    "tools/test_frame_defects.py",
    "tools/test_world_anomaly_report.py",
    "tools/test_timelapse_critique.py",
    "tools/test_timelapse_verdict.py",
    "tools/test_visual_critique_gate.py",
    "tools/gates/test_temporal_montages.py",
    "tools/gates/test_temporal_capture.py",
    "tools/blender/authoring/extension_tests/test_recipes.py",
    "tools/blender/authoring/extension_tests/test_recipe_operator.py",
    "test/sdk/test_installed_sdk.py",
    "tools/gates/test_temporal_assembly.py",
    "tools/gates/test_shader_scenes.py",
    "tools/test_frozen_terrain_presets.py",
    "tools/test_land_look_limits.py",
    "tools/roadmap/test_generate_roadmap.py",
    "test/tools/test_regenerate_region_fixtures.py",
    "tools/gates/test_diagnostic_rois.py",
    "tools/gates/test_diagnostic_checks.py",
    "tools/gates/test_diagnostic_capture.py",

    "tools/ci/test_compile_shaders.py",
    "tools/ci/test_shader_sources.py",
    "tools/ci/test_shader_module_cache.py",
    "tools/ci/test_ui_layout_contract.py",
    "tools/ci/test_rmlui_source.py",
    "tools/ci/test_dependency_source.py",
    "tools/ci/test_rmlui_source_cancellation.py",
    "tools/ci/test_local_rmlui_recipe.py",
    "tools/gates/test_station_discovery.py",
    "tools/gates/test_common_library_isa.py",
    "tools/gates/test_visual_lint.py",
    "test/tools/test_runtime_config_contract.py",
    "test/tools/test_server_discovery_wiring.py",
    "test/tools/test_play_together_wiring.py",
    "test/tools/test_inline_texture_qualification.py",
    "test/tools/test_graphics_ui_contract.py",
    "test/tools/test_platform_services_contract.py",
    "test/tools/test_frame_pacing_contract.py",
    "test/tools/test_win32_macro_identifiers.py",
    "test/tools/test_fixture_shebangs.py",
    "tools/ci/test_git_argv_braces.py",
    "test/tools/test_strict_warning_regex_guard.py",
    "tools/ci/test_bare_bash_argv.py",
    "tools/ci/test_undefined_names.py",
    "test/tools/check_audio_shutdown_contract.py",
    "test/tools/test_frame_audio_state_contract.py",
    "tools/ci/test_audio_propagation_metrics.py",
    "test/tools/check_profiler_contract.py",
    "test/persistence/test_world_entry_filesystem_wiring.py",
    "test/rendering/test_frame_attribution_wiring.py",
    "test/rendering/test_transparency_motion_plan.py",
    "tools/ci/test_replay_workspace.py",
    "test/rendering/test_upload_budget_wiring.py",
    "test/rendering/test_particle_motion_wiring.py",
    "test/rendering/test_cave_flourish_world_reset_contract.py",
    "test/rendering/test_foliage_motion_wiring.py",
    "test/rendering/test_gl_name_scan_wiring.py",
    "test/rendering/test_lighting_adr.py",
    "tools/ci/test_ci_paths.py",
    "tools/ci/test_ratchet.py",
    "tools/ci/test_check_literal_arrays.py",
    "tools/ci/test_check_naming.py",
    "tools/ci/test_check_python_text_encoding.py",
    "tools/ci/test_strict_ratchet.py",
    "tools/ci/test_check_shader_refs.py",
    "tools/ci/test_asan_shards.py",
    "tools/ci/test_ctest_shards.py",
    "tools/ci/test_windows_split.py",
    "tools/ci/test_windows_handoff.py",
    "tools/ci/test_ctest_headroom.py",
    "tools/ci/test_job_headroom.py",
    "tools/ci/test_workflow_policy.py",
    "tools/ci/test_package_cache.py",
    "tools/ci/test_ci_image.py",
    "tools/ci/test_devel_health.py",
    "tools/ci/test_devel_issue_sync.py",
    "tools/ci/test_gns_loopback.py",
    "tools/ci/test_checklist_xref.py",
    "tools/ci/test_self_hosted_admission.py",
    "tools/ci/test_self_hosted_listener.py",
    "tools/ci/test_subprocess_env_inherit.py",
    "tools/ci/test_wallclock_waits.py",
    "tools/ci/test_load_sensitive_tests.py",
    "tools/ci/test_replay_source_contract.py",
    "tools/ci/test_engine_game_boundary.py",
    "tools/ci/test_source_lists.py",
    "tools/ci/test_public_api.py",
    "tools/ci/test_workflow_ccache_provisioning.py",
    "tools/ci/test_workflow_fast_linker.py",
    "tools/ci/test_local_build_defaults.py",
    "tools/ci/test_msvc_environment_reads.py",
    "tools/ci/test_engine_version_scan.py",
    "test/tools/test_region_fixture_capture_contract.py",
    "test/tools/test_foliage_completion_publication.py",

    "tools/ci/test_terrain_shader_contract.py",
    "tools/ci/test_terrain_winding_contract.py",
    "tools/ci/test_vertex_format_contract.py",
    "tools/ci/test_water_mesh_contract.py",
    "tools/ci/test_storm_lighting.py",
    "tools/ci/test_shader_hash_contract.py",
    "tools/ci/test_cache_retention.py",
    "tools/ci/test_ccache_report.py",
    "tools/ci/test_check_acceptance_matrix.py",
    "tools/ci/test_check_v03_receipt.py",
    "tools/ci/test_check_docs.py",
    "tools/ci/test_support_flow_contract.py",
    "tools/ci/test_check_client_hidden_window.py",
    "tools/ci/test_check_workflow_trusted_checkout.py",
    "tools/ci/test_changed_tus.py",
    "tools/ci/test_offline_deps.py",
    "tools/ci/test_glad_reproducible.py",
    "tools/ci/test_fault_injection.py",
    "tools/ci/test_jolt_startup.py",
    "tools/ci/test_local_check_contracts.py",
    "tools/ci/test_cmake_minimum_floor.py",
    "tools/ci/test_check_ctest_junit.py",
    "tools/ci/test_containment_link_closure.py",
    "tools/ci/test_shared_test_sources.py",
    "tools/ci/test_first_party_exceptions.py",
    "tools/ci/test_qualification_capture.py",
    "tools/ci/test_compare_ambient_receipts.py",
    "tools/ci/test_qualify_prefab_runtime.py",
    "tools/static_preview/test_run_software_gl.py",
    "tools/static_preview/test_refusal_filesystem_calls.py",
    "tools/ci/test_slowest_tests.py",
    "tools/ci/test_validate_performance_measurement.py",
    "tools/ci/test_validate_assets.py",
    "tools/ci/test_validate_public_tree.py",
    "tools/ci/test_validate_visual_catalog.py",
    "tools/ci/test_tidy_cache.py",
    "tools/ci/test_check_tidy_suppressions.py",
    "tools/ci/test_check_pinned_source_links.py",
    "tools/ci/test_check_range_for_temporaries.py",
    "tools/ci/test_check_json_string_view_compare.py",
    "tools/ci/test_replaced_allocation_family.py",
    "tools/ci/test_check_relative_includes.py",
    "tools/ci/test_check_python_floor.py",
    "tools/ci/test_wmain_municode.py",
    "tools/ci/test_text_input_codepoints.py",
    "tools/perf/test_capture_active_regions.py",
    "tools/perf/test_capture_regional_cadence.py",
    "tools/perf/test_check_active_regions.py",
    "tools/perf/test_check_active_region_records.py",
    "tools/perf/test_capture_sim_budget.py",
    "tools/perf/test_active_region_scale.py",
    "tools/perf/test_field_page_evidence.py",
    "tools/perf/test_check_active_region_tour.py",
    "tools/perf/test_capture_active_region_tour.py",
    "tools/perf/test_storm_reload_evidence.py",
    "tools/perf/test_capture_deferred_stack.py",
    "tools/perf/test_check_gl_debug_log.py",
    "tools/perf/test_check_gpu_pass_timing.py",
    "tools/perf/test_check_shader_cache_evidence.py",
    "tools/perf/test_check_shader_cache_identity.py",
    "tools/perf/test_compare_runtime_boot.py",
    "tools/perf/test_run_shader_cache_identity.py",
    "tools/perf/test_check_residency.py",
    "tools/perf/test_check_soak_drift.py",
    "tools/perf/test_v1_soak_bar.py",
    "tools/perf/test_fixture_hash.py",
    "tools/perf/test_foliage_evidence.py",
    "tools/perf/test_far_world_report.py",
    "tools/gates/test_far_ladder_oracle.py",
    "tools/perf/test_perf.py",
    "tools/perf/test_profile.py",
    "tools/perf/test_coarse_vertex_wiring.py",
    "tools/perf/test_step_marker_processes.py",
    "tools/perf/test_plan_qualification.py",
    "tools/perf/test_prepare_server_comparison.py",
    "tools/perf/test_reference_workloads.py",
    "tools/perf/test_regional_admission_report.py",
    "tools/perf/test_render_budget.py",
    "tools/perf/test_render_contract.py",
    "tools/perf/test_far_budget.py",
    "tools/perf/test_far_budget_world_specs.py",
    "tools/perf/test_run_far_budget.py",
    "tools/perf/test_render_runner_evidence.py",
    "tools/perf/test_render_crash_capture.py",
    "tools/perf/test_run_qualification.py",
    "tools/perf/test_sim_budget_gate.py",
    "tools/perf/test_report_perf_levers.py",
    "tools/perf/test_report_sim_budget.py",
    "tools/perf/test_summarize_process_receipts.py",
    "tools/perf/test_terrain_aov_paths.py",
    "tools/perf/test_terrain_aovs.py",
    "tools/release/test_sbom.py",
    "tools/release/test_sbom_schema.py",
    "tools/release/test_source_release_rehearsal.py",
    "tools/release/test_sbom_requirements.py",
    "tools/release/test_validate_package.py",
    "tools/release/test_packaging_policy.py",
    "tools/release/test_verify_release.py",
    "tools/release/test_release_cut.py",
    "tools/release/test_release_notes.py",
    "tools/release/test_release_signing.py",
    "tools/release/test_release_records.py",
    "tools/release/test_native_smoke.py",
    "tools/release/test_check_binary_identity.py",
    "tools/release/test_validate_release_gates.py",
    "tools/security/test_audit_sbom.py",
    "tools/release/test_v1_milestone_gate.py",
    "tools/release/test_cross_platform_determinism.py",
    "tools/assets/test_acquire.py",
    "tools/assets/test_check_provenance.py",
    "tools/assets/test_character_kit.py",
    "tools/assets/test_fit_matrix.py",
    "tools/assets/test_grip_profile.py",
    "tools/assets/test_pose_samples.py",
    "tools/assets/test_refusal_cases.py",
    "tools/assets/test_render_item_pictures.py",
    "tools/assets/test_review_pairs.py",
    "tools/assets/test_solid_mass.py",
    "tools/golden_path/test_evidence.py",
    "tools/golden_path/test_workflow.py",
    "tools/golden_path/test_tracks.py",
    "tools/assets/test_validate_prop_container.py",
    "tools/audio/test_bank_validate.py",
    "tools/audio/test_loudness_spectral_reference.py",
    "tools/audio/test_validate_acoustic_materials.py",
    "tools/audio/test_check_audio_hygiene.py",
    "tools/audio/test_validate_audio_pack.py",
    "tools/ui/test_l10n_a11y.py",
    "tools/persistence/test_save_receipt.py",
    "tools/persistence/test_recovery_durability_evidence.py",
    "tools/persistence/test_powerloss_model.py",
    "tools/persistence/test_recovery_cell_validator.py",
    "tools/persistence/test_recovery_qualification_runner.py",
    "tools/rendering/acceptance/test_scene_matrix.py",
    "tools/rendering/acceptance/test_lighting_baseline.py",
    "tools/ci/test_vendor_hermetic.py",
    "test/static_preview/test_runtime_closure.py",
    "test/static_preview/test_shader_install_closure.py",
    "test/tools/test_region_authority_wiring.py",
    "tools/blender/authoring/probes/test_probes.py",
)
PYTHON_MODULES = {
    "tools/ci/check_public_api.py",
    "tools/ci/public_api_snapshot.py",
    "tools/ci/check_python_floor.py",
    "tools/gates/build-visual-sweep-montages.py",
    "tools/gates/shader-scenes.py",
    "tools/gates/visual_lint.py",
    "tools/regenerate_region_fixtures.py",
    "tools/gates/check-temporal-capture.py",
    "tools/gates/check-diagnostic-capture.py",

    "tools/ci/compile_shaders.py",
    "tools/ci/reflect_shader.py",
    "tools/ci/rmlui_source.py", "tools/ci/dependency_source.py",
    "tools/ci/check_acceptance_matrix.py",
    "tools/ci/check_v03_receipt.py",
    "tools/ci/ci_paths.py", "tools/ci/ci_shell.py", "tools/ci/fault_paths.py",
    "tools/ci/hang_guard.py", "tools/ci/check_docs.py",
    "tools/ci/check_client_hidden_window.py",
    "tools/ci/check_workflow_trusted_checkout.py",
    "tools/ci/self_hosted_admission.py",
    "tools/ci/self_hosted_listener.py",
    "tools/ci/qualify_self_hosted.py",
    "tools/ci/devel_health.py",
    "tools/ci/devel_issue_sync.py",
    "tools/ci/checklist_xref.py",
    "tools/ci/ratchet.py", "tools/ci/check_naming.py", "tools/ci/check_shader_refs.py",
    "tools/ci/check_literal_arrays.py",
    "tools/ci/check_python_text_encoding.py",
    "tools/ci/strict_ratchet.py",
    "tools/ci/check_pinned_source_links.py",
    "tools/ci/check_range_for_temporaries.py",
    "tools/ci/check_json_string_view_compare.py",
    "tools/ci/check_relative_includes.py",
    "tools/ci/check_python_floor.py",
    "tools/ci/changed_tus.py", "tools/ci/offline_deps.py", "tools/ci/path_safety.py",
    "tools/ci/check_ctest_junit.py", "tools/ci/ctest_headroom.py", "tools/ci/job_headroom.py", "tools/ci/slowest_tests.py",
    "tools/ci/ccache_report.py",
    "tools/ci/validate_performance_measurement.py",
    "tools/ci/validate_public_tree.py", "tools/ci/validate_visual_catalog.py",
    "tools/perf/capture_active_regions.py", "tools/perf/check_active_regions.py",
    "tools/perf/capture_active_region_tour.py", "tools/perf/check_active_region_tour.py",
    "tools/perf/capture_regional_cadence.py",
    "tools/perf/check_residency.py", "tools/perf/check_sim_budgets.py",
    "tools/perf/check_gpu_pass_timing.py",
    "tools/perf/check_soak_drift.py",
    "tools/perf/v1_soak_bar.py",
    "tools/perf/check_shader_cache_evidence.py",
    "tools/perf/check_shader_cache_identity.py",
    "tools/perf/compare_runtime_boot.py",
    "tools/perf/run_shader_cache_identity.py",
    "tools/perf/capture_deferred_stack.py",
    "tools/perf/propose_sim_budgets.py", "tools/perf/sim_budget_compare.py",
    "tools/perf/report_perf_levers.py",
    "tools/perf/report_sim_budget.py",
    "tools/perf/sim_budget_io.py", "tools/perf/render_budget.py",
    "tools/perf/active_region_scale.py",
    "tools/perf/field_page_evidence.py",
    "tools/perf/storm_reload_evidence.py",
    "tools/perf/far_budget.py", "tools/perf/run_far_budget.py",
    "tools/perf/fixture_paths.py",
    "tools/perf/capture_identity.py",
    "tools/perf/reference_workloads.py",
    "tools/perf/regional_admission_report.py",
    "tools/perf/far_world_report.py",
    "tools/gates/far_ladder_oracle.py",
    "tools/perf/inspect_terrain_aovs.py", "tools/perf/validate_foliage_evidence.py",
    "tools/perf/validate_render_capture.py",
    "tools/release/generate_sbom.py", "tools/release/validate_sbom.py",
    "tools/release/verify_release.py", "tools/release/validate_release_gates.py",
    "tools/release/release_cut.py", "tools/release/release_records.py",
    "tools/release/release_notes.py",
    "tools/release/authenticode.py", "tools/release/release_signing.py",
    "tools/release/signing_fixtures.py",
    "tools/release/native_smoke.py",
    "tools/release/check_binary_identity.py",
    "tools/release/resolve_release_target.py",
    "tools/security/audit_sbom.py",
    "tools/release/v1_milestone_gate.py",
    "tools/release/cross_platform_determinism.py",
    "tools/assets/acquire.py",
    "tools/assets/check_provenance.py",
    "tools/assets/validate_prop_container.py",
    "tools/audio/bank_validate.py", "tools/audio/validate_acoustic_materials.py",
    "tools/audio/loudness_spectral_reference.py",
    "tools/audio/check_audio_hygiene.py",
    "tools/audio/validate_audio_pack.py",
    "tools/ui/check_l10n_a11y.py",
    "tools/persistence/save_receipt.py",
    "tools/persistence/recovery_durability_evidence.py",
    "tools/persistence/powerloss_model.py",
    "tools/persistence/recovery_cell_validator.py",
    "tools/persistence/recovery_qualification_runner.py",
    "tools/rendering/acceptance/scene_matrix.py",
    "tools/rendering/acceptance/lighting_baseline.py",
}
# blender-authoring.yml covers these explicit files on Linux and Windows.
# The service implementation, package/launch scripts and prefab fixture stay on
# the build path: qualify_prefab_runtime.py ships/drives them with native tools.
AUTHORING_PYTHON_FILES = {
    "tools/blender/authoring/extension/recipes.py",
    "tools/blender/authoring/extension/viewport_math.py",
    "tools/blender/authoring/extension/viewport_adapter_state.py",
    "tools/blender/authoring/extension/viewport_generation.py",
    "tools/blender/authoring/extension_tests/test_recipes.py",
    "tools/blender/authoring/extension_tests/test_state.py",
    "tools/blender/authoring/extension_tests/test_viewport_math.py",
    "tools/blender/authoring/extension_tests/test_viewport_adapter_state.py",
    "tools/blender/authoring/extension_tests/test_viewport_generation.py",
    "tools/blender/authoring/extension_tests/test_evaluated_asset.py",
    "tools/blender/authoring/extension_tests/test_profile.py",
    "tools/blender/authoring/extension_tests/test_session_cleanup.py",
    "tools/blender/authoring/service/tests/test_meshgen_contracts.py",
    "tools/blender/authoring/service/tests/test_meshgen_config.py",
    "tools/blender/authoring/service/tests/test_meshgen_toolchain.py",
    "tools/blender/authoring/service/tests/test_prefab.py",
    "tools/blender/authoring/service/tests/test_service.py",
    "test/viewport/test_windows_process.py", "test/viewport/fixture_child.py",
    "test/viewport/test_client.py", "test/viewport/probe_windows_file_io.py",
    "test/viewport/test_shared_file_io.py", "test/viewport/test_transport.py",
    "test/viewport/test_plane_validation.py", "test/viewport/client_fixture.py",
    "test/viewport/probe_windows_client.py",
}
PYTHON_SELF_CHECKS = {
    "tools/visual_critique.py": (
        "tools/test_visual_critique.py", "tools/test_visual_critique_gate.py",
        "tools/test_capture_repetition.py",
    ),
    "tools/capture_repetition.py": ("tools/test_capture_repetition.py",),
    "tools/test_capture_repetition.py": ("tools/test_capture_repetition.py",),
    "tools/placement_repetition.py": ("tools/test_placement_repetition.py",),
    "tools/test_placement_repetition.py": ("tools/test_placement_repetition.py",),
    "tools/frame_defects.py": ("tools/test_frame_defects.py",),
    "tools/test_frame_defects.py": ("tools/test_frame_defects.py",),
    "tools/test_visual_critique.py": ("tools/test_visual_critique.py",),
    "tools/test_visual_critique_gate.py": ("tools/test_visual_critique_gate.py",),
    "tools/timelapse_critique.py": ("tools/test_timelapse_critique.py",),
    "tools/test_timelapse_critique.py": ("tools/test_timelapse_critique.py",),
    "tools/test_timelapse_verdict.py": ("tools/test_timelapse_verdict.py",),
    "tools/timelapse.py": ("tools/timelapse.py", "--selftest"),
    "tools/roadmap/generate_roadmap.py": ("tools/roadmap/test_generate_roadmap.py",),
    "tools/roadmap/test_generate_roadmap.py": ("tools/roadmap/test_generate_roadmap.py",),
    "tools/check_sdf_contract_doc.py": ("tools/check_sdf_contract_doc.py",),
    "tools/check_runtime_data_manifest.py": ("tools/check_runtime_data_manifest.py",),
    "tools/gates/build-visual-sweep-montages.py": ("tools/gates/test_visual_sweep_montages.py",),
    "tools/gates/test_visual_sweep_montages.py": ("tools/gates/test_visual_sweep_montages.py",),
    "tools/blender/geonodes_bake_core.py": ("tools/blender/test_geonodes_bake.py",),
    "tools/blender/test_geonodes_bake.py": ("tools/blender/test_geonodes_bake.py",),
    "tools/blender/validate_glb.py": (
        "tools/blender/test_validate_glb.py",
        "tools/blender/test_validate_glb_kit.py",
        "tools/assets/test_validate_creature.py",
    ),
    "tools/blender/test_validate_glb.py": ("tools/blender/test_validate_glb.py",),
    "tools/blender/test_validate_glb_kit.py": ("tools/blender/test_validate_glb_kit.py",),
    "tools/blender/qualify_exports.py": ("tools/blender/test_qualify_exports.py",),
    "tools/blender/test_qualify_exports.py": ("tools/blender/test_qualify_exports.py",),
    "tools/assets/physical_materials.py": ("tools/assets/test_physical_materials.py",),
    "tools/assets/test_physical_materials.py": ("tools/assets/test_physical_materials.py",),
    "tools/assets/validate_creature.py": ("tools/assets/test_validate_creature.py",),
    "tools/assets/test_validate_creature.py": ("tools/assets/test_validate_creature.py",),
    "tools/assets/asset_kit.py": ("tools/assets/test_asset_kit.py", "tools/assets/test_cover_surface.py"),
    "tools/assets/cover_surface.py": ("tools/assets/test_cover_surface.py",),
    "tools/assets/test_cover_surface.py": ("tools/assets/test_cover_surface.py",),
    "tools/assets/test_asset_kit.py": ("tools/assets/test_asset_kit.py",),
    "tools/assets/matlib.py": ("tools/assets/test_matlib.py",),
    "tools/assets/test_matlib.py": ("tools/assets/test_matlib.py",),
    "tools/assets/character_look_check.py": ("tools/assets/test_character_look_check.py",),
    "tools/assets/character_runtime.py": ("tools/assets/test_character_look_check.py",),
    "tools/assets/test_character_look_check.py": ("tools/assets/test_character_look_check.py",),
    "tools/assets/ground_textures.py": ("tools/assets/test_ground_textures.py",),
    "tools/assets/ground_preview.py": ("tools/assets/test_ground_textures.py",),
    "tools/assets/test_ground_textures.py": ("tools/assets/test_ground_textures.py",),
    "tools/blender/validate_fracture.py": ("tools/blender/test_validate_fracture.py",),
    "tools/blender/test_validate_fracture.py": ("tools/blender/test_validate_fracture.py",),
    "test/fixtures/fracture/make_fracture_fixture.py": ("tools/blender/test_validate_fracture.py",),
}


def python_self_check_commands() -> set[tuple[str, ...]]:
    """Split script-only registrations; preserve commands with option arguments."""
    commands = set()
    for command in PYTHON_SELF_CHECKS.values():
        if all(argument.endswith(".py") for argument in command):
            commands.update((path,) for path in command)
        else:
            commands.add(command)
    return commands


BUILD_PREFIXES = (
    "src/", "include/", "test/", "cmake/", "res/", "data/", "config/",
    "worlds/", "vendor/", "third_party/", "vcpkg/", "deps/", ".github/workflows/",
)
BUILD_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".cmake"}
DOC_SUFFIXES = {".md", ".rst", ".txt", ".json", ".yaml", ".yml", ".png", ".jpg", ".jpeg", ".svg", ".pdf", ".css", ".js", ".html"}


COVERED_PYTHON_FILES = (
    set(PYTHON_TESTS) | PYTHON_MODULES
    | AUTHORING_PYTHON_FILES | PYTHON_SELF_CHECKS.keys()
)

# CI infrastructure and executable test/validation entrypoints cannot exempt
# themselves from native qualification. Keep this ahead of the Python allowlist.
CI_PREFIXES = ("tools/ci/", ".github/workflows/", "scripts/", "tools/sdk/", "test/sdk/")
CI_ENTRYPOINTS = (
    set(PYTHON_TESTS)
    | {command[0] for command in python_self_check_commands()}
    | {
        "tools/gates/check-temporal-capture.py",
        "tools/gates/check-diagnostic-capture.py",
        "tools/assets/acquire.py", "tools/assets/check_provenance.py", "tools/blender/authoring/probes/run.py",
        "tools/ui/check_l10n_a11y.py",
        "tools/assets/test_kit_lod_visual.py",
        "tools/gates/shader-scenes.py",
        "tools/check_runtime_data_manifest.py", "tools/check_sdf_contract_doc.py",
        "tools/world_anomaly_report.py",
        "tools/config_codegen.py", "tools/perf/capture_sim_budget.py",
        "tools/perf/capture_active_regions.py", "tools/perf/check_active_regions.py",
        "tools/perf/capture_active_region_tour.py", "tools/perf/check_active_region_tour.py",
        "tools/perf/capture_regional_cadence.py",
        "tools/perf/capture_deferred_stack.py",
        "tools/perf/check_sim_budgets.py", "tools/perf/fixture_hash.py",
        "tools/perf/perf.py", "tools/perf/propose_sim_budgets.py",
        "tools/perf/report_perf_levers.py",
        "tools/perf/report_sim_budget.py",
        "tools/release/generate_sbom.py", "tools/release/validate_package.py",
        "tools/release/validate_sbom.py", "tools/release/validate_release_gates.py",
        "tools/release/verify_release.py",
        "tools/release/release_cut.py", "tools/release/release_records.py",
        "tools/release/release_notes.py",
        "tools/release/authenticode.py", "tools/release/release_signing.py",
        "tools/release/signing_fixtures.py",
        "tools/release/native_smoke.py",
        "tools/release/check_binary_identity.py",
        "tools/release/resolve_release_target.py",
        "tools/release/v1_milestone_gate.py",
        "tools/release/cross_platform_determinism.py",
    }
    | {path for path in AUTHORING_PYTHON_FILES
       if "/tests/" in path or "/extension_tests/" in path or "/test_" in path}
)


# Exact membership only: UI primitives do not open worlds or drive simulation.
# New documentation, tooling and client files require a separate review.
HEAVY_EXEMPT_FILES = {
    "README.md", "LICENSE", "docs/index.md", "docs/development.md",
    "src/luminumbra_client/ui/components/common/Button.cpp",
    "src/luminumbra_client/ui/components/common/Button.h",
    "src/luminumbra_client/ui/components/common/Panel.cpp",
    "src/luminumbra_client/ui/components/common/Panel.h",
}


def needs_heavy(path: str) -> bool:
    return path not in HEAVY_EXEMPT_FILES


def needs_server_perf(path: str) -> bool:
    # Server measurements share the common runtime, fixtures and build inputs.
    # Client world code stays sensitive; other client implementation is unlinked.
    item = PurePosixPath(path)
    if (path.startswith("src/luminumbra_client/world/")
            or item.suffix.lower() == ".cmake"
            or item.name in {"CMakeLists.txt", "CMakePresets.json"}):
        return True
    if path.startswith(("docs/", "src/luminumbra_client/")):
        return False
    # The comparison runs tools/perf and persistence receipts; other reviewed
    # Python and documentation cannot change the server binary or its fixture.
    if not needs_native(path) and not path.startswith(SERVER_PERF_PYTHON_PREFIXES):
        return False
    if path in {"README.md", "CONTRIBUTING.md", "LICENSE", ".editorconfig"}:
        return False
    # Unknown inputs stay on the measurement path, including new tooling.
    return True


def covered_python(path: str) -> bool:
    return path in COVERED_PYTHON_FILES


def needs_cpp(path: str) -> bool:
    item = PurePosixPath(path)
    if path.startswith(CI_PREFIXES) or path in CI_ENTRYPOINTS:
        return True
    if covered_python(path):
        return False
    if path.startswith(BUILD_PREFIXES) or item.suffix.lower() in BUILD_SUFFIXES:
        return True
    if item.name in {"CMakeLists.txt", "CMakePresets.json", "vcpkg.json", "vcpkg-configuration.json"}:
        return True
    if path.startswith("docs/") and item.suffix.lower() in DOC_SUFFIXES:
        return False
    if item.suffix.lower() in {".md", ".rst"} and (len(item.parts) == 1 or path.startswith(".github/")):
        return False
    if path in {"Doxyfile", "LICENSE", ".gitignore", ".editorconfig"}:
        return False
    return True


# Reviewed Python that a native configure, build, generator or install step
# names. These keep the native lanes even though their standalone suites cover
# the logic: they can change compiled sources or the data native tests read.
NATIVE_PYTHON_INPUTS = frozenset({
    "tools/assets/acquire.py", "tools/check_runtime_data_manifest.py", "tools/blender/validate_glb.py",
    "test/fixtures/fracture/make_fracture_fixture.py", "test/tools/check_audio_shutdown_contract.py",
    "test/fixtures/world_content/kit_browser.py", "test/fixtures/world_content/kit_materials.py",
    "test/fixtures/world_content/world_kit.py",
    "tools/assets/prepare_kit_browser.py", "tools/assets/make_matlib_seed.py",
    "tools/assets/matlib.py", "tools/assets/test_matlib.py", "tools/assets/asset_kit.py", "tools/assets/physical_materials.py",
    "tools/assets/cover_surface.py",
    "tools/ui/check_l10n_a11y.py",
})
SERVER_PERF_PYTHON_PREFIXES = ("tools/perf/", "tools/persistence/")


def needs_native(path: str) -> bool:
    """Whether a path can change C++ compilation, clang-tidy or sanitizer results.

    needs_cpp() also sends reviewed Python suites to the Linux lane because CTest
    registers them. Static analysis, the GNS compile probe and ASan add nothing for
    those files, so covered Python outside CI inputs is native-inert here.
    """
    if path.startswith(CI_PREFIXES) or path in NATIVE_PYTHON_INPUTS:
        return True
    if path.endswith(".py") and covered_python(path):
        return False
    return needs_cpp(path)


RMLUI_CALLER_INPUTS = frozenset({
    "CMakePresets.json", "tools/gates/run-coverage.ps1", "tools/gates/validate-engine-frontier.ps1",
    "README.md", "CONTRIBUTING.md", "docs/development.md", "docs/static-morph-assets.md",
    "docs/performance.md", "docs/index.md", "docs/known-limitations.md", "docs/static-preview.md",
    "docs/dependency-source.md", "docs/ci/local-checks.md", "tools/prefab_runtime/README.md",
})


def needs_python(path: str) -> bool:
    # Standalone Python suites validate workflow and CI configuration files,
    # so CI infrastructure changes run the Python plan as well as native lanes.
    # Source contracts scan engine sources, public headers and target manifests.
    # Keep additions and deletions on the Python lane, including unknown owners.
    source_ratchet = (path.startswith(("src/", "include/"))
                      and (PurePosixPath(path).suffix in {".c", ".cc", ".cpp", ".cxx",
                                                         ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".cmake"}
                           or PurePosixPath(path).name == "CMakeLists.txt"))
    return (source_ratchet or path.endswith(".py") or path.startswith(CI_PREFIXES) or path in RMLUI_CALLER_INPUTS
            or path in {"CMakeLists.txt", "vendor/CMakeLists.txt", "docs/lighting-adr.md",
                        "tools/release/packaging_policy.json", "docs/v1-compatibility-charter.md",
                        "docs/v1-release-candidate-process.md",
                        "res/shaders/g_buffer.vert", "res/shaders/g_buffer.frag",
                        "res/shaders/water.frag",
                        "src/luminumbra_common/world/MarchingCubes.cpp",
                        "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp"}
            or path.startswith("src/luminumbra_common/world/MarchingCubes")
            or path == "src/luminumbra_common/world/FarVolumeMesher.cpp"
            or path in {"src/luminumbra_client/rendering/RenderPipeline.cpp",
                        "src/luminumbra_client/rendering/passes/WaterPass.cpp",
                        "src/luminumbra_client/rendering/passes/WaterPass.h"}
            or path == "tools/gates/baselines/diagnostic-rois.json"
            or path == "tools/release/v1_determinism.json"
            or path == "tools/gates/validate-determinism-matrix.ps1"
            or path == "tools/perf/fixtures/regional-admission-workloads.json"
            or path == "tools/perf/qualification/reference-workloads.v1.json"
            or path == "docs/schemas/reference-workloads.v1.schema.json"
            or path in {"VERSION", "docs/schemas/mod-manifest.v1.schema.json",
                        "docs/schemas/script-package.v1.schema.json"}
            or path == "test/fixtures/world_content/placements.json"
            or path == "tools/rendering/acceptance/world_content_routes.v1.json"
            or path == "tools/rendering/acceptance/lighting_baseline_scenes.json"
            or path in {"vendor/rmlui/rmlui-6.1-source.json", "cmake/rmlui_source.cmake",
                        "vendor/basisu/basisu-v1_60-source.json", "vendor/basisu/CMakeLists.txt"}
            or path.startswith(("cmake/patches/rmlui-", "cmake/patches/basisu-")))


def changed_paths(root: Path, base: str, head: str, *, event: str = "pull_request") -> list[str]:
    # A queue head already combines the candidates with the event's exact base.
    if event != "merge_group":
        base = subprocess.check_output(
            ["git", "merge-base", base, head], cwd=root, text=True, encoding="utf-8"
        ).strip()
    # Disable rename detection so both the deleted source and added destination
    # are classified. NUL separation also preserves unusual filenames.
    result = subprocess.check_output(
        ["git", "diff", "--name-only", "--no-renames", "-z", base, head, "--"], cwd=root
    )
    return [os.fsdecode(path) for path in result.split(b"\0") if path]


def classify(root: Path, event: str, base: str, head: str,
             repository: str, head_repository: str, base_ref: str = "") -> tuple[bool, bool, bool, str]:
    if event not in ("pull_request", "merge_group"):
        return True, True, True, "non_pr_event"
    if base_ref != "devel":
        return True, True, True, "main_or_unknown_base"
    try:
        if not repository or not head_repository or repository != head_repository:
            raise ValueError("fork PR or missing repository identity")
        shallow = subprocess.check_output(
            ["git", "rev-parse", "--is-shallow-repository"], cwd=root, text=True, encoding="utf-8"
        ).strip()
        if shallow != "false":
            raise ValueError("shallow repository or unknown history depth")
        if not base or not head:
            raise ValueError("missing candidate base/head SHA")
        paths = changed_paths(root, base, head, event=event)
        if not paths:
            raise ValueError("empty candidate diff")
    except (OSError, subprocess.CalledProcessError, ValueError) as error:
        print(f"Cannot classify {event} diff; running all lanes: {error}", file=sys.stderr)
        return True, True, True, "classification_uncertain"
    heavy = any(needs_heavy(path) for path in paths)
    # Persistence and other heavy-sensitive tooling must reach native tests even
    # if it used to qualify for a standalone Python route.
    return (heavy or any(needs_cpp(path) for path in paths),
            any(needs_python(path) for path in paths), heavy,
            "heavy_sensitive_paths" if heavy else "reviewed_presentation_or_docs")


def classify_performance(root: Path, event: str, base: str, head: str,
                         repository: str, head_repository: str, base_ref: str) -> bool:
    if event not in ("pull_request", "merge_group") or base_ref != "devel":
        return True
    try:
        if not repository or repository != head_repository or not base or not head:
            raise ValueError("missing or untrusted candidate identity")
        shallow = subprocess.check_output(
            ["git", "rev-parse", "--is-shallow-repository"], cwd=root, text=True, encoding="utf-8",
        ).strip()
        if shallow != "false":
            raise ValueError("shallow repository or unknown history depth")
        paths = changed_paths(root, base, head, event=event)
        if not paths:
            raise ValueError("empty candidate diff")
    except (OSError, subprocess.CalledProcessError, ValueError) as error:
        print(f"Cannot classify {event} diff; running server performance: {error}", file=sys.stderr)
        return True
    return any(needs_server_perf(path) for path in paths)


def classify_native(root: Path, event: str, base: str, head: str,
                    repository: str, head_repository: str, base_ref: str) -> bool:
    """Route static analysis, GNS and ASan; fail open to the native lanes."""
    if event not in ("pull_request", "merge_group") or base_ref != "devel":
        return True
    try:
        if not repository or repository != head_repository or not base or not head:
            raise ValueError("missing or untrusted candidate identity")
        shallow = subprocess.check_output(
            ["git", "rev-parse", "--is-shallow-repository"], cwd=root, text=True, encoding="utf-8",
        ).strip()
        if shallow != "false":
            raise ValueError("shallow repository or unknown history depth")
        paths = changed_paths(root, base, head, event=event)
        if not paths:
            raise ValueError("empty candidate diff")
    except (OSError, subprocess.CalledProcessError, ValueError) as error:
        print(f"Cannot classify {event} diff; running native analysis lanes: {error}", file=sys.stderr)
        return True
    return any(needs_native(path) for path in paths)


def needs_shader_scenes(path: str) -> bool:
    return path.startswith(("res/shaders/", "src/luminumbra_client/rendering/",
                            "test/rendering/", "tools/static_preview/", "tools/gates/shader-scenes",
                            "tools/gates/test_shader_scenes", "tools/ci/compile_shaders",
                            "tools/ci/test_compile_shaders", "tools/ci/shader_variants",
                            "tools/ci/ci_paths", "tools/ci/test_ci_paths", ".github/workflows/")) or path in {
                                ".gitattributes", "CMakeLists.txt", "test/CMakeLists.txt", "src/luminumbra_client/sources.cmake"}


def classify_shader_scenes(root: Path, event: str, base: str, head: str) -> bool:
    if event not in ("pull_request", "merge_group"):
        return True
    # Unlike native routing, unknown classification is an error in this lane.
    if not base or not head:
        raise ValueError("missing shader-scene comparison revisions")
    paths = changed_paths(root, base, head, event=event)
    if not paths:
        raise ValueError("empty shader-scene comparison diff")
    return any(needs_shader_scenes(path) for path in paths)


# The native evidence contract suites. Each is its own command so that a failure
# names one suite. The roster is finite and fixed here; a suite is scheduled when
# its file exists, and the integration job requires the whole list
# (`native_contract_roster`). Files outside this list are never added implicitly:
# `unrunnable_python_tests` still reports them.
NATIVE_CONTRACT_DIRECTORY = "tools/qualify/"
NATIVE_CONTRACT_NAMES = (
    "plan", "process", "manifest", "lab", "recovery", "repeats", "server", "matrix",
    "soak", "regions", "fields", "cadence", "ladder", "night", "sweep", "end_to_end", "evidence", "backend",
)
NATIVE_CONTRACT_TESTS = tuple(f"{NATIVE_CONTRACT_DIRECTORY}test_native_{name}.py"
                              for name in NATIVE_CONTRACT_NAMES)


def native_contract_commands(root: Path) -> list[tuple[str, ...]]:
    """One command per rostered native suite that exists, in roster order."""
    return [(test,) for test in NATIVE_CONTRACT_TESTS if (root / test).is_file()]


def native_contract_roster(root: Path, commands: list[tuple[str, ...]] | None = None) -> dict[str, list[str]]:
    """Compare the scheduled commands with the roster.

    `missing` lists rostered suites that are not scheduled, `duplicated` lists
    suites scheduled more than once, and `unlisted` lists scheduled native suites
    outside the roster. The integration job requires all three to be empty.
    """
    scheduled = [command[0] for command in (python_test_commands(root) if commands is None else commands)
                 if len(command) == 1]
    rostered = set(NATIVE_CONTRACT_TESTS)
    return {
        "missing": [test for test in NATIVE_CONTRACT_TESTS if test not in scheduled],
        "duplicated": sorted({test for test in scheduled if scheduled.count(test) > 1} & rostered),
        "unlisted": sorted({test for test in scheduled
                            if re.fullmatch(r"tools/qualify/test_native_[a-z_]+\.py", test)} - rostered),
    }


def python_test_commands(root: Path) -> list[tuple[str, ...]]:
    commands = [(test,) for test in PYTHON_TESTS]
    commands.extend(command for command in native_contract_commands(root) if command not in commands)
    commands.extend(sorted(python_self_check_commands() - set(commands)))
    return commands


def tracked_paths(root: Path) -> list[str]:
    """Include new working-tree tests so coverage fails before they are staged."""
    raw = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"],
        cwd=root, stdout=subprocess.PIPE, check=True).stdout
    return sorted({os.fsdecode(path) for path in raw.split(b"\0") if path})


def _python_runner(argv: list[str]) -> tuple[set[str], list[tuple[PurePosixPath, str]]]:
    """Recognize script execution and unittest discovery, not arbitrary .py arguments."""
    if not argv or not re.fullmatch(r"python(?:3(?:\.\d+)?)?(?:\.exe)?|\$\{Python3?_EXECUTABLE\}", argv[0]):
        return set(), []
    index = 1
    while index < len(argv):
        arg = argv[index]
        if arg == "-m":
            if argv[index + 1:index + 3] != ["unittest", "discover"]:
                return set(), []
            options = argv[index + 3:]
            if any(option in {"-h", "--help"} for option in options):
                return set(), []
            directory, pattern = ".", "test*.py"
            for flag, destination in (("-s", "directory"), ("-p", "pattern")):
                if flag in options:
                    position = options.index(flag) + 1
                    if position == len(options):
                        return set(), []
                    if destination == "directory":
                        directory = options[position]
                    else:
                        pattern = options[position]
            return set(), [(PurePosixPath(directory), pattern)]
        if arg in {"-c", "--"}:
            return set(), []
        if arg in {"-W", "-X"}:
            index += 2
        elif re.fullmatch(r"-[bBdEiIOPqsSuvxR]+|-W.+|-X.+", arg):
            index += 1
        elif arg.startswith("-"):
            return set(), []
        else:
            return ({PurePosixPath(arg).as_posix()} if arg.endswith(".py") else set()), []
    return set(), []


def _workflow_run_lines(source: str) -> list[str]:
    """Read run scalars, with the same YAML layout as the workflow policy suite."""
    commands = []
    for match in re.finditer(r"^( *)(- )?run: *(.*)$", source, re.MULTILINE):
        indent = len(match[1]) + len(match[2] or "")
        scalar = match[3]
        if scalar in ("|", "|-", "|+", ">", ">-", ">+"):
            lines = []
            for line in source[match.end():].splitlines()[1:]:
                if line.strip() and len(line) - len(line.lstrip()) <= indent:
                    break
                lines.append(line.strip())
            if scalar.startswith(">"):
                commands.append(" ".join(lines))
            else:
                commands.extend(lines)
        else:
            commands.append(scalar[1:-1] if scalar.startswith(("'", '"')) else scalar)
    return commands


def unrunnable_python_tests(root: Path) -> list[str]:
    """Inventory the finite tracked roster against script and discovery runners.

    This recognizes the repository's literal CMake/YAML command layouts. It does
    not interpret either build language. Unknown commands grant no coverage.
    """
    paths = tracked_paths(root)
    path_set = set(paths)
    covered = {command[0] for command in python_test_commands(root)}
    cmakes = {path for path in paths if path.endswith(("CMakeLists.txt", ".cmake"))}
    cmakes.update(("CMakeLists.txt", "test/CMakeLists.txt", "tools/CMakeLists.txt"))
    for path in sorted(cmakes):
        try:
            source = (root / path).read_text(encoding="utf-8")
        except FileNotFoundError:
            continue
        source = re.sub(r"#\[(=*)\[.*?\]\1\]", "", source, flags=re.S)
        source = re.sub(r"(?m)#.*$", "", source)
        for block in re.findall(r"add_test\((.*?)\)\s*", source, re.S | re.I):
            if not re.search(r"\bCOMMAND\b", block):
                continue
            block = block.split("COMMAND", 1)[1]
            for prefix, base in (("${CMAKE_SOURCE_DIR}/", ""),
                                 ("${PROJECT_SOURCE_DIR}/", ""),
                                 ("${STATIC_PREVIEW_ROOT}/", ""),
                                 ("${CMAKE_CURRENT_LIST_DIR}/", str(PurePosixPath(path).parent) + "/"),
                                 ("${CMAKE_CURRENT_SOURCE_DIR}/", str(PurePosixPath(path).parent) + "/")):
                block = block.replace(prefix, base.removeprefix("./"))
            try:
                scripts, _ = _python_runner(shlex.split(block))
            except ValueError:
                continue
            covered.update(scripts)
    discovery = []
    workflows = sorted((root / ".github/workflows").glob("*.y*ml"))
    for workflow in workflows:
        for command in _workflow_run_lines(workflow.read_text(encoding="utf-8")):
            try:
                scripts, directories = _python_runner(shlex.split(command, comments=True))
            except ValueError:
                continue
            covered.update(scripts)
            discovery.extend(directories)

    def discovered(path):
        item = PurePosixPath(path)
        for directory, pattern in discovery:
            if not item.is_relative_to(directory) or not fnmatch.fnmatchcase(item.name, pattern):
                continue
            # unittest does not descend into non-package subdirectories on 3.10.
            relative = item.relative_to(directory)
            if all((directory / parent / "__init__.py").as_posix() in path_set
                   for parent in relative.parents if parent != PurePosixPath(".")):
                return True
        return False

    return [path for path in paths if PurePosixPath(path).match("test_*.py")
            and path not in covered and not discovered(path)]


# Test commands that must not overlap other test files when python-tests runs
# with --jobs above 1. They run one at a time after the parallel batch. Keep
# entries here only with a reason; fix the isolation problem when possible.
PYTHON_TESTS_SERIAL_ONLY: tuple[tuple[str, ...], ...] = ()

DURATION_SUMMARY_LIMIT = 10


# Child-process deadlines in the Python tests are tuned for an idle host. This lane
# runs files concurrently on shared hosts, where load alone can starve a child past
# them (#1902), so it multiplies those deadlines. A test that honours the variable
# (tools/ci/test_check_acceptance_matrix.py) caps the product at a hard limit; an
# explicit value from the caller wins.
PYTHON_TEST_TIMEOUT_SCALE_VARIABLE = "LUMINUMBRA_TEST_TIMEOUT_SCALE"
PYTHON_TEST_TIMEOUT_SCALE = "10"


def python_test_environment() -> dict[str, str]:
    environment = dict(os.environ)
    environment.setdefault(PYTHON_TEST_TIMEOUT_SCALE_VARIABLE, PYTHON_TEST_TIMEOUT_SCALE)
    return environment


# Exit status of a lane stopped by Ctrl+C (128 + SIGINT), as shells report it.
INTERRUPTED_EXIT_CODE = 130
# How long the test processes get, all together, to exit on their own after the interrupt
# (SIGINT, or SIGBREAK with a Python handler on Windows). One shared deadline.
INTERRUPT_GRACE_SECONDS = 5.0
# How long the survivors then get, all together, after their process groups get SIGTERM.
TERMINATE_GRACE_SECONDS = 2.0
# How long a SIGKILLed process may take to be reaped before the lane stops waiting for it.
REAP_SECONDS = 5.0
# How long output can stay open after a test exits before the rest of its process group is killed.
PIPE_DRAIN_SECONDS = 5.0
# The same once the lane is being interrupted (its process groups were already killed).
INTERRUPT_DRAIN_SECONDS = 1.0
# How long to wait for the output after the group kill, before abandoning the pipe.
PIPE_ABANDON_SECONDS = 2.0
# At most 64 MiB of raw output is retained per test, even while writers keep running.
MAX_BUFFERED_OUTPUT_BYTES = 64 * 1024 * 1024


class LaneInterrupted(Exception):
    """Raised in a worker that tries to start a test after the lane was interrupted."""


def _python_test_argv(command: tuple[str, ...]) -> list[str]:
    """Launch script commands with the same KeyboardInterrupt cleanup on Windows.

    Every registered command is a script path followed by its arguments. Ctrl+Break
    delivers SIGBREAK, whose default action would terminate Python without cleanup.
    POSIX keeps its original argv and default SIGINT handler. The child retains -B,
    its script's import directory, and the caller's remaining arguments; run_path
    supplies __main__ and lets SystemExit propagate unchanged. run_path gets the absolute
    script path, so __file__ is absolute as in a direct `python script.py` launch and
    stays valid after the test or a child it starts runs from another directory.

    On Windows CPython wakes blocking waits (time.sleep, lock and process waits) only
    for SIGINT, so a SIGBREAK handler alone would not run until such a wait returned.
    A console control handler therefore turns Ctrl+Break into SIGINT itself; the
    SIGBREAK handler remains the fallback if that handler cannot be registered.
    """
    if not hasattr(signal, "SIGBREAK"):
        return [sys.executable, "-B", *command]
    bootstrap = (
        "import os, runpy, signal, sys\n"
        "if hasattr(signal, 'SIGBREAK'):\n"
        "    signal.signal(signal.SIGBREAK, signal.default_int_handler)\n"
        "if os.name == 'nt':\n"
        "    import ctypes\n"
        "    @ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_ulong)\n"
        "    def _break_to_sigint(kind):\n"
        "        if kind != signal.CTRL_BREAK_EVENT:\n"
        "            return 0\n"
        "        signal.raise_signal(signal.SIGINT)\n"
        "        return 1\n"
        "    sys._ci_break_to_sigint = _break_to_sigint\n"
        "    ctypes.WinDLL('kernel32').SetConsoleCtrlHandler(_break_to_sigint, 1)\n"
        "del sys.argv[0]\n"
        "_ci_script = os.path.abspath(sys.argv[0])\n"
        "if not getattr(sys.flags, 'safe_path', False):\n"
        "    sys.path[0] = os.path.dirname(_ci_script)\n"
        "runpy.run_path(_ci_script, run_name='__main__')\n"
    )
    return [sys.executable, "-B", "-c", bootstrap, *command]


def _new_group_kwargs() -> dict:
    """Popen arguments that put a test in its own process group, so its whole tree can be stopped.

    On POSIX the test also gets its own session, so a terminal Ctrl+C no longer reaches it
    directly: the lane delivers the interrupt itself (see ActiveProcesses.stop).
    """
    if os.name == "posix":
        return {"start_new_session": True}
    return {"creationflags": getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)}


def _load_windows_job_api():
    """Load pointer-sized Win32 bindings lazily; importing this module needs no Windows types."""
    if os.name != "nt":
        return None
    import ctypes
    from ctypes import wintypes

    class BasicLimits(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_longlong),
                    ("PerJobUserTimeLimit", ctypes.c_longlong),
                    ("LimitFlags", wintypes.DWORD),
                    ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t),
                    ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t),
                    ("PriorityClass", wintypes.DWORD),
                    ("SchedulingClass", wintypes.DWORD)]

    class IoCounters(ctypes.Structure):
        _fields_ = [(name, ctypes.c_ulonglong) for name in
                    ("ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
                     "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]

    class ExtendedLimits(ctypes.Structure):
        _fields_ = [("BasicLimitInformation", BasicLimits), ("IoInfo", IoCounters),
                    ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
                    ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t)]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    native = ctypes.WinDLL("ntdll", use_last_error=True)

    class Api:
        CreateJobObjectW = kernel.CreateJobObjectW
        SetInformationJobObject = kernel.SetInformationJobObject
        AssignProcessToJobObject = kernel.AssignProcessToJobObject
        TerminateJobObject = kernel.TerminateJobObject
        CloseHandle = kernel.CloseHandle
        NtResumeProcess = native.NtResumeProcess

        def configure_job(self, handle):
            limits = ExtendedLimits()
            limits.BasicLimitInformation.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if not self.SetInformationJobObject(handle, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
                raise ctypes.WinError(ctypes.get_last_error())

    bindings = (
        (Api.CreateJobObjectW, [ctypes.c_void_p, wintypes.LPCWSTR], wintypes.HANDLE),
        (Api.SetInformationJobObject, [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD], wintypes.BOOL),
        (Api.AssignProcessToJobObject, [wintypes.HANDLE, wintypes.HANDLE], wintypes.BOOL),
        (Api.TerminateJobObject, [wintypes.HANDLE, wintypes.UINT], wintypes.BOOL),
        (Api.CloseHandle, [wintypes.HANDLE], wintypes.BOOL),
        (Api.NtResumeProcess, [wintypes.HANDLE], wintypes.LONG),
    )
    for function, arguments, result in bindings:
        function.argtypes = arguments
        function.restype = result
    return Api()


class _WindowsJob:
    """Own a test tree independently of its leader; serialize termination and handle release."""

    def __init__(self, api):
        self.api = api
        self._lock = threading.Lock()
        self.handle = api.CreateJobObjectW(None, None)
        if not self.handle:
            raise OSError("CreateJobObjectW failed")
        try:
            api.configure_job(self.handle)
        except BaseException:
            self.close()
            raise

    def terminate(self):
        with self._lock:
            if self.handle is not None:
                try:
                    if self.api.TerminateJobObject(self.handle, 1):
                        return
                except OSError:
                    pass
                try:
                    print("python-tests: TerminateJobObject failed; closing job to stop tree", file=sys.stderr)
                finally:
                    # Closing the last handle also kills the owned tree.
                    self._close_locked()

    def _close_locked(self):
        if self.handle is not None:
            self.api.CloseHandle(self.handle)
            self.handle = None

    def close(self):
        with self._lock:
            self._close_locked()


def _job_fallback(error) -> None:
    print(f"python-tests: job object unavailable ({error}); falling back to taskkill", file=sys.stderr)


def _resume_python_test(process: subprocess.Popen, job: _WindowsJob) -> None:
    resumed = False
    try:
        handle = int(getattr(process, "_handle", None))
        if job.api.NtResumeProcess(handle) < 0:
            raise OSError("NtResumeProcess failed")
        resumed = True
    except (OSError, AttributeError, TypeError, ValueError) as error:
        process._ci_start_error = f"python-tests: could not resume test ({error}); killed suspended process\n"
        print(process._ci_start_error, end="", file=sys.stderr)
    finally:
        if not resumed:
            process.kill()


def _start_python_test(root: Path, command: tuple[str, ...]) -> subprocess.Popen:
    """Assign a suspended Windows leader before it can launch descendants, then always resume it."""
    job = None
    if os.name == "nt":
        try:
            api = _load_windows_job_api()
            if api is None:
                raise OSError("Windows job API unavailable")
            job = _WindowsJob(api)
        except (OSError, AttributeError) as error:
            _job_fallback(error)
    kwargs = _new_group_kwargs()
    if job is not None:
        kwargs["creationflags"] |= 0x4  # CREATE_SUSPENDED, only with an owned job handle.
    process = None
    try:
        try:
            process = subprocess.Popen(_python_test_argv(command), cwd=root, stdin=subprocess.DEVNULL,
                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                       env=python_test_environment(), **kwargs)
            process._ci_job = None
            if job is not None:
                try:
                    handle = int(getattr(process, "_handle", None))
                    if not job.api.AssignProcessToJobObject(job.handle, handle):
                        raise OSError("AssignProcessToJobObject failed")
                    process._ci_job = job
                except (OSError, AttributeError, TypeError, ValueError) as error:
                    _job_fallback(error)
        finally:
            if job is not None and process is not None:
                _resume_python_test(process, job)
        if job is not None:
            if process._ci_job is None:
                job.close()
        return process
    except BaseException:
        # Startup never transfers a suspended or unregistered process to lane shutdown.
        try:
            if process is not None:
                _stop_tree(process, force=True)
                process.kill()
                try:
                    process.wait(timeout=REAP_SECONDS)
                except subprocess.TimeoutExpired:
                    pass
                if process.stdout is not None:
                    process.stdout.close()
        finally:
            if job is not None:
                job.close()
        raise


def _interrupt(process: subprocess.Popen) -> None:
    """Deliver the graceful interrupt to the test process only, so its own cleanup can run."""
    try:
        if os.name == "posix":
            process.send_signal(signal.SIGINT)
        else:
            process.send_signal(getattr(signal, "CTRL_BREAK_EVENT", signal.SIGTERM))
    except (OSError, ValueError):
        pass


def _stop_tree(process: subprocess.Popen, force: bool) -> None:
    """Terminate (or kill, when force) the test's process group, ignoring one that is already gone.

    Covers the test and every descendant that stayed in the group the test was started in.
    A descendant that created its own session or group (setsid, a detached start) is outside
    it and is not reached; such a descendant has to be stopped by the test's own interrupt
    cleanup. Windows jobs retain descendants even after the leader exits; taskkill /T
    is a best-effort fallback when job setup failed, and handles non-force termination.
    """
    try:
        if os.name == "posix":
            os.killpg(process.pid, signal.SIGKILL if force else signal.SIGTERM)
        elif force and getattr(process, "_ci_job", None) is not None:
            process._ci_job.terminate()
        else:
            command = ["taskkill", "/PID", str(process.pid), "/T"]
            subprocess.run(command + (["/F"] if force else []), stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
                           timeout=REAP_SECONDS)
    except (OSError, ValueError, subprocess.TimeoutExpired):
        pass


def _wait_all(processes: list[subprocess.Popen], timeout: float) -> list[subprocess.Popen]:
    """Wait for all processes under ONE deadline and return the ones still running."""
    deadline = time.monotonic() + timeout
    for process in processes:
        try:
            process.wait(timeout=max(0.0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            pass
    return [process for process in processes if process.poll() is None]


class ActiveProcesses:
    """The test processes of a parallel lane, so an interrupt can stop all of them."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._active: set[subprocess.Popen] = set()
        self._stopping = False

    @property
    def stopping(self) -> bool:
        return self._stopping

    def register(self, process: subprocess.Popen) -> None:
        """Track a started process; after stop() it is killed and refused instead."""
        with self._lock:
            self._active.add(process)
            if not self._stopping:
                return
        self._shutdown([process], 0.0, 0.0)
        raise LaneInterrupted

    def release(self, process: subprocess.Popen) -> None:
        with self._lock:
            if process.poll() is not None:
                job = getattr(process, "_ci_job", None)
                if job is not None:
                    job.close()
                self._active.discard(process)

    def stop(self, grace: float = INTERRUPT_GRACE_SECONDS) -> None:
        """Refuse new processes and stop the active ones, with their process trees, and reap them.

        The total wait is bounded by grace plus TERMINATE_GRACE_SECONDS however many
        processes are active. A second stop() (a repeated Ctrl+C) skips the graceful phases.
        """
        with self._lock:
            repeated = self._stopping
            self._stopping = True
            active = list(self._active)
        if repeated:
            grace = 0.0
        self._shutdown(active, grace, min(grace, TERMINATE_GRACE_SECONDS))

    def _shutdown(self, processes: list[subprocess.Popen], grace: float, terminate_grace: float) -> None:
        """Graceful interrupt, one shared deadline, then SIGTERM, then SIGKILL of every group."""
        try:
            for process in processes:
                _interrupt(process)
            survivors = _wait_all(processes, grace)
            for process in survivors:
                _stop_tree(process, force=False)
            _wait_all(survivors, terminate_grace)
        finally:
            # Even a second interrupt must kill every group before waiting for any leader.
            # Include descendants of tests that exited during the graceful phases.
            for process in processes:
                _stop_tree(process, force=True)
            for process in processes:
                try:
                    process.wait(timeout=REAP_SECONDS)
                except subprocess.TimeoutExpired:
                    pass
                finally:
                    # A timed-out reap retains ownership for the next stop().
                    self.release(process)


def _drain(stream, chunks: list[bytes], abandoned: threading.Event, lock,
           limit: int, limited: threading.Event) -> None:
    """Retain at most limit bytes; keep draining discarded output until every writer closes."""
    retained = 0
    try:
        while True:
            chunk = stream.read1(65536)
            if not chunk:
                return
            with lock:
                if abandoned.is_set():
                    continue
                remaining = max(0, limit - retained)
                if len(chunk) > remaining:
                    limited.set()
                if remaining:
                    piece = chunk[:remaining]
                    chunks.append(piece)
                    retained += len(piece)
    except (OSError, ValueError):
        return
    finally:
        try:
            stream.close()
        except (OSError, ValueError):
            pass


def _wait_python_test(process: subprocess.Popen, processes: ActiveProcesses) -> None:
    """Wait normally, but bound a cancelled worker even if tree termination fails."""
    while True:
        try:
            process.wait(timeout=0.1)
            return
        except subprocess.TimeoutExpired:
            if processes.stopping:
                break
    # Allow the existing shutdown phases to finish before bounding the drain.
    try:
        process.wait(timeout=INTERRUPT_GRACE_SECONDS + TERMINATE_GRACE_SECONDS + REAP_SECONDS)
    except subprocess.TimeoutExpired:
        pass


def _run_python_test_buffered(root: Path, command: tuple[str, ...],
                              processes: ActiveProcesses) -> tuple[int, str, float]:
    """Run one test with its output buffered; its process group is stopped when it ends the lane.

    The output is read on a helper thread. After exit or the cancellation deadline,
    wait a bounded time for output, kill what is left of the test's process group,
    and report the output read so far if a surviving writer still holds the pipe.
    """
    started = time.monotonic()
    chunks: list[bytes] = []
    reader = None
    abandoned, limited = threading.Event(), threading.Event()
    output_lock = threading.Lock()
    tree_stopped = False
    note = ""
    process = _start_python_test(root, command)
    try:
        refused = False
        try:
            processes.register(process)
        except LaneInterrupted:
            # Registration has already stopped this late child. It may have written
            # output before stop() won the race; drain and report those bytes too.
            refused = True
        reader = threading.Thread(target=_drain, args=(process.stdout, chunks, abandoned, output_lock,
                                                      MAX_BUFFERED_OUTPUT_BYTES, limited), daemon=True)
        reader.start()
        if not refused:
            _wait_python_test(process, processes)
        reader.join(INTERRUPT_DRAIN_SECONDS if processes.stopping else PIPE_DRAIN_SECONDS)
        # Kill the group even at EOF: descendants may have redirected their output,
        # or the leader may have survived the cancellation deadline.
        _stop_tree(process, force=True)
        tree_stopped = True
        if reader.is_alive():
            reader.join(PIPE_ABANDON_SECONDS)
        if reader.is_alive():
            with output_lock:
                abandoned.set()
            note = "\n[output truncated: a process kept the pipe open past the drain deadline]\n"
    finally:
        if reader is not None and reader.is_alive():
            with output_lock:
                abandoned.set()
        # A process that is still running here ends the lane through ActiveProcesses.stop(),
        # which interrupts it gracefully first; it stays registered until then.
        if process.poll() is not None:
            if not tree_stopped:
                _stop_tree(process, force=True)
            processes.release(process)
            if (reader is None or not reader.is_alive()) and process.stdout is not None:
                process.stdout.close()
    with output_lock:
        raw = b"".join(chunks)
        # Retain at most two payload copies during conversion: the chunks and
        # joined bytes, then the joined bytes and decoded text (no third copy).
        chunks.clear()
        output = raw.decode("utf-8", errors="replace")
        del raw
        if limited.is_set():
            output += "\n[output truncated: buffer limit reached]\n"
    output += note + getattr(process, "_ci_start_error", "")
    code = process.returncode if process.returncode is not None else INTERRUPTED_EXIT_CODE
    return code, output, time.monotonic() - started


def _print_duration_summary(durations: list[tuple[tuple[str, ...], float]], wall: float) -> None:
    print(f"Slowest python test files (top {DURATION_SUMMARY_LIMIT} of {len(durations)}):")
    for command, seconds in sorted(durations, key=lambda item: -item[1])[:DURATION_SUMMARY_LIMIT]:
        print(f"  {seconds:8.1f}s  {' '.join(command)}")
    print(f"Total test time: {sum(seconds for _, seconds in durations):.1f}s "
          f"(wall {wall:.1f}s, {len(durations)} files)", flush=True)


@contextmanager
def _defer_report_interrupt():
    """Finish publishing before redelivering Ctrl+C to the original handler."""
    interrupted = False

    def defer(signum, frame):
        nonlocal interrupted
        interrupted = True

    previous = signal.signal(signal.SIGINT, defer)
    try:
        yield
    finally:
        signal.signal(signal.SIGINT, previous)
    if interrupted:
        signal.raise_signal(signal.SIGINT)


def run_python_tests(root: Path, commands: list[tuple[str, ...]], jobs: int = 1,
                     serial_only: tuple[tuple[str, ...], ...] = PYTHON_TESTS_SERIAL_ONLY) -> int:
    """Keep a console attached until every test has been drained and reaped.

    CREATE_NEW_PROCESS_GROUP alone does not provide a console on hosted runners.
    CTRL_BREAK_EVENT requires the sender and children to share one. Allocate it
    before launching workers, and release only consoles owned by this call.
    """
    if os.name != "nt":
        return _run_python_tests(root, commands, jobs, serial_only)
    import ctypes
    from ctypes import wintypes
    api = ctypes.WinDLL("kernel32", use_last_error=True)
    api.GetConsoleCP.argtypes = ()
    api.GetConsoleCP.restype = wintypes.UINT
    api.AllocConsole.argtypes = ()
    api.AllocConsole.restype = wintypes.BOOL
    api.FreeConsole.argtypes = ()
    api.FreeConsole.restype = wintypes.BOOL
    api.GetStdHandle.argtypes = (wintypes.DWORD,)
    api.GetStdHandle.restype = wintypes.HANDLE
    api.SetStdHandle.argtypes = (wintypes.DWORD, wintypes.HANDLE)
    api.SetStdHandle.restype = wintypes.BOOL
    owned = not api.GetConsoleCP()
    # AllocConsole can replace the three standard handles. Retain CI's pipes,
    # including a deliberately absent handle, before attaching the console.
    handles = [(kind, api.GetStdHandle(kind)) for kind in (0xFFFFFFF6, 0xFFFFFFF5, 0xFFFFFFF4)] if owned else []
    if any(handle == wintypes.HANDLE(-1).value for _, handle in handles):
        raise OSError("python-tests: cannot inspect standard handles before console allocation")
    if owned and not api.AllocConsole():
        raise OSError("python-tests: cannot allocate console for graceful interrupts")
    try:
        # Attempt all three restorations even if one fails, then refuse launch.
        restored = [bool(api.SetStdHandle(kind, handle)) for kind, handle in handles]
        if not all(restored):
            raise OSError("python-tests: cannot restore standard handles after console allocation")
        return _run_python_tests(root, commands, jobs, serial_only)
    finally:
        if owned and not api.FreeConsole():
            raise OSError("python-tests: cannot release owned console")


def _run_python_tests(root: Path, commands: list[tuple[str, ...]], jobs: int,
                      serial_only: tuple[tuple[str, ...], ...]) -> int:
    """Run test commands, serially by default or concurrently with jobs > 1.

    Serial mode streams each file's output live and stops at the first failure.
    Parallel mode buffers each file's output, prints it as one block when the
    file finishes, runs serial_only commands afterwards, and reports every
    failing file. Both modes end with a duration summary.
    """
    durations: list[tuple[tuple[str, ...], float]] = []
    failed: list[tuple[str, ...]] = []
    started = time.monotonic()

    if jobs <= 1:
        for command in commands:
            print("Running:", " ".join(command), flush=True)
            begin = time.monotonic()
            code = subprocess.run(_python_test_argv(command), cwd=root,
                                  env=python_test_environment()).returncode
            durations.append((command, time.monotonic() - begin))
            if code != 0:
                failed.append(command)
                break
    else:
        serial_set = set(serial_only)
        batch = [command for command in commands if command not in serial_set]
        tail = [command for command in commands if command in serial_set]

        def report(command: tuple[str, ...], code: int, output: str, seconds: float) -> None:
            durations.append((command, seconds))
            if code != 0:
                failed.append(command)
            status = "ok" if code == 0 else f"FAILED (exit {code})"
            block = f"Running: {' '.join(command)}\n{output}"
            if output and not output.endswith("\n"):
                block += "\n"
            block += f"Finished: {' '.join(command)}: {status} in {seconds:.1f}s\n"
            sys.stdout.write(block)
            sys.stdout.flush()

        processes = ActiveProcesses()
        pool = ThreadPoolExecutor(max_workers=jobs)
        pending = {}

        def report_future(future) -> None:
            result = future.result()
            with _defer_report_interrupt():
                command = pending.pop(future)
                report(command, *result)

        try:
            for command in batch:
                pending[pool.submit(_run_python_test_buffered, root, command, processes)] = command
            for future in as_completed(tuple(pending)):
                report_future(future)
            for command in tail:
                # Keep the reader and wait in a worker here too: an interrupt on the
                # main thread must not abandon the pipe before child cleanup runs.
                future = pool.submit(_run_python_test_buffered, root, command, processes)
                pending[future] = command
                for finished in as_completed((future,)):
                    report_future(finished)
        except KeyboardInterrupt:
            # Queued tests must not start, and active ones must not outlive the lane.
            pool.shutdown(wait=False, cancel_futures=True)
            try:
                processes.stop()
            finally:
                pool.shutdown(wait=True)
                # Workers have completed their bounded drain. Publish every unreported
                # result, even after a second interrupt during graceful shutdown.
                with _defer_report_interrupt():
                    for future in tuple(pending):
                        if not future.cancelled():
                            command = pending[future]
                            try:
                                result = future.result()
                            except (Exception, KeyboardInterrupt) as error:
                                # A failed worker must not hide the other children's output.
                                result = (1, f"python-tests: {type(error).__name__}: {error}\n", 0.0)
                            del pending[future]
                            report(command, *result)
            print("python-tests interrupted; queued test files were cancelled.", file=sys.stderr)
            return INTERRUPTED_EXIT_CODE
        finally:
            # Nothing is active after a clean run; after an unexpected error this stops the
            # test processes before the pool joins their workers.
            processes.stop()
            pool.shutdown(wait=True, cancel_futures=True)

    _print_duration_summary(durations, time.monotonic() - started)
    if failed:
        print(f"{len(failed)} python test file(s) failed:", file=sys.stderr)
        for command in failed:
            print("  " + " ".join(command), file=sys.stderr)
        return 1
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("classify", "classify-performance", "classify-native",
                                           "classify-shader-scenes", "python-tests"))
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--event", default=os.environ.get("CI_EVENT", ""))
    parser.add_argument("--base", default=os.environ.get("CI_BASE_SHA", ""))
    parser.add_argument("--base-ref", default=os.environ.get("CI_BASE_REF", os.environ.get("GITHUB_BASE_REF", "")))
    parser.add_argument("--head", default=os.environ.get("CI_HEAD_SHA", ""))
    parser.add_argument("--repository", default=os.environ.get("CI_REPOSITORY", ""))
    parser.add_argument("--head-repository", default=os.environ.get("CI_HEAD_REPOSITORY", ""))
    parser.add_argument("--output", type=Path, default=os.environ.get("GITHUB_OUTPUT"))
    parser.add_argument("--jobs", type=int, default=1,
                        help="python-tests: number of test files to run concurrently (default 1, serial)")
    parser.add_argument("--require-native-roster", action="store_true",
                        help="python-tests: fail unless every native contract suite is scheduled exactly once")
    args = parser.parse_args()
    root = args.root.resolve()
    if args.mode == "python-tests":
        if args.jobs < 1:
            parser.error("--jobs must be at least 1")
        commands = python_test_commands(root)
        if args.require_native_roster:
            roster = native_contract_roster(root, commands)
            if any(roster.values()):
                print(f"python-tests: native contract roster mismatch: {json.dumps(roster, sort_keys=True)}",
                      file=sys.stderr)
                return 1
        return run_python_tests(root, commands, args.jobs)
    if args.mode == "classify-shader-scenes":
        try:
            scenes = classify_shader_scenes(root, args.event, args.base, args.head)
        except (OSError, ValueError, subprocess.CalledProcessError) as error:
            print(f"Cannot classify shader scenes: {error}", file=sys.stderr)
            return 1
        output = f"needs_shader_scenes={str(scenes).lower()}\n"
    elif args.mode == "classify-performance":
        performance = classify_performance(root, args.event, args.base, args.head,
                                          args.repository, args.head_repository, args.base_ref)
        output = f"needs_server_perf={str(performance).lower()}\n"
    elif args.mode == "classify-native":
        native = classify_native(root, args.event, args.base, args.head,
                                 args.repository, args.head_repository, args.base_ref)
        output = f"needs_native={str(native).lower()}\n"
    else:
        cpp, python, heavy, reason = classify(root, args.event, args.base, args.head,
                               args.repository, args.head_repository, args.base_ref)
        output = (f"needs_cpp={str(cpp).lower()}\nneeds_python={str(python).lower()}\n"
                  f"needs_heavy={str(heavy).lower()}\nheavy_reason={reason}\n")
    print(output, end="")
    if args.output:
        with args.output.open("a", encoding="utf-8") as stream:
            stream.write(output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
