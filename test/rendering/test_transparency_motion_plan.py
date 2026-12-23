"""Validate the transparency and glass motion decision record and machine-readable plan."""

from __future__ import annotations

import copy
import importlib.util
import json
import math
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
RENDER = ROOT / "src/luminumbra_client/rendering"
PLAN_PATH = ROOT / "docs/schemas/transparency-motion-plan.v1.json"
MOTION_SCHEMA_PATH = ROOT / "docs/schemas/motion-vectors.v1.schema.json"
MOTION_REFERENCE_PATH = ROOT / "test/rendering/fixtures/motion_reference.json"
INVENTORY_PATH = ROOT / "test/rendering/test_draw_history_inventory.py"
MOTION_HISTORY_DOC = ROOT / "docs/motion-history.md"

VALID_PIPELINE_PHASES = frozenset({"pre_resolve_light_space", "pre_resolve", "post_resolve"})
VALID_STAGE_FALLBACKS = frozenset({"reject_history", "post_resolve_excluded"})
VALID_CLASS_FALLBACKS = frozenset({"reject_history", "post_resolve_excluded"})
REQUIRED_FALLBACK_TRIGGERS = frozenset({
    "history_invalid_or_reset",
    "opaque_depth_disocclusion_behind_glass",
    "out_of_bounds_reprojection",
    "cleared_sky_depth_behind_glass",
    "refraction_offset_exceeds_threshold_or_crosses_depth_edge",
    "moving_glass_velocity_divergence",
    "multi_layer_oit_divergent_refraction_or_high_opacity",
    "rapid_untracked_pre_resolve_overlay",
    "post_taau_transient_overlay_excluded_from_history",
})


def load_inventory_module():
    spec = importlib.util.spec_from_file_location("draw_history_inventory_live", INVENTORY_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"unable to load inventory module from {INVENTORY_PATH}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_transparent_motion_path() -> str:
    header = (RENDER / "DrawHistory.h").read_text(encoding="utf-8")
    match = re.search(
        r'case\s+HistoryClass::Transparent\s*:\s*return\s*\{\s*"transparent"\s*,\s*"([^"]+)"\s*\}',
        header,
    )
    if not match:
        raise ValueError("DrawHistory.h missing HistoryClass::Transparent route")
    return match.group(1)


def load_fixture_constants() -> dict[str, object]:
    header = (RENDER / "MotionFixtures.h").read_text(encoding="utf-8")
    count_match = re.search(r"\bkFrameCount\s*=\s*(\d+)\s*;", header)
    render_match = re.search(r"\brender_size\s*\{\s*(\d+)\s*,\s*(\d+)\s*\}", header)
    output_match = re.search(r"\boutput_size\s*\{\s*(\d+)\s*,\s*(\d+)\s*\}", header)
    if not (count_match and render_match and output_match):
        raise ValueError("MotionFixtures.h missing frame count or default dimensions")
    return {
        "frame_count": int(count_match.group(1)),
        "render_size": [int(render_match.group(1)), int(render_match.group(2))],
        "output_size": [int(output_match.group(1)), int(output_match.group(2))],
    }


def extract_live_transparent_inventory(inventory_module) -> dict[str, set]:
    stages = {
        stage
        for stage, tags in inventory_module.STAGES.items()
        if "transparent" in tags.split()
    }
    fixed_transparent = set(inventory_module.FIXED["transparent"].split())

    device_header = (RENDER / "rhi/GraphicsDevice.h").read_text(encoding="utf-8")
    state_transparent = set(
        re.findall(
            r"is_same_v<State,\s*(\w+)>\)\s*return\s+HistoryClass::Transparent\s*;",
            device_header,
        )
    )
    inventory_text = INVENTORY_PATH.read_text(encoding="utf-8")
    inventory_state_transparent = set(
        re.findall(r'tags\["(\w+)"\]\s*=\s*"transparent"', inventory_text)
    )
    if state_transparent != inventory_state_transparent:
        raise ValueError(
            f"transparent DrawState mismatch between GraphicsDevice.h ({sorted(state_transparent)}) "
            f"and test_draw_history_inventory.py ({sorted(inventory_state_transparent)})"
        )

    draw_classes = fixed_transparent | state_transparent

    # Determine which DrawState variants are transparent so shared fullscreen
    # `Draw` submissions are also tracked automatically.
    draw_state_match = re.search(r"using\s+DrawState\s*=\s*std::variant<([^>]+)>", device_header)
    if not draw_state_match:
        raise ValueError("GraphicsDevice.h missing DrawState variant")
    draw_states = {state.strip() for state in draw_state_match.group(1).split(",")}
    transparent_draw_states = draw_states & draw_classes

    producers = {
        (file, method, owner)
        for file, rows in inventory_module.PRODUCERS.items()
        for method, owner in rows
        if owner in draw_classes
    }

    submissions: set[tuple[str, str, str]] = set()
    for file, rows in inventory_module.SUBMISSIONS.items():
        for call, owners_text in rows:
            owners = owners_text.split()
            for owner in owners:
                if owner in draw_classes:
                    submissions.add((file, call, owner))
                elif owner == "Draw" and transparent_draw_states:
                    submissions.add((file, call, owner))

    return {
        "stages": stages,
        "draw_classes": draw_classes,
        "transparent_draw_states": transparent_draw_states,
        "producers": producers,
        "submissions": submissions,
    }


def _require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def _is_int(value: object) -> bool:
    return type(value) is int


def _is_number(value: object) -> bool:
    return type(value) in (int, float) and math.isfinite(float(value))


def _validate_technique(plan: dict, expected_motion_path: str) -> None:
    technique = plan.get("technique")
    _require(isinstance(technique, dict), "technique must be an object")
    _require(
        technique.get("id") == expected_motion_path,
        f"technique.id must match DrawHistory.h transparent route ({expected_motion_path})",
    )
    _require(technique.get("history_class") == "transparent", "technique.history_class must be transparent")
    _require(technique.get("oit_algorithm") == "weighted_blended_oit", "technique.oit_algorithm invalid")
    _require(
        technique.get("retains_underlying_opaque_motion") is True,
        "technique must retain underlying opaque motion",
    )
    _require(technique.get("writes_scene_depth") is False, "transparent technique must not write scene depth")
    _require(
        technique.get("writes_motion_vectors") is False,
        "transparent technique must not overwrite opaque motion vectors",
    )
    alternatives = technique.get("rejected_alternatives")
    _require(isinstance(alternatives, list) and len(alternatives) >= 1, "rejected_alternatives required")
    for entry in alternatives:
        _require(
            isinstance(entry, dict)
            and isinstance(entry.get("id"), str) and bool(entry["id"].strip())
            and isinstance(entry.get("reason"), str) and bool(entry["reason"].strip()),
            "each rejected_alternatives entry must have non-empty id and reason",
        )


def _validate_upscaler_inputs(plan: dict, motion_schema: dict) -> None:
    contract = motion_schema["const"]
    inputs = plan.get("upscaler_inputs")
    _require(isinstance(inputs, dict), "upscaler_inputs must be an object")
    expected_pairs = (
        ("motion_vectors_schema_id", contract["schema"]),
        ("motion_format", contract["format"]),
        ("motion_extent", contract["extent"]),
        ("motion_units", contract["units"]),
        ("motion_direction", contract["direction"]),
        ("jitter_in_vectors", contract["jitter"]["in_vectors"]),
        ("depth_space", contract["depth"]["space"]),
        ("depth_reversed_z", contract["depth"]["reversed_z"]),
        ("exposure_format", contract["exposure"]["format"]),
        ("exposure_extent", contract["exposure"]["extent"]),
    )
    for key, expected in expected_pairs:
        _require(
            inputs.get(key) == expected,
            f"upscaler_inputs.{key} mismatch: expected {expected!r}, got {inputs.get(key)!r}",
        )
    _require(
        inputs.get("masks") == contract["masks"],
        "upscaler_inputs.masks must match docs/schemas/motion-vectors.v1.schema.json",
    )


def _validate_depth_discontinuity(plan: dict) -> None:
    depth = plan.get("depth_discontinuity_handling")
    _require(isinstance(depth, dict), "depth_discontinuity_handling must be an object")
    _require(
        isinstance(depth.get("strategy"), str) and bool(depth["strategy"].strip()),
        "depth_discontinuity_handling.strategy must be non-empty",
    )
    _require(depth.get("opaque_depth_retained") is True, "depth_discontinuity: opaque_depth_retained must be true")
    _require(
        depth.get("disocclusion_on_depth_mismatch") is True,
        "depth_discontinuity: disocclusion_on_depth_mismatch must be true",
    )
    _require(
        depth.get("disocclusion_on_out_of_bounds_reprojection") is True,
        "depth_discontinuity: disocclusion_on_out_of_bounds_reprojection must be true",
    )
    _require(
        depth.get("sky_clear_depth_rejects_history") is True,
        "depth_discontinuity: sky_clear_depth_rejects_history must be true",
    )
    action = depth.get("refractive_edge_crossing_action")
    _require(
        isinstance(action, str) and "reject" in action and "reactive" in action,
        "depth_discontinuity: refractive_edge_crossing_action must reject history via reactive mask",
    )
    max_offset = depth.get("max_refractive_offset_px_before_reject")
    _require(
        _is_number(max_offset) and 0.0 < float(max_offset) <= 1.0,
        "depth_discontinuity: max_refractive_offset_px_before_reject must be in (0, 1.0]",
    )


def _validate_fallback(plan: dict) -> None:
    fallback = plan.get("fallback")
    _require(isinstance(fallback, dict), "fallback must be an object")
    _require(fallback.get("mode") == "reject_history", "fallback.mode must be reject_history")
    _require(
        _is_int(fallback.get("reactive_u8")) and fallback["reactive_u8"] == 255,
        "fallback.reactive_u8 must be 255",
    )
    _require(
        _is_number(fallback.get("reactive_normalized")) and float(fallback["reactive_normalized"]) == 1.0,
        "fallback.reactive_normalized must be 1.0",
    )
    _require(
        _is_int(fallback.get("disocclusion_flag")) and fallback["disocclusion_flag"] == 1,
        "fallback.disocclusion_flag must be 1",
    )
    _require(
        _is_number(fallback.get("history_weight")) and float(fallback["history_weight"]) == 0.0,
        "fallback.history_weight must be 0.0",
    )
    triggers = fallback.get("triggers")
    _require(isinstance(triggers, list) and len(triggers) > 0, "fallback.triggers must be non-empty")
    _require(
        all(isinstance(item, str) and bool(item.strip()) for item in triggers),
        "fallback.triggers entries must be non-empty strings",
    )
    _require(len(triggers) == len(set(triggers)), "fallback.triggers must not contain duplicates")
    missing_triggers = REQUIRED_FALLBACK_TRIGGERS - set(triggers)
    _require(not missing_triggers, f"fallback.triggers missing required triggers: {sorted(missing_triggers)}")


def _validate_fixtures_and_thresholds(
    plan: dict,
    motion_schema: dict,
    motion_reference: dict,
    fixture_constants: dict[str, object],
) -> None:
    fixtures = motion_reference["fixtures"]
    glass_ref = fixtures["glass"]
    occluder_ref = fixtures["occluder"]

    req = plan.get("fixture_requirements")
    _require(isinstance(req, dict), "fixture_requirements must be an object")
    _require(req.get("fixture_name") == "glass", "fixture_requirements.fixture_name must be glass")
    _require(req.get("frame_count") == fixture_constants["frame_count"], "fixture frame_count mismatch")
    _require(req.get("render_size") == fixture_constants["render_size"], "fixture render_size mismatch")
    _require(req.get("output_size") == fixture_constants["output_size"], "fixture output_size mismatch")
    _require(req.get("retains_underlying_motion") is True, "glass fixture must retain underlying motion")
    _require(
        req.get("expected_fnv1a64") == glass_ref["fnv1a64"],
        "fixture_requirements.expected_fnv1a64 must match motion_reference.json",
    )
    ref_masks = req.get("reference_masks_u8")
    _require(
        isinstance(ref_masks, dict)
        and ref_masks.get("reactive") == 128
        and ref_masks.get("transparency_composition") == 128,
        "fixture_requirements.reference_masks_u8 must match glass reference (128/128)",
    )
    _require(
        req.get("shadow_tint_analog_fixture") == "occluder"
        and "occluder" in fixtures,
        "fixture_requirements.shadow_tint_analog_fixture must reference occluder",
    )

    thresholds = plan.get("thresholds")
    _require(isinstance(thresholds, dict), "thresholds must be an object")
    glass_max_error = thresholds.get("glass_max_error")
    glass_trail_px = thresholds.get("glass_trail_px")
    shadow_max_error = thresholds.get("shadow_tint_max_error")
    shadow_trail_px = thresholds.get("shadow_tint_trail_px")

    _require(
        _is_int(glass_max_error) and 0 <= glass_max_error <= glass_ref["max_error"],
        f"threshold glass_max_error ({glass_max_error}) exceeds motion_reference.json ({glass_ref['max_error']})",
    )
    _require(
        _is_int(glass_trail_px) and 0 <= glass_trail_px <= glass_ref["trail_px"],
        f"threshold glass_trail_px ({glass_trail_px}) exceeds motion_reference.json ({glass_ref['trail_px']})",
    )
    _require(
        _is_int(shadow_max_error) and 0 <= shadow_max_error <= occluder_ref["max_error"],
        f"threshold shadow_tint_max_error ({shadow_max_error}) exceeds occluder limit ({occluder_ref['max_error']})",
    )
    _require(
        _is_int(shadow_trail_px) and 0 <= shadow_trail_px <= occluder_ref["trail_px"],
        f"threshold shadow_tint_trail_px ({shadow_trail_px}) exceeds occluder limit ({occluder_ref['trail_px']})",
    )

    stationary_tol = thresholds.get("stationary_vector_tolerance_px")
    moving_tol = thresholds.get("moving_vector_tolerance_px")
    _require(
        _is_number(stationary_tol) and float(stationary_tol) == 0.0,
        f"stationary_vector_tolerance_px must be 0.0, got {stationary_tol!r}",
    )
    _require(
        _is_number(moving_tol) and 0.0 < float(moving_tol) <= 1.0 / 16.0,
        f"moving_vector_tolerance_px must be in (0, 0.0625], got {moving_tol!r}",
    )
    _require(
        _is_int(thresholds.get("temporal_trail_diff_cutoff_luma"))
        and thresholds["temporal_trail_diff_cutoff_luma"] == 8,
        "temporal_trail_diff_cutoff_luma must be 8",
    )
    _require(
        _is_int(thresholds.get("history_clamp_excursion_luma"))
        and thresholds["history_clamp_excursion_luma"] == 16,
        "history_clamp_excursion_luma must be 16",
    )
    _require(
        thresholds.get("neighborhood_clamp_kernel") == [3, 3],
        "neighborhood_clamp_kernel must be [3, 3]",
    )
    _require(
        thresholds.get("history_blend_formula") == "(1 - reactive) / 2",
        "history_blend_formula must be '(1 - reactive) / 2'",
    )

    invariants = thresholds.get("mask_invariants")
    _require(isinstance(invariants, dict), "thresholds.mask_invariants must be an object")
    _require(
        invariants.get("format") == motion_schema["const"]["masks"]["format"],
        "mask_invariants.format must match motion-vectors schema",
    )
    _require(
        _is_int(invariants.get("opaque_composition_u8")) and invariants["opaque_composition_u8"] == 0,
        "mask_invariants.opaque_composition_u8 must be 0",
    )
    _require(
        invariants.get("translucent_requires_nonzero_reactive") is True,
        "mask_invariants.translucent_requires_nonzero_reactive must be true",
    )
    _require(
        _is_int(invariants.get("reject_history_reactive_u8")) and invariants["reject_history_reactive_u8"] == 255,
        "mask_invariants.reject_history_reactive_u8 must be 255",
    )
    min_r = invariants.get("min_glass_reactive_u8")
    max_r = invariants.get("max_glass_reactive_u8")
    _require(
        _is_int(min_r) and _is_int(max_r) and 1 <= min_r <= max_r == 255,
        "mask_invariants glass reactive range must satisfy 1 <= min <= max == 255",
    )


def _validate_inventory_mapping(plan: dict, live_inventory: dict[str, set]) -> None:
    mapping = plan.get("inventory_mapping")
    _require(isinstance(mapping, dict), "inventory_mapping must be an object")

    stages = mapping.get("stages")
    draw_classes = mapping.get("draw_classes")
    producers = mapping.get("producers")
    submissions = mapping.get("submissions")
    _require(isinstance(stages, dict), "inventory_mapping.stages must be an object")
    _require(isinstance(draw_classes, dict), "inventory_mapping.draw_classes must be an object")
    _require(isinstance(producers, list), "inventory_mapping.producers must be a list")
    _require(isinstance(submissions, list), "inventory_mapping.submissions must be a list")

    # 1. Transparent stages exact bijection
    plan_stages = set(stages.keys())
    unmapped_stages = live_inventory["stages"] - plan_stages
    orphaned_stages = plan_stages - live_inventory["stages"]
    _require(not unmapped_stages, f"unmapped transparent stages: {sorted(unmapped_stages)}")
    _require(not orphaned_stages, f"orphaned unknown stages in plan: {sorted(orphaned_stages)}")

    # 2. Transparent draw classes exact bijection
    plan_classes = set(draw_classes.keys())
    unmapped_classes = live_inventory["draw_classes"] - plan_classes
    orphaned_classes = plan_classes - live_inventory["draw_classes"]
    _require(not unmapped_classes, f"unmapped transparent draw classes: {sorted(unmapped_classes)}")
    _require(not orphaned_classes, f"orphaned unknown draw classes in plan: {sorted(orphaned_classes)}")

    for stage_name, entry in stages.items():
        _require(isinstance(entry, dict), f"stage {stage_name} entry must be an object")
        _require(
            entry.get("pipeline_phase") in VALID_PIPELINE_PHASES,
            f"stage {stage_name} has invalid pipeline_phase",
        )
        _require(entry.get("writes_motion_vectors") is False, f"stage {stage_name} must not write motion vectors")
        _require(entry.get("writes_scene_depth") is False, f"stage {stage_name} must not write scene depth")
        _require(
            isinstance(entry.get("motion_policy"), str) and bool(entry["motion_policy"].strip()),
            f"stage {stage_name} missing motion_policy",
        )
        _require(
            isinstance(entry.get("mask_policy"), str) and bool(entry["mask_policy"].strip()),
            f"stage {stage_name} missing mask_policy",
        )
        _require(
            entry.get("fallback") in VALID_STAGE_FALLBACKS,
            f"stage {stage_name} has invalid fallback {entry.get('fallback')!r}",
        )
        stage_classes = entry.get("draw_classes")
        _require(
            isinstance(stage_classes, list) and len(stage_classes) > 0
            and set(stage_classes) <= plan_classes,
            f"stage {stage_name} draw_classes must be non-empty subset of mapped draw_classes",
        )

    for class_name, entry in draw_classes.items():
        _require(isinstance(entry, dict), f"draw class {class_name} entry must be an object")
        _require(
            isinstance(entry.get("kind"), str) and bool(entry["kind"].strip()),
            f"draw class {class_name} missing kind",
        )
        class_stages = entry.get("stages")
        _require(
            isinstance(class_stages, list) and len(class_stages) > 0
            and set(class_stages) <= plan_stages,
            f"draw class {class_name} stages must be non-empty subset of mapped stages",
        )
        _require(
            isinstance(entry.get("motion_policy"), str) and bool(entry["motion_policy"].strip()),
            f"draw class {class_name} missing motion_policy",
        )
        _require(
            isinstance(entry.get("mask_policy"), str) and bool(entry["mask_policy"].strip()),
            f"draw class {class_name} missing mask_policy",
        )
        _require(
            entry.get("fallback") in VALID_CLASS_FALLBACKS,
            f"draw class {class_name} has invalid fallback {entry.get('fallback')!r}",
        )

    # 3. Transparent producers exact bijection
    plan_producers: set[tuple[str, str, str]] = set()
    for row in producers:
        _require(isinstance(row, dict), "producer row must be an object")
        key = (row.get("file"), row.get("method"), row.get("owner"))
        _require(
            all(isinstance(part, str) and bool(part.strip()) for part in key),
            f"producer row has invalid fields: {row!r}",
        )
        _require(key not in plan_producers, f"duplicate producer row: {key!r}")
        _require(row.get("owner") in plan_classes, f"producer owner unknown: {row.get('owner')!r}")
        _require(row.get("stage") in plan_stages, f"producer stage unknown: {row.get('stage')!r}")
        plan_producers.add(key)

    unmapped_producers = live_inventory["producers"] - plan_producers
    orphaned_producers = plan_producers - live_inventory["producers"]
    _require(not unmapped_producers, f"unmapped transparent producers: {sorted(unmapped_producers)}")
    _require(not orphaned_producers, f"orphaned unknown producers in plan: {sorted(orphaned_producers)}")

    # 4. Transparent submissions exact bijection
    plan_submissions: set[tuple[str, str, str]] = set()
    for row in submissions:
        _require(isinstance(row, dict), "submission row must be an object")
        key = (row.get("file"), row.get("call"), row.get("owner"))
        _require(
            all(isinstance(part, str) and bool(part.strip()) for part in key),
            f"submission row has invalid fields: {row!r}",
        )
        _require(key not in plan_submissions, f"duplicate submission row: {key!r}")
        transparent_owners = row.get("transparent_owners")
        _require(
            isinstance(transparent_owners, list) and len(transparent_owners) > 0
            and set(transparent_owners) <= plan_classes,
            f"submission {key!r} transparent_owners must be non-empty subset of mapped draw_classes",
        )
        if row["owner"] == "Draw":
            _require(
                set(transparent_owners) == live_inventory["transparent_draw_states"],
                f"Draw submission transparent_owners must match transparent DrawState variants "
                f"{sorted(live_inventory['transparent_draw_states'])}",
            )
        else:
            _require(
                row["owner"] in plan_classes and transparent_owners == [row["owner"]],
                f"submission {key!r} owner must match transparent_owners",
            )
        row_stages = row.get("stages")
        _require(
            isinstance(row_stages, list) and len(row_stages) > 0 and set(row_stages) <= plan_stages,
            f"submission {key!r} stages must be non-empty subset of mapped stages",
        )
        plan_submissions.add(key)

    unmapped_submissions = live_inventory["submissions"] - plan_submissions
    orphaned_submissions = plan_submissions - live_inventory["submissions"]
    _require(not unmapped_submissions, f"unmapped transparent submissions: {sorted(unmapped_submissions)}")
    _require(not orphaned_submissions, f"orphaned unknown submissions in plan: {sorted(orphaned_submissions)}")


def validate_plan(
    plan: dict,
    *,
    live_inventory: dict[str, set],
    motion_schema: dict,
    motion_reference: dict,
    expected_motion_path: str,
    fixture_constants: dict[str, object],
    repo_root: Path = ROOT,
) -> None:
    _require(isinstance(plan, dict), "plan document must be a JSON object")
    _require(
        plan.get("schema") == "luminumbra.transparency_motion_plan.v1",
        f"unexpected plan schema: {plan.get('schema')!r}",
    )
    decision_record = plan.get("decision_record")
    _require(
        isinstance(decision_record, str) and (repo_root / decision_record).is_file(),
        f"decision_record missing: {decision_record!r}",
    )
    _require(
        plan.get("motion_vectors_schema") == "docs/schemas/motion-vectors.v1.schema.json",
        "motion_vectors_schema path mismatch",
    )
    _require(
        plan.get("motion_reference_manifest") == "test/rendering/fixtures/motion_reference.json",
        "motion_reference_manifest path mismatch",
    )
    _require(
        plan.get("draw_history_inventory") == "test/rendering/test_draw_history_inventory.py",
        "draw_history_inventory path mismatch",
    )
    _validate_technique(plan, expected_motion_path)
    _validate_upscaler_inputs(plan, motion_schema)
    _validate_depth_discontinuity(plan)
    _validate_fallback(plan)
    _validate_fixtures_and_thresholds(plan, motion_schema, motion_reference, fixture_constants)
    _validate_inventory_mapping(plan, live_inventory)


class TransparencyMotionPlanTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.inventory_module = load_inventory_module()
        cls.live_inventory = extract_live_transparent_inventory(cls.inventory_module)
        cls.motion_schema = json.loads(MOTION_SCHEMA_PATH.read_text(encoding="utf-8"))
        cls.motion_reference = json.loads(MOTION_REFERENCE_PATH.read_text(encoding="utf-8"))
        cls.expected_motion_path = load_transparent_motion_path()
        cls.fixture_constants = load_fixture_constants()
        cls.committed_plan = json.loads(PLAN_PATH.read_text(encoding="utf-8"))

    def validate(self, plan: dict, live_inventory: dict[str, set] | None = None) -> None:
        validate_plan(
            plan,
            live_inventory=self.live_inventory if live_inventory is None else live_inventory,
            motion_schema=self.motion_schema,
            motion_reference=self.motion_reference,
            expected_motion_path=self.expected_motion_path,
            fixture_constants=self.fixture_constants,
        )

    def test_committed_plan_and_documentation_links_are_valid(self):
        self.validate(copy.deepcopy(self.committed_plan))
        motion_doc = MOTION_HISTORY_DOC.read_text(encoding="utf-8")
        self.assertIn("(@ref transparency-motion)", motion_doc)
        decision_doc = (ROOT / self.committed_plan["decision_record"]).read_text(encoding="utf-8")
        self.assertIn("docs/schemas/motion-vectors.v1.schema.json", decision_doc)
        self.assertIn("docs/schemas/transparency-motion-plan.v1.json", decision_doc)
        self.assertIn("test/rendering/fixtures/motion_reference.json", decision_doc)

    def test_unmapped_transparent_draw_class_fails(self):
        # Simulated new transparent class in the live inventory without a plan entry.
        expanded_inventory = {key: set(value) for key, value in self.live_inventory.items()}
        expanded_inventory["draw_classes"].add("StainedGlassDecal")
        with self.assertRaisesRegex(ValueError, "unmapped transparent draw classes"):
            self.validate(copy.deepcopy(self.committed_plan), live_inventory=expanded_inventory)

        # Removing an existing transparent draw class from the plan fails.
        plan = copy.deepcopy(self.committed_plan)
        del plan["inventory_mapping"]["draw_classes"]["StaticGlass"]
        with self.assertRaisesRegex(ValueError, "unmapped transparent draw classes"):
            self.validate(plan)

        # Removing an existing transparent stage, producer, or submission fails.
        for kind, mutator, pattern in (
            ("stage", lambda p: p["inventory_mapping"]["stages"].pop("glass_oit_accum"), "unmapped transparent stages"),
            ("producer", lambda p: p["inventory_mapping"]["producers"].pop(), "unmapped transparent producers"),
            ("submission", lambda p: p["inventory_mapping"]["submissions"].pop(), "unmapped transparent submissions"),
        ):
            with self.subTest(kind=kind):
                mutated = copy.deepcopy(self.committed_plan)
                mutator(mutated)
                with self.assertRaisesRegex(ValueError, pattern):
                    self.validate(mutated)

    def test_orphaned_unknown_plan_entry_fails(self):
        # Unknown draw class in the plan not present in test_draw_history_inventory.py.
        plan = copy.deepcopy(self.committed_plan)
        plan["inventory_mapping"]["draw_classes"]["PhantomGlass"] = {
            "kind": "fixed_command",
            "stages": ["glass_oit_accum"],
            "motion_policy": "retain_underlying_opaque_motion",
            "mask_policy": "emit_composition_one_minus_reveal_and_reactive_r8_unorm",
            "fallback": "reject_history",
        }
        with self.assertRaisesRegex(ValueError, "orphaned unknown draw classes"):
            self.validate(plan)

        # Unknown stage in the plan not present in inventory.
        plan = copy.deepcopy(self.committed_plan)
        plan["inventory_mapping"]["stages"]["phantom_glass_pass"] = copy.deepcopy(
            plan["inventory_mapping"]["stages"]["glass_oit_accum"]
        )
        with self.assertRaisesRegex(ValueError, "orphaned unknown stages"):
            self.validate(plan)

        # Unknown producer in the plan not present in inventory.
        plan = copy.deepcopy(self.committed_plan)
        plan["inventory_mapping"]["producers"].append({
            "file": "passes/PhantomPass.cpp",
            "method": "draw_phantom",
            "owner": "GlassAccum",
            "stage": "glass_oit_accum",
        })
        with self.assertRaisesRegex(ValueError, "orphaned unknown producers"):
            self.validate(plan)

        # Unknown submission in the plan not present in inventory.
        plan = copy.deepcopy(self.committed_plan)
        plan["inventory_mapping"]["submissions"].append({
            "file": "rhi/gl/PhantomDraw.cpp",
            "call": "glDrawArrays",
            "owner": "GlassAccum",
            "transparent_owners": ["GlassAccum"],
            "stages": ["glass_oit_accum"],
        })
        with self.assertRaisesRegex(ValueError, "orphaned unknown submissions"):
            self.validate(plan)

    def test_missing_or_invalid_fallback_fails(self):
        cases = (
            ("missing_block", lambda p: p.pop("fallback"), "fallback must be an object"),
            ("wrong_mode", lambda p: p["fallback"].__setitem__("mode", "blend_unclamped"), "fallback.mode"),
            ("low_reactive", lambda p: p["fallback"].__setitem__("reactive_u8", 128), "fallback.reactive_u8"),
            ("nonzero_weight", lambda p: p["fallback"].__setitem__("history_weight", 0.25), "fallback.history_weight"),
            ("empty_triggers", lambda p: p["fallback"].__setitem__("triggers", []), "fallback.triggers"),
            (
                "missing_required_trigger",
                lambda p: p["fallback"]["triggers"].remove("opaque_depth_disocclusion_behind_glass"),
                "fallback.triggers missing",
            ),
            (
                "invalid_stage_fallback",
                lambda p: p["inventory_mapping"]["stages"]["glass_oit_resolve"].__setitem__("fallback", "ignore"),
                "invalid fallback",
            ),
            (
                "invalid_class_fallback",
                lambda p: p["inventory_mapping"]["draw_classes"]["GlassAccum"].__setitem__("fallback", "ignore"),
                "invalid fallback",
            ),
        )
        for name, mutate, pattern in cases:
            with self.subTest(case=name):
                plan = copy.deepcopy(self.committed_plan)
                mutate(plan)
                with self.assertRaisesRegex(ValueError, pattern):
                    self.validate(plan)

    def test_loosened_thresholds_fail(self):
        cases = (
            ("glass_max_error", lambda p: p["thresholds"].__setitem__("glass_max_error", 3), "glass_max_error"),
            ("glass_trail_px", lambda p: p["thresholds"].__setitem__("glass_trail_px", 1), "glass_trail_px"),
            ("shadow_tint_max_error", lambda p: p["thresholds"].__setitem__("shadow_tint_max_error", 9), "shadow_tint_max_error"),
            ("shadow_tint_trail_px", lambda p: p["thresholds"].__setitem__("shadow_tint_trail_px", 1), "shadow_tint_trail_px"),
            (
                "stationary_vector_tolerance",
                lambda p: p["thresholds"].__setitem__("stationary_vector_tolerance_px", 0.01),
                "stationary_vector_tolerance_px",
            ),
            (
                "moving_vector_tolerance",
                lambda p: p["thresholds"].__setitem__("moving_vector_tolerance_px", 0.125),
                "moving_vector_tolerance_px",
            ),
        )
        for name, mutate, pattern in cases:
            with self.subTest(case=name):
                plan = copy.deepcopy(self.committed_plan)
                mutate(plan)
                with self.assertRaisesRegex(ValueError, pattern):
                    self.validate(plan)

    def test_rhi_allocations_match_reconstruction_masks(self):
        masks = self.motion_schema["const"]["masks"]
        self.assertEqual(self.committed_plan["upscaler_inputs"]["masks"], masks)
        self.assertEqual((masks["format"], masks["extent"]), ("R8_UNORM", "render"))
        resources = (RENDER / "rhi/gl/DrawResources.cpp").read_text(encoding="utf-8")
        allocation = resources.split("prepare_transparency_masks(", 1)[1]
        allocation = allocation.split("TargetHandle create_color_target(", 1)[0]
        names = re.findall(r'prepare\("([a-z_]+)"\)', allocation)
        self.assertCountEqual(names, masks.keys() - {"format", "extent"})
        self.assertRegex(allocation, r"create_color\(\s*registry,\s*key,\s*extent,\s*ColorFormat::R8Unorm,")
        self.assertRegex(resources, r"case ColorFormat::R8Unorm:\s*d\.format = StorageFormat::R8Unorm;")
        storage = (RENDER / "rhi/gl/ResourceStorage.cpp").read_text(encoding="utf-8")
        self.assertRegex(storage, r"case StorageFormat::R8Unorm:\s*"
                                  r"return \{GL_R8, GL_RED, GL_UNSIGNED_BYTE\};")
        producer = (RENDER / "RenderPipeline.cpp").read_text(encoding="utf-8")
        self.assertRegex(producer, r"prepare_transparency_masks\(\s*m_render_registry,\s*"
                                   r"\{m_internal_width, m_internal_height\}")

    def test_mismatched_mask_or_motion_schema_fails(self):
        cases = (
            ("mask_extent", lambda p: p["upscaler_inputs"]["masks"].__setitem__("extent", "output"), "masks"),
            ("mask_format", lambda p: p["upscaler_inputs"]["masks"].__setitem__("format", "R16F"), "masks"),
            ("motion_format", lambda p: p["upscaler_inputs"].__setitem__("motion_format", "RGBA16F"), "motion_format"),
            ("jitter_in_vectors", lambda p: p["upscaler_inputs"].__setitem__("jitter_in_vectors", True), "jitter_in_vectors"),
            ("depth_reversed_z", lambda p: p["upscaler_inputs"].__setitem__("depth_reversed_z", False), "depth_reversed_z"),
            (
                "mask_invariants_format",
                lambda p: p["thresholds"]["mask_invariants"].__setitem__("format", "R16F"),
                "mask_invariants.format",
            ),
        )
        for name, mutate, pattern in cases:
            with self.subTest(case=name):
                plan = copy.deepcopy(self.committed_plan)
                mutate(plan)
                with self.assertRaisesRegex(ValueError, pattern):
                    self.validate(plan)

    def test_invalid_depth_discontinuity_handling_fails(self):
        cases = (
            (
                "opaque_depth_not_retained",
                lambda p: p["depth_discontinuity_handling"].__setitem__("opaque_depth_retained", False),
                "opaque_depth_retained",
            ),
            (
                "disocclusion_disabled",
                lambda p: p["depth_discontinuity_handling"].__setitem__("disocclusion_on_depth_mismatch", False),
                "disocclusion_on_depth_mismatch",
            ),
            (
                "refraction_offset_too_loose",
                lambda p: p["depth_discontinuity_handling"].__setitem__("max_refractive_offset_px_before_reject", 4.0),
                "max_refractive_offset_px_before_reject",
            ),
        )
        for name, mutate, pattern in cases:
            with self.subTest(case=name):
                plan = copy.deepcopy(self.committed_plan)
                mutate(plan)
                with self.assertRaisesRegex(ValueError, pattern):
                    self.validate(plan)

    def test_mismatched_fixture_or_technique_fails(self):
        cases = (
            (
                "wrong_fingerprint",
                lambda p: p["fixture_requirements"].__setitem__("expected_fnv1a64", "0000000000000000"),
                "expected_fnv1a64",
            ),
            (
                "wrong_frame_count",
                lambda p: p["fixture_requirements"].__setitem__("frame_count", 5),
                "frame_count",
            ),
            (
                "wrong_technique_id",
                lambda p: p["technique"].__setitem__("id", "per_layer_motion_vectors"),
                "technique.id",
            ),
            (
                "writes_motion_vectors",
                lambda p: p["technique"].__setitem__("writes_motion_vectors", True),
                "overwrite opaque motion vectors",
            ),
        )
        for name, mutate, pattern in cases:
            with self.subTest(case=name):
                plan = copy.deepcopy(self.committed_plan)
                mutate(plan)
                with self.assertRaisesRegex(ValueError, pattern):
                    self.validate(plan)


if __name__ == "__main__":
    unittest.main()
