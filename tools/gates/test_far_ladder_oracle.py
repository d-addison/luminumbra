"""File-only verification for the same helper used by FarLodHorizon. No GL/build."""
import copy
import json
import tempfile
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from far_ladder_oracle import (ArtifactError, IDENTITY, SNAPSHOT_FIELDS, TIER_COUNTERS,
                               legacy_count, read_artifact, validate_artifact,
                               validate_manifest, wanted_tiles)


def fixture(mode="ladder", mixed=False, camera=(-512.0, 12.0, 1024.0)):
    x, y, z = camera
    wanted = wanted_tiles(x, z)
    counts = [sum(key[0] == tier for key in wanted) for tier in range(1, 6)]
    tiers = []
    for tier, count in enumerate(counts, 1):
        counters = dict.fromkeys(TIER_COUNTERS, 0)
        counters.update(tier=tier, pool_limit_bytes=256*1024*1024)
        if mode == "ladder":
            counters.update(wanted=count, current_covering=count, settled=count, empty_pairs=count, water_known_dry_tiles=count)
        tiers.append(counters)
    tiles = []
    if mode == "ladder":
        for key in wanted:
            identity = dict(world_epoch=7, content_identity=42, cave_policy=0,
                            key=list(key), bake_generation=5, span_generation=2)
            tiles.append(dict(desired=identity, built=copy.deepcopy(identity), has_pair=True,
                              state="Empty", current=True, span_ok=True, eligibility=4,
                              requested_span=[-256, 80], built_span=[-320, 128], water_complete=True,
                              water_known_dry=True, terrain_indices=0, water_indices=0))
        if mixed:
            tiles[0]["state"] = "Uploaded"
            tiles[0]["terrain_indices"] = 6
            tier = tiers[tiles[0]["desired"]["key"][0] - 1]
            tier.update(uploaded_pairs=1, empty_pairs=tier["empty_pairs"]-1,
                        draws=1, indices=6, retained_gpu_logical_store_bytes=144,
                        pool_gpu_logical_store_bytes=144)
    snapshot = dict(requested_mode=mode, effective_mode=mode, refusal="None", submission_refusal="None", suppression="None",
                    selected=mode == "ladder", world_epoch=7, frame_id=9, content_identity=42,
                    bake_generation=5, far_plane_m=17408 if mode == "ladder" else 3200,
                    requested_cave_policy=0, bound_cave_policy=0 if mode == "ladder" else None,
                    numeric_policy=1, captured=True, complete=True,
                    advancement_occurred=True, submission_occurred=mixed,
                    draws=int(mixed), indices=6 if mixed else 0, ladder_water_available=mode == "ladder", water_capability=1 if mode == "ladder" else 0,
                    memory_sampling="asynchronous_diagnostic_not_atomic_admission", gpu_bytes_kind="logical_stores",
                    camera=list(camera), frame_upload=dict(attempts=0, debited_bytes=0, successful_bytes=0,
                                                          horizon_refused=False), tiers=tiers, tiles=tiles)
    row = dict(name="origin", camera=dict(world_x=x, world_y=y, world_z=z, yaw_degrees=0, pitch_degrees=0),
               settle_seconds=4.5, ready_within_deadline=True, paired_capture_preserved=True, snapshot=snapshot,
               legacy=dict(regions_wanted=legacy_count(x, z), regions_resident=legacy_count(x, z), regions_missing=0),
               ladder=dict(wanted_error="None", expected_tiles=[list(key) for key in wanted],
                           expected_by_tier=counts, resident_tiles=[list(key) for key in wanted] if mode == "ladder" else [],
                           stale_tiles=0))
    artifact = dict(schema="luminumbra.farlod_horizon.v2", mode=mode, world_preset="fixture",
                ladder_checked=mode == "ladder", expected_stations=1, stations=[row], complete=True,
                ladder_water="combined_immutable_observation" if mode == "ladder" else "legacy_compatibility")
    if mode == "legacy":
        artifact.update(camera=dict(world_x=x, world_z=z),
                        legacy=dict(row["legacy"], region_size_m=512, f1_outer_range_m=768, f2_outer_range_m=3000),
                        ladder=copy.deepcopy(row["ladder"]))
    return artifact


def submission_fixture(draws=(1, 1), indices=(3, 6)):
    """Two Uploaded tiers; aggregate evidence exactly matches the tier sums."""
    a = fixture()
    s = a["stations"][0]["snapshot"]
    for tier_number, draw_count, index_count in zip((1, 2), draws, indices):
        uploaded = [t for t in s["tiles"] if t["desired"]["key"][0] == tier_number][:draw_count]
        for tile in uploaded:
            tile["state"] = "Uploaded"
            tile["terrain_indices"] = index_count // draw_count
        tier = s["tiers"][tier_number - 1]
        tier.update(uploaded_pairs=draw_count, empty_pairs=tier["empty_pairs"]-draw_count,
                    draws=draw_count, indices=index_count)
    s.update(draws=sum(draws), indices=sum(indices), submission_occurred=True)
    return a


def wet_fixture():
    a = fixture(mixed=True)
    s = a["stations"][0]["snapshot"]
    s["water_capability"] = 2
    tile = s["tiles"][0]
    tile.update(terrain_indices=0, water_indices=6, water_known_dry=False)
    tier = s["tiers"][tile["desired"]["key"][0] - 1]
    tier.update(water_known_dry_tiles=tier["water_known_dry_tiles"]-1, water_wet_tiles=1,
                retained_water_indices=6, submitted_water_indices=6)
    return a


def invalid_water_fixtures():
    controls = []
    for name in ("unavailable", "zero_water_submission", "terrain_only", "incomplete_water", "wet_empty",
                 "false_dry", "missing_water_field", "retained_as_submitted"):
        a = wet_fixture()
        s = a["stations"][0]["snapshot"]
        tier, tile = s["tiers"][0], s["tiles"][0]
        if name == "unavailable": s.update(water_capability=0, ladder_water_available=False)
        if name == "zero_water_submission": tier["submitted_water_indices"] = 0
        if name == "terrain_only": tile.update(water_indices=0, terrain_indices=6, water_known_dry=True)
        if name == "incomplete_water": tile["water_complete"] = False
        if name == "wet_empty": tile["state"] = "Empty"
        if name == "false_dry": s["water_capability"] = 1
        if name == "missing_water_field": del tile["water_complete"]
        if name == "retained_as_submitted": tier["retained_water_indices"] = 12
        controls.append((name, a))
    return controls


def invalid_submission_fixtures():
    return (
        ("reviewer_zero_and_six", submission_fixture(indices=(0, 6))),
        ("not_triangle_aligned", submission_fixture(indices=(4, 6))),
        ("too_few_indices", submission_fixture(draws=(3, 1), indices=(6, 6))),
    )


def required_station_fixture(mode="ladder"):
    a = fixture(mode)
    original = a["stations"][0]
    a["stations"] = []
    for i, (name, yaw, pitch) in enumerate((("eye_yaw_000", 0, 0), ("eye_yaw_090", 90, 0),
                                           ("eye_yaw_180", 180, 0), ("eye_yaw_270", 270, 0),
                                           ("elevated", 45, -20))):
        row = copy.deepcopy(original)
        row["name"] = name
        row["camera"].update(yaw_degrees=yaw, pitch_degrees=pitch)
        row["snapshot"]["frame_id"] += i
        if name == "elevated":
            row["camera"]["world_y"] += 78.2
            row["snapshot"]["camera"][1] += 78.2
        a["stations"].append(row)
    a["expected_stations"] = 5
    return a


def manifest_fixture(horizon_x=32):
    a = required_station_fixture()
    a["world_seed"] = 424242
    for row in a["stations"]:
        row["kind"] = "fixed"
    manifest = dict(schema="luminumbra.farlod_stations.v1", world_preset="fixture",
                    seed=424242, stations=[])
    for index, (kind, y) in enumerate((("deep-interior", -48), ("horizon-16km", 120))):
        name = "custom-" + kind
        x = horizon_x if kind == "horizon-16km" else 32
        pose = dict(x=x, y=y, z=-32, yaw=0, pitch=0)
        manifest["stations"].append(dict(name=name, kind=kind, pose=pose))
        row = fixture(camera=(x, y, -32))["stations"][0]
        row.update(name=name, kind=kind, requested_pose=pose.copy())
        s = row["snapshot"]
        s["frame_id"] = 14 + index
        if kind == "horizon-16km":
            # +X endpoint at (16416,-32) lies in tile (5,2,-1).
            tile = next(t for t in s["tiles"] if t["desired"]["key"] == [5, 2, -1])
            tile.update(state="Uploaded", terrain_indices=3)
            tier = s["tiers"][4]
            tier.update(draws=1, indices=3, uploaded_pairs=1, empty_pairs=tier["empty_pairs"]-1)
            s.update(submission_occurred=True, draws=1, indices=3)
            row["horizon_control"] = dict(radius_m=16384, below_horizon_pixels=1000,
                below_horizon_sky_pixels=19, void_cluster_count=0, band_resolved=True,
                band_pixels=1000, band_sky_pixels=19, band_void_cluster_count=0,
                far_attributable_sliver_px=142)
        a["stations"].append(row)
    a["expected_stations"] = len(a["stations"])
    return a, manifest


class ManifestTests(unittest.TestCase):
    def test_manifest_requires_fixed_and_discovered_stations(self):
        artifact, manifest = manifest_fixture()
        self.assertTrue(validate_artifact(artifact, manifest=manifest)["LadderChecked"])
        for fault in ("missing", "renamed", "wrong-kind", "pose", "custom-manifest",
                      "wrong-preset", "wrong-seed", "missing-fixed", "reordered"):
            a, m = copy.deepcopy((artifact, manifest))
            row = a["stations"][5]
            if fault == "missing":
                del a["stations"][5]
                a["expected_stations"] -= 1
            if fault == "missing-fixed":
                del a["stations"][2]
                a["expected_stations"] -= 1
            if fault == "renamed": row["name"] = "other"
            if fault == "wrong-kind": row["kind"] = "arch"
            if fault == "pose":
                row["camera"]["world_y"] += 1
                row["snapshot"]["camera"][1] += 1
            if fault == "custom-manifest": m["stations"][0]["pose"]["yaw"] = -90
            if fault == "wrong-preset": m["world_preset"] = "other"
            if fault == "wrong-seed": m["seed"] += 1
            if fault == "reordered": m["stations"].reverse()
            with self.subTest(fault=fault), self.assertRaisesRegex(ArtifactError, "manifest"):
                validate_artifact(a, manifest=m)

    def test_manifest_pose_all_axes_and_exact_request(self):
        for field in ("world_x", "world_y", "world_z", "yaw_degrees", "pitch_degrees"):
            a, m = manifest_fixture()
            row = a["stations"][5]
            row["camera"][field] += 0.06
            with self.subTest(field=field), self.assertRaisesRegex(ArtifactError, "manifest pose"):
                validate_artifact(a, manifest=m)
        a, m = manifest_fixture()
        a["stations"][5]["camera"]["yaw_degrees"] = 360.01
        validate_artifact(a, manifest=m)
        m["stations"][0]["pose"]["y"] += 0.001
        with self.assertRaisesRegex(ArtifactError, "manifest"):
            validate_artifact(a, manifest=m)

    def test_invalid_manifests_and_name_only_bypass(self):
        a, m = manifest_fixture()
        for mutation in (lambda s: s.clear(), lambda s: s.append(s[0]),
                         lambda s: s[0].update(kind="unknown"), lambda s: s[0].update(name="../escape"),
                         lambda s: s[0].update(name="elevated"), lambda s: s[0]["pose"].update(x=True),
                         lambda s: s[0]["pose"].update(yaw=float("nan")),
                         lambda s: s[0]["pose"].update(pitch=90), lambda s: s[0]["pose"].pop("z")):
            bad = copy.deepcopy(m)
            mutation(bad["stations"])
            with self.assertRaises(ArtifactError):
                validate_artifact(a, manifest=bad)
        with self.assertRaisesRegex(ArtifactError, "manifest"):
            validate_artifact(a, required_stations=[row["name"] for row in a["stations"]])

    def test_manifest_cannot_request_unrepresentable_camera(self):
        _, manifest = manifest_fixture()
        manifest["stations"][0]["pose"]["x"] = 8388607.75
        with self.assertRaisesRegex(ArtifactError, "precision"):
            validate_manifest(manifest)

    def test_outer_tile_just_touching_from_outside_cannot_cover_inward_band(self):
        # At the origin, tile (5,2,-1) starts at 16384. A draw there alone
        # provides no geometry on the inner side of the horizon.
        artifact, manifest = manifest_fixture(horizon_x=0)
        with self.assertRaisesRegex(ArtifactError, "missing outer draw"):
            validate_artifact(artifact, manifest=manifest)

    def test_16km_control_rejects_short_radius_empty_edge_sky_seam_and_sliver(self):
        for field, bad in (("radius_m", 16383), ("below_horizon_pixels", 0),
                           ("below_horizon_sky_pixels", 20), ("void_cluster_count", 1),
                           ("band_resolved", False), ("band_pixels", 0), ("band_sky_pixels", 20),
                           ("band_void_cluster_count", 1), ("far_attributable_sliver_px", 143)):
            a, m = manifest_fixture()
            a["stations"][-1]["horizon_control"][field] = bad
            with self.subTest(field=field), self.assertRaisesRegex(ArtifactError, "horizon control"):
                validate_artifact(a, manifest=m)
        a, m = manifest_fixture()
        row = a["stations"][-1]
        row["snapshot"] = fixture(camera=(32, 120, -32))["stations"][0]["snapshot"]
        row["snapshot"]["frame_id"] = 15
        with self.assertRaisesRegex(ArtifactError, "horizon control"):
            validate_artifact(a, manifest=m)
        a, m = manifest_fixture()
        row = a["stations"][-1]
        row["ladder"]["resident_tiles"].remove([5, 2, -1])
        with self.assertRaisesRegex(ArtifactError, "missing_expected"):
            validate_artifact(a, manifest=m)

    def test_cli_manifest_mismatch(self):
        with tempfile.TemporaryDirectory() as d:
            artifact = Path(d) / "artifact.json"
            manifest = Path(d) / "manifest.json"
            a, m = manifest_fixture()
            artifact.write_text(json.dumps(a), encoding="utf-8")
            cmd = [sys.executable, "-B", str(Path(__file__).with_name("far_ladder_oracle.py")),
                   "validate", str(artifact), "--manifest", str(manifest)]
            manifest.write_text(json.dumps(m), encoding="utf-8")
            subprocess.run(cmd, check=True, capture_output=True)
            m["stations"][0]["pose"]["x"] += 1
            manifest.write_text(json.dumps(m), encoding="utf-8")
            result = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("manifest", result.stderr)


class HorizonValidatorTests(unittest.TestCase):
    def test_default_renderer_requires_ladder_and_legacy_is_explicit(self):
        self.assertTrue(validate_artifact(fixture())["LadderChecked"])
        with self.assertRaisesRegex(ArtifactError, "wrong-mode"):
            validate_artifact(fixture("legacy"))
        self.assertFalse(validate_artifact(fixture("legacy"), "legacy")["LadderChecked"])
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "artifact.json"
            helper = Path(__file__).with_name("far_ladder_oracle.py")
            for mode in ("ladder", "legacy"):
                path.write_text(json.dumps(required_station_fixture(mode)), encoding="utf-8")
                result = subprocess.run([sys.executable, "-B", str(helper), "validate", str(path)],
                                        capture_output=True, text=True)
                with self.subTest(mode=mode):
                    if mode == "ladder":
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertTrue(json.loads(result.stdout)["LadderChecked"])
                    else:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("wrong-mode", result.stderr)

    def test_wet_fixture_and_all_water_negative_controls(self):
        self.validate(wet_fixture())
        for name, artifact in invalid_water_fixtures():
            with self.subTest(name=name), self.assertRaises(ArtifactError):
                self.validate(artifact)

    def validate(self, a, **kwargs):
        return validate_artifact(a, a["mode"], **kwargs)

    def refused(self, mutate, message=None):
        a = fixture(mixed=True)
        mutate(a)
        with self.assertRaises(ArtifactError) as error:
            self.validate(a)
        if message:
            self.assertIn(message, str(error.exception))

    def test_independent_oracle_published_counts_boundaries_and_negative_translation(self):
        # Pinned independently in #199's existing PowerShell contract.
        for x, z in ((0, 0), (-512, 1024)):
            self.assertEqual(legacy_count(x, z), 132)
            actual = wanted_tiles(x, z)
            self.assertEqual(len(actual), len(set(actual)))
            if x == 0 and z == 0:
                for tier in range(1, 5):
                    self.assertEqual(sum(k[0] == tier for k in actual), 24)
        origin = set(wanted_tiles(0, 0))
        translated = set(wanted_tiles(-8192, 8192))
        self.assertEqual(translated, {(t, x - 8192 // (512*2**(t-1)), z + 8192 // (512*2**(t-1))) for t, x, z in origin})
        for tier in range(1, 6):
            spacing = 4 * 2**(tier - 1)
            edge = 128 * spacing
            radius = 256 * spacing + (4 * spacing if tier < 5 else 0)
            self.assertIn((tier, 0, 0), wanted_tiles(-radius, edge / 2))
            self.assertNotIn((tier, 0, 0), wanted_tiles(-radius - 0.25, edge / 2))
        # V5 contact at exactly 16384 includes cell whose nearest point is x=16384.
        self.assertIn((5, 2, 0), origin)
        self.assertNotIn((5, 2, 0), wanted_tiles(-0.001, 0))
        for x in (float("nan"), float("inf"), 8388608.01):
            with self.assertRaises(ArtifactError):
                wanted_tiles(x, 0)

    def test_valid_empty_and_mixed_fixtures(self):
        self.assertTrue(self.validate(fixture())["LadderChecked"])
        self.assertTrue(self.validate(fixture(mixed=True))["LadderChecked"])
        # GPU pool includes the owner's logical ownership store even with Empty.
        a = fixture()
        a["stations"][0]["snapshot"]["tiers"][4]["pool_gpu_logical_store_bytes"] = 131072
        self.validate(a)

    def test_legacy_is_explicitly_unqualified(self):
        a = fixture("legacy")
        self.assertFalse(self.validate(a)["LadderChecked"])
        with self.assertRaises(ArtifactError):
            validate_artifact(a, "ladder")
        del a["ladder_checked"]
        with self.assertRaises(ArtifactError):
            self.validate(a)

    def test_legacy_preserves_requested_box_filtered_with_absent_or_distinct_bound_policy(self):
        for bound in (None, 0):
            a = fixture("legacy")
            snapshot = a["stations"][0]["snapshot"]
            snapshot.update(requested_cave_policy=1, bound_cave_policy=bound)
            a = json.loads(json.dumps(a))
            self.assertFalse(self.validate(a)["LadderChecked"])
            self.assertEqual(a["stations"][0]["snapshot"]["requested_cave_policy"], 1)
            self.assertEqual(a["stations"][0]["snapshot"]["bound_cave_policy"], bound)
        a = fixture("legacy")
        a["stations"][0]["snapshot"]["requested_cave_policy"] = None
        self.assertFalse(self.validate(a)["LadderChecked"])

    def test_ladder_requires_valid_matching_requested_and_bound_cave_policies(self):
        for requested, bound in ((1, None), (1, 0), (None, 0), (None, None)):
            with self.subTest(requested=requested, bound=bound):
                self.refused(lambda a: a["stations"][0]["snapshot"].update(
                    requested_cave_policy=requested, bound_cave_policy=bound), "cave policy binding")
        a = fixture()
        snapshot = a["stations"][0]["snapshot"]
        snapshot.update(requested_cave_policy=1, bound_cave_policy=1)
        with self.assertRaisesRegex(ArtifactError, "stale binding identity"):
            self.validate(a)
        for tile in snapshot["tiles"]:
            tile["desired"]["cave_policy"] = tile["built"]["cave_policy"] = 1
        self.assertTrue(self.validate(a)["LadderChecked"])

    def test_cave_policy_fields_reject_invalid_codes_and_types(self):
        for mode in ("legacy", "ladder"):
            for field in ("requested_cave_policy", "bound_cave_policy"):
                for value in (2, -1, True, False, 0.0, "none"):
                    a = fixture(mode)
                    a["stations"][0]["snapshot"][field] = value
                    with self.subTest(mode=mode, field=field, value=value), self.assertRaises(ArtifactError):
                        self.validate(a)

    def test_station_binding_preserves_each_cave_policy_independently(self):
        for field, value in (("requested_cave_policy", 1), ("bound_cave_policy", 0)):
            a = fixture("legacy")
            second = copy.deepcopy(a["stations"][0])
            second["name"] = "other"
            second["snapshot"]["frame_id"] += 1
            second["snapshot"][field] = value
            a["stations"].append(second)
            a["expected_stations"] = 2
            with self.subTest(field=field), self.assertRaisesRegex(ArtifactError, "stale station binding"):
                self.validate(a, required_stations=("origin", "other"))

    def test_schema_completeness_every_snapshot_and_counter_field(self):
        for field in SNAPSHOT_FIELDS:
            with self.subTest(snapshot=field):
                self.refused(lambda a: a["stations"][0]["snapshot"].pop(field))
        for field in TIER_COUNTERS:
            with self.subTest(counter=field):
                self.refused(lambda a: a["stations"][0]["snapshot"]["tiers"][0].pop(field))
        for field in IDENTITY:
            with self.subTest(identity=field):
                self.refused(lambda a: a["stations"][0]["snapshot"]["tiles"][0]["built"].pop(field))

    def test_each_station_deadline_and_readiness(self):
        a = fixture()
        a["stations"][0]["settle_seconds"] = 90
        self.validate(a)
        a["stations"][0]["settle_seconds"] = 90.001
        with self.assertRaisesRegex(ArtifactError, "timeout"):
            self.validate(a)
        self.refused(lambda a: a["stations"][0].update(ready_within_deadline=False), "not ready")
        self.refused(lambda a: a["stations"][0].update(paired_capture_preserved=False), "not preserved")
        a = fixture()
        second = copy.deepcopy(a["stations"][0])
        second["name"] = "other"
        second["snapshot"]["frame_id"] += 1
        a["stations"].append(second)
        a["expected_stations"] = 2
        self.validate(a, required_stations=("origin", "other"))
        second["settle_seconds"] = 91
        with self.assertRaisesRegex(ArtifactError, "timeout"):
            self.validate(a)

    def test_wrong_mode_refusal_and_stale_binding_generation_or_camera(self):
        for field, value in (("effective_mode", "legacy"), ("requested_mode", "legacy"),
                             ("refusal", "ShaderProgramUnavailable"), ("suppression", "SubmissionOverride"),
                             ("world_epoch", 8), ("bake_generation", 6), ("content_identity", 43),
                             ("far_plane_m", 3200), ("camera", [0, 0, 0])):
            with self.subTest(field=field):
                self.refused(lambda a: a["stations"][0]["snapshot"].update({field: value}))
        self.refused(lambda a: a["stations"][0]["snapshot"]["tiles"][0]["built"].update(span_generation=1), "stale-generation")
        self.refused(lambda a: a["stations"][0]["snapshot"]["tiles"][0].update(span_ok=False), "spanning")
        self.refused(lambda a: a["stations"][0]["snapshot"]["tiles"][0].update(built_span=[-128, 128]), "span refusal")

    def test_independent_oracle_disagreement_and_omitted_tile_tier_station(self):
        self.refused(lambda a: a["stations"][0]["ladder"]["expected_tiles"].pop(), "oracle disagreement")
        self.refused(lambda a: a["stations"][0]["ladder"]["resident_tiles"].pop(), "missing_expected")
        self.refused(lambda a: a["stations"][0]["snapshot"]["tiles"].pop(), "missing_expected")
        self.refused(lambda a: a["stations"][0]["snapshot"]["tiers"].pop(), "omitted tier")
        self.refused(lambda a: a["stations"][0]["ladder"]["expected_by_tier"].pop(), "omitted expected tier")
        self.refused(lambda a: a["stations"].clear(), "missing station")
        with self.assertRaisesRegex(ArtifactError, "oracle disagreement"):
            self.validate(fixture(), oracle=lambda x, z: wanted_tiles(x + 600, z))
        with self.assertRaisesRegex(ArtifactError, "required station"):
            self.validate(fixture(), required_stations=("origin", "omitted"))

    def test_rejected_horizon_and_counters_are_not_submission_proof(self):
        self.refused(lambda a: a["stations"][0]["snapshot"]["tiers"][0].update(rejected=1), "rejected")
        self.refused(lambda a: a["stations"][0]["snapshot"]["frame_upload"].update(horizon_refused=True), "horizon refusal")
        self.refused(lambda a: a["stations"][0]["snapshot"].update(draws=0, indices=0, submission_occurred=False), "draw totals")
        self.refused(lambda a: a["stations"][0]["snapshot"]["tiers"][0].update(draws=0, indices=0), "GL submission")
        self.refused(lambda a: a["stations"][0]["snapshot"].update(draws=True), "integer")

    def test_each_nonzero_draw_tier_requires_enough_triangle_indices(self):
        self.validate(submission_fixture())  # exactly 3 indices for one draw is valid
        self.validate(submission_fixture(draws=(3, 1), indices=(9, 6)))
        for fault, a in invalid_submission_fixtures():
            with self.subTest(fault=fault), self.assertRaisesRegex(ArtifactError, "invalid submitted index count"):
                self.validate(a)

    def test_aggregate_submission_must_equal_per_tier_sums(self):
        for field, increment in (("draws", 1), ("indices", 3)):
            a = submission_fixture(indices=(6, 6))
            a["stations"][0]["snapshot"][field] += increment
            with self.subTest(field=field), self.assertRaisesRegex(ArtifactError, "per-tier draw totals differ"):
                self.validate(a)

    def test_gate_cli_rejects_corrupt_per_tier_submission(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "artifact.json"
            helper = Path(__file__).with_name("far_ladder_oracle.py")
            for fault, a in invalid_submission_fixtures():
                path.write_text(json.dumps(a), encoding="utf-8")
                result = subprocess.run([sys.executable, "-B", str(helper), "validate", str(path),
                                         "--renderer", "ladder", "--station", "origin"],
                                        capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, fault)
                self.assertIn("invalid submitted index count", result.stderr, fault)
            for field, increment in (("draws", 1), ("indices", 3)):
                a = submission_fixture(indices=(6, 6))
                a["stations"][0]["snapshot"][field] += increment
                path.write_text(json.dumps(a), encoding="utf-8")
                result = subprocess.run([sys.executable, "-B", str(helper), "validate", str(path),
                                         "--renderer", "ladder", "--station", "origin"],
                                        capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, field)
                self.assertIn("per-tier draw totals differ", result.stderr, field)

    def test_aggregate_only_v2_and_reused_station_frames_do_not_qualify(self):
        a = fixture()
        del a["stations"]
        with self.assertRaises(ArtifactError):
            self.validate(a)
        a = fixture()
        second = copy.deepcopy(a["stations"][0])
        second["name"] = "other"
        a["stations"].append(second)
        a["expected_stations"] = 2
        with self.assertRaisesRegex(ArtifactError, "stale frame"):
            self.validate(a)
        self.refused(lambda a: a["stations"][0]["snapshot"].update(submission_refusal="BackendUnavailable"), "refusal")

    def test_gate_cli_requires_stations_and_matching_renderer(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "artifact.json"
            path.write_text(json.dumps(fixture(mixed=True)), encoding="utf-8")
            helper = Path(__file__).with_name("far_ladder_oracle.py")
            base = [sys.executable, "-B", str(helper), "validate", str(path)]
            missing = subprocess.run(base + ["--renderer", "ladder"], capture_output=True, text=True)
            self.assertNotEqual(missing.returncode, 0)
            self.assertIn("required station", missing.stderr)
            wrong = subprocess.run(base + ["--renderer", "legacy", "--station", "origin"], capture_output=True, text=True)
            self.assertNotEqual(wrong.returncode, 0)
            self.assertIn("wrong-mode", wrong.stderr)
            valid = subprocess.run(base + ["--station", "origin"], capture_output=True, text=True)
            self.assertEqual(valid.returncode, 0, valid.stderr)
            self.assertTrue(json.loads(valid.stdout)["LadderChecked"])

    def test_mode_dispatch_rejects_both_cross_mode_requests_and_legacy_v1(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "artifact.json"
            helper = Path(__file__).with_name("far_ladder_oracle.py")
            for recorded, requested in (("legacy", "ladder"), ("ladder", "legacy")):
                path.write_text(json.dumps(fixture(recorded)), encoding="utf-8")
                result = subprocess.run(
                    [sys.executable, "-B", str(helper), "validate", str(path),
                     "--renderer", requested, "--station", "origin"],
                    capture_output=True, text=True)
                with self.subTest(recorded=recorded, requested=requested):
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("wrong-mode", result.stderr)
            path.write_text(json.dumps(dict(schema="luminumbra.farlod_horizon.v1",
                                           thresholds=dict(f2_outer_range_m=1536))), encoding="utf-8")
            result = subprocess.run(
                [sys.executable, "-B", str(helper), "validate", str(path),
                 "--renderer", "ladder", "--station", "origin"],
                capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("far horizon refused", result.stderr)

    def test_ladder_qualification_does_not_consume_legacy_counts_or_range_thresholds(self):
        artifact = fixture()
        for row in artifact["stations"]:
            row.pop("legacy")
        self.assertTrue(self.validate(artifact)["LadderChecked"])
        artifact["legacy"] = dict(regions_wanted=-1, regions_resident=-1, regions_missing=999,
                                  f1_outer_range_m=768, f2_outer_range_m=3000)
        artifact["thresholds"] = dict(f2_outer_range_m=1536, resident_budget_bytes=0)
        for row in artifact["stations"]:
            row["legacy"] = artifact["legacy"]
        self.assertTrue(self.validate(artifact)["LadderChecked"])
        artifact["stations"][0]["ladder"]["resident_tiles"].pop()
        with self.assertRaisesRegex(ArtifactError, "missing_expected"):
            self.validate(artifact)

    def test_legacy_compatibility_still_requires_its_station_counters(self):
        artifact = fixture("legacy")
        artifact["stations"][0].pop("legacy")
        with self.assertRaisesRegex(ArtifactError, "station missing fields"):
            self.validate(artifact)

    def test_new_path_checks_every_legacy_aggregate_assertion(self):
        mutations = (
            lambda a: a.update(camera=None),
            lambda a: a["camera"].update(world_x=None),
            lambda a: a["ladder"].update(expected_tiles=[]),
            lambda a: a["ladder"].update(expected_by_tier=[]),
            lambda a: a["ladder"].update(stale_tiles=1),
            lambda a: a["legacy"].update(regions_wanted=1),
            lambda a: a["legacy"].update(regions_missing=1),
            lambda a: a["legacy"].update(region_size_m=None),
        )
        for mutate in mutations:
            a = required_station_fixture("legacy")
            mutate(a)
            with self.subTest(mutation=mutate), self.assertRaises(ArtifactError):
                self.validate(a)

    def test_required_station_orientations_and_elevated_height(self):
        for mode in ("legacy", "ladder"):
            self.validate(required_station_fixture(mode))
        a = required_station_fixture()
        for row in a["stations"]:
            row["camera"].update(a["stations"][0]["camera"])
            row["snapshot"]["camera"] = list(a["stations"][0]["snapshot"]["camera"])
        with self.assertRaisesRegex(ArtifactError, "orientation"):
            self.validate(a)
        for index in range(5):
            for field in ("yaw_degrees", "pitch_degrees"):
                a = required_station_fixture()
                a["stations"][index]["camera"][field] += 1
                with self.subTest(station=index, field=field), self.assertRaisesRegex(ArtifactError, "orientation"):
                    self.validate(a)
        a = required_station_fixture()
        a["stations"][4]["camera"]["world_y"] += 1
        a["stations"][4]["snapshot"]["camera"][1] += 1
        with self.assertRaisesRegex(ArtifactError, "elevated height"):
            self.validate(a)
        a = required_station_fixture()
        a["stations"][3]["camera"]["yaw_degrees"] = -90.02
        self.validate(a)

    def test_new_gate_cli_rejects_corrupt_compatibility_data(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "artifact.json"
            helper = Path(__file__).with_name("far_ladder_oracle.py")
            for fault in ("camera", "expected_tiles", "expected_by_tier", "stale_tiles"):
                a = required_station_fixture("legacy")
                if fault == "camera": a["camera"] = None
                else: a["ladder"][fault] = 1 if fault == "stale_tiles" else []
                path.write_text(json.dumps(a), encoding="utf-8")
                result = subprocess.run([sys.executable, "-B", str(helper), "validate", str(path),
                                         "--renderer", "legacy"], capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, fault)
                self.assertIn("aggregate", result.stderr)

    def test_malformed_truncated_duplicate_and_missing_artifacts(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "artifact.json"
            with self.assertRaises(ArtifactError):
                read_artifact(path)
            valid = json.dumps(fixture())
            for cut in (0, 1, len(valid)//2, len(valid)-1):
                path.write_text(valid[:cut], encoding="utf-8")
                with self.assertRaises(ArtifactError):
                    read_artifact(path)
            for text in ('{"schema":1,"schema":2}', '{"camera":NaN}', '{"a":}'):
                path.write_text(text, encoding="utf-8")
                with self.assertRaises(ArtifactError):
                    read_artifact(path)
            path.write_text(valid, encoding="utf-8")
            self.validate(read_artifact(path))


class SessionValidatorTests(unittest.TestCase):
    @staticmethod
    def session(heterogeneous=True):
        artifact = wet_fixture()
        snapshot = artifact["stations"][0]["snapshot"]
        snapshot.update(authority_kind="session", serving_serial=3, target_serial=3,
                        latest_target_ready=True, source_error=0, capture_error=0,
                        submitted_water_indices=6, committed_generation=5,
                        serving_committed_generation=5, manifest_fingerprint=123)
        for index, tile in enumerate(snapshot["tiles"]):
            accepted = 100 + index if heterogeneous else snapshot["content_identity"]
            tile["desired"]["content_identity"] = tile["built"]["content_identity"] = accepted
            tile.update(accepted_content_identity=accepted, built_field_identity=accepted,
                        numeric_policy=snapshot["numeric_policy"])
            edge = 16 * 2 ** (tile["desired"]["key"][0] - 1)
            tile["built_span"] = [(-320 // edge) * edge, ((128 + edge - 1) // edge) * edge]
        return artifact

    def test_smoke_starts_clock_after_pose_and_excludes_untimed_frames(self):
        core = Path(__file__).resolve().parents[2] / "src/luminumbra_client/core"
        drive = (core / "ScenarioRunnerDrive.cpp").read_text(encoding="utf-8")
        capture = (core / "ScenarioRunnerCapture.cpp").read_text(encoding="utf-8")
        self.assertLess(drive.index("ApplyFarLodHorizonCamera("),
                        drive.index("farlod_horizon_station_started_at ="))
        self.assertLess(capture.index("farlod_horizon_timed_station == farlod_horizon_applied_station"),
                        capture.index("farlod_horizon_station_started_at"))

    def test_native_gate_dispatch_preserves_mode_requirements(self):
        gate = Path(__file__).with_name("validate-engine-frontier.ps1").read_text(encoding="utf-8")
        start = gate.index("function Test-FarLodHorizon {")
        body = gate[start:gate.index("# ---  isolation/layer", start)]
        self.assertNotIn("Ladder qualification is unsupported", body)
        self.assertIn('Assert-FarHorizonV2Artifact -Path', body)
        self.assertIn('-Renderer ($FarWorldRenderer.ToLowerInvariant())', body)
        self.assertIn('if ($wantLadder) {', body)
        self.assertLess(body.index('far_horizon_manifest.py'), body.index('Invoke-Checked'))
        self.assertIn('--preset $preset --out $manifest', body)
        self.assertIn('@("--station-manifest", $manifest)', body)
        self.assertIn(') + $stationArgs)', body)
        self.assertIn('-Manifest $manifest', body)
        self.assertIn('"--hidden-window"', body)
        self.assertIn('"--no-audio"', body)
        facade = Path(__file__).with_name("far-ladder-oracle.ps1").read_text(encoding="utf-8")
        self.assertIn('@("--manifest", $Manifest)', facade)
        self.assertIn('$station.snapshot.authority_kind -cne "session"', body)
        self.assertIn('Assert-FarHorizonLegacyCompatibility -SelectedEvidence $oracleResult', body)
        for check in ('Assert-FarLodHorizonStationCoverage', 'oracle.legacy.$counter',
                      'regions_missing -gt 0', 'resident_budget_bytes', 'far_region_draws -le 0',
                      'last-known-runtime.json', 'gbuffer_delta_ms', 'bands_resolved -le 0',
                      'boundary_band.band_sky_ratio', 'horizon.below_horizon_sky_ratio',
                      'submitted_water_indices', 'maxBandWaterRatio',
                      'Assert-FarHorizonVisualStations', 'Ladder qualification requires GPU timer samples',
                      'maxFarAttributable', 'elevatedSandFlat', 'Assert-CapturePinned'):
            # PowerShell variable names are case-insensitive.
            self.assertIn(check.lower(), body.lower())
        for preset in ('default', 'mountains', 'archipelago', 'cave_dense'):
            self.assertIn('"' + preset + '"', body)
        artifact = self.session()
        validate_artifact(artifact)
        for mutate in (lambda a: a.update(mode="legacy"),
                       lambda a: a["stations"][0].update(settle_seconds=91),
                       lambda a: a["stations"][0]["snapshot"].update(effective_mode="legacy"),
                       lambda a: a["stations"][0]["snapshot"].update(submitted_water_indices=0),
                       lambda a: a["stations"][0]["ladder"].update(resident_tiles=[])):
            invalid = copy.deepcopy(artifact)
            mutate(invalid)
            with self.assertRaises(ArtifactError):
                validate_artifact(invalid)

    def test_session_accepts_heterogeneous_fingerprints_and_generation_zero(self):
        for generation in (0, 5):
            artifact = self.session()
            snapshot = artifact["stations"][0]["snapshot"]
            snapshot.update(content_identity=0, bake_generation=generation,
                            committed_generation=generation, serving_committed_generation=generation)
            for tile in snapshot["tiles"]:
                tile["desired"]["bake_generation"] = tile["built"]["bake_generation"] = generation
            validate_artifact(artifact)
        artifact = self.session()
        artifact["stations"][0]["snapshot"]["authority_kind"] = "fixture"
        with self.assertRaisesRegex(ArtifactError, "stale binding"):
            validate_artifact(artifact)

    def test_session_refuses_old_serving_pending_target_and_unknown_metadata(self):
        mutations = (
            lambda s: s.update(serving_serial=2),
            lambda s: s.update(manifest_fingerprint=0),
            lambda s: s.update(manifest_fingerprint=2**64),
            lambda s: s.update(target_serial=2**64, serving_serial=2**64),
            lambda s: s.pop("manifest_fingerprint"),
            lambda s: s.update(serving_committed_generation=4),
            lambda s: s.update(committed_generation=6),
            lambda s: s.update(target_serial=0),
            lambda s: s.update(latest_target_ready=False),
            lambda s: s.update(source_error=8),
            lambda s: s.update(capture_error=10),
            lambda s: s.update(authority_kind="unknown"),
            lambda s: s.pop("target_serial"),
            lambda s: s.update(latest_target_ready=1),
        )
        for mutate in mutations:
            # Equal fingerprints ensure the old global-identity validator accepts
            # these stale publications; only explicit session metadata refuses.
            artifact = self.session(False)
            mutate(artifact["stations"][0]["snapshot"])
            with self.subTest(mutation=mutate), self.assertRaises(ArtifactError):
                validate_artifact(artifact)

    def test_session_validates_every_accepted_tile_policy_span_and_submission(self):
        mutations = (
            lambda s, t: t.update(accepted_content_identity=999),
            lambda s, t: t.pop("accepted_content_identity"),
            lambda s, t: t.update(built_field_identity=999),
            lambda s, t: t.update(numeric_policy=1-s["numeric_policy"]),
            lambda s, t: t["desired"].update(world_epoch=8),
            lambda s, t: t["desired"].update(bake_generation=6),
            lambda s, t: t["desired"].update(cave_policy=1),
            lambda s, t: t.update(built_span=[-1, 1]),
            lambda s, t: t.update(built_span=[-321, 128]),
            lambda s, t: t.update(built_span=[-2**24, 128]),
            lambda s, t: t.update(built_span=[-320.0, 128]),
            lambda s, t: t.update(water_complete=False),
            lambda s, t: s["tiers"][0].update(submitted_water_indices=0),
            lambda s, t: s.update(submission_occurred=False),
            lambda s, t: s.update(submitted_water_indices=0),
            lambda s, t: s["tiles"].pop(),
            lambda s, t: s["tiles"].append(copy.deepcopy(t)),
        )
        for mutate in mutations:
            artifact = self.session(False)
            snapshot = artifact["stations"][0]["snapshot"]
            mutate(snapshot, snapshot["tiles"][0])
            with self.subTest(mutation=mutate), self.assertRaises(ArtifactError):
                validate_artifact(artifact)

    def test_session_stations_allow_refresh_but_reject_publication_regression(self):
        for serial, generation, accepted in ((4, 6, True), (2, 5, False), (4, 4, False), (3, 6, False)):
            artifact = self.session()
            second = copy.deepcopy(artifact["stations"][0])
            second["name"] = "refresh"
            snapshot = second["snapshot"]
            snapshot.update(frame_id=10, target_serial=serial, serving_serial=serial,
                            bake_generation=generation, committed_generation=generation,
                            serving_committed_generation=generation)
            for tile in snapshot["tiles"]:
                tile["desired"]["bake_generation"] = tile["built"]["bake_generation"] = generation
            artifact["stations"].append(second)
            artifact["expected_stations"] = 2
            if accepted:
                validate_artifact(artifact)
            else:
                with self.assertRaisesRegex(ArtifactError, "publication"):
                    validate_artifact(artifact)

    def test_session_repeated_serial_requires_identical_tile_content(self):
        for change in ("fingerprint", "span_generation", "requested_span", "absent_requested_span",
                       "added_requested_span", "built_span"):
            for serial in (3, 4):
                with self.subTest(change=change, serial=serial):
                    artifact = self.session()
                    original = artifact["stations"][0]
                    if change == "added_requested_span":
                        original["snapshot"]["tiles"][-1]["requested_span"] = None
                    second = copy.deepcopy(original)
                    second["name"] = "repeat"
                    second["snapshot"]["frame_id"] += 1
                    third = copy.deepcopy(second)
                    third["name"] = "refresh"
                    snapshot = third["snapshot"]
                    snapshot.update(frame_id=11, target_serial=serial, serving_serial=serial)
                    tile = snapshot["tiles"][-1]
                    if change == "fingerprint":
                        tile["accepted_content_identity"] += 1
                        tile["built_field_identity"] = tile["accepted_content_identity"]
                        for field in ("desired", "built"):
                            tile[field]["content_identity"] = tile["accepted_content_identity"]
                    elif change == "span_generation":
                        for field in ("desired", "built"):
                            tile[field]["span_generation"] += 1
                    elif change == "requested_span":
                        tile["requested_span"][0] += 16
                    elif change == "absent_requested_span":
                        tile["requested_span"] = None
                    elif change == "added_requested_span":
                        tile["requested_span"] = [-256, 80]
                    else:
                        tile["built_span"][0] -= 256
                    artifact["stations"].extend((second, third))
                    artifact["expected_stations"] = 3
                    if serial == 3:
                        with self.assertRaisesRegex(ArtifactError, "changed session publication tile identity/span"):
                            validate_artifact(artifact)
                    else:
                        self.assertTrue(validate_artifact(artifact)["LadderChecked"])

    def test_session_repeated_serial_accepts_identical_content_in_any_tile_order(self):
        artifact = self.session()
        original = artifact["stations"][0]
        original["snapshot"]["tiles"][-1]["requested_span"] = None
        for index in range(1, 4):
            row = copy.deepcopy(original)
            row["name"] = f"repeat_{index}"
            row["snapshot"]["frame_id"] += index
            if index % 2:
                row["snapshot"]["tiles"].reverse()
            artifact["stations"].append(row)
        artifact["expected_stations"] = len(artifact["stations"])
        self.assertTrue(validate_artifact(artifact)["LadderChecked"])

    def test_session_repeated_serial_still_validates_each_snapshot(self):
        mutations = (
            lambda row: row["snapshot"]["tiles"][0]["desired"].update(span_generation=3),
            lambda row: row["snapshot"]["tiles"][0]["built"].update(span_generation=3),
            lambda row: row["snapshot"]["tiles"][0].pop("accepted_content_identity"),
            lambda row: row["snapshot"]["tiles"][0].pop("requested_span"),
            lambda row: row["snapshot"]["tiles"][0].update(requested_span=[80, -256]),
            lambda row: row["snapshot"].update(tiles=[]),
            lambda row: row["snapshot"].update(authority_kind="unknown"),
            lambda row: row["snapshot"].update(manifest_fingerprint=124),
            lambda row: row.update(settle_seconds=91),
        )
        for mutate in mutations:
            artifact = self.session()
            second = copy.deepcopy(artifact["stations"][0])
            second["name"] = "repeat"
            second["snapshot"]["frame_id"] += 1
            mutate(second)
            artifact["stations"].append(second)
            artifact["expected_stations"] = 2
            with self.subTest(mutation=mutate), self.assertRaises(ArtifactError):
                validate_artifact(artifact)

    def test_session_repeated_serial_cli_refuses_changed_fingerprint(self):
        artifact = self.session()
        second = copy.deepcopy(artifact["stations"][0])
        second["name"] = "repeat"
        second["snapshot"]["frame_id"] += 1
        tile = second["snapshot"]["tiles"][0]
        tile.update(accepted_content_identity=999, built_field_identity=999)
        tile["desired"]["content_identity"] = tile["built"]["content_identity"] = 999
        artifact["stations"].append(second)
        artifact["expected_stations"] = 2
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "artifact.json"
            path.write_text(json.dumps(artifact), encoding="utf-8")
            helper = Path(__file__).with_name("far_ladder_oracle.py")
            result = subprocess.run(
                [sys.executable, "-I", "-B", str(helper), "validate", str(path),
                 "--station", "origin", "--station", "repeat"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("far horizon refused: changed session publication tile identity/span", result.stderr)


if __name__ == "__main__":
    unittest.main()
