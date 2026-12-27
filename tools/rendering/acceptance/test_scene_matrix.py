#!/usr/bin/env python3
"""Unit tests for scene_matrix.py: schema, generator output, and engine-facing names.

Flags, scene-config keys and isolation tokens are cross-checked against the C++
sources by parsing quoted literals, so a flag the client does not read fails here.
Run from anywhere: python3 -I -m unittest discover -s tools/rendering/acceptance -p 'test_*.py'
"""

import contextlib
import copy
import hashlib
import io
import json
import re
import shlex
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[2]
SRC = REPO_ROOT / "src" / "luminumbra_client"
MATRIX_PATH = HERE / "scene_matrix.json"
VALIDATOR_PATH = REPO_ROOT / "tools" / "perf" / "validate_render_capture.py"

sys.dont_write_bytecode = True  # never leave bytecode in the source tree
sys.path.insert(0, str(HERE))
import scene_matrix as sm  # noqa: E402
import visual_defect_pairs  # noqa: E402

# Independent identity oracle: changing a checked-in fixture must be intentional.
CANONICAL_CAMERAS = {
    "elevated": {"pos": [8, 56, 8], "yaw": 35, "pitch": -6, "fov": 110},
    "ground": {"pos": [8, 19.1, 8], "yaw": 35, "pitch": -6, "fov": 110},
    "high": {"pos": [8, 112, 8], "yaw": 35, "pitch": -6, "fov": 110},
    "cave_air": {"pos": [8.469266, -46.070644, 11.695518], "yaw": 0, "pitch": 0, "fov": 110},
}
BASE_WEATHER = {"type": "none", "intensity": 0.0}
WEATHER_VARIANTS = {
    "clear": BASE_WEATHER,
    **{kind: {"type": kind, "intensity": 1.0} for kind in ("rain", "snow", "storm")},
}
ISOLATION_VARIANTS = {
    "no-aerial": [t for t in sm.FULL_LAYERS if t != "aerial"],
    "no-particles": [t for t in sm.FULL_LAYERS if t != "particles"],
    "no-water": [t for t in sm.FULL_LAYERS if t != "water"],
    "terrain-only": ["terrain"],
}
EXPECTED_NAMES = {
    sid + suffix for sid in CANONICAL_CAMERAS
    for suffix in ("", *("." + vid for vid in WEATHER_VARIANTS),
                   *("." + vid for vid in ISOLATION_VARIANTS if sid == "elevated"))
}
EXPECTED_TRANSITIONS = [
    {"id": "surface-camera", "kind": "camera",
     "endpoints": ["ground", "elevated", "high", "elevated", "ground"]},
    {"id": "cave-camera", "kind": "camera", "endpoints": ["ground", "cave_air", "ground"]},
    {"id": "near-far-lod", "kind": "lod", "endpoints": ["elevated", "high", "elevated"]},
    *[{"id": sid + "-weather", "kind": "weather",
       "endpoints": [sid, sid + ".rain", sid + ".snow", sid + ".storm", sid + ".clear"]}
      for sid in CANONICAL_CAMERAS],
]

QUOTED_FLAG = re.compile(r'"(--[a-z0-9-]+)"')


def _client_flag_literals():
    sources = [SRC / "main_client.cpp"]
    sources += sorted((SRC).glob("**/RuntimeScenarioConfig.cpp"))
    found = set()
    for path in sources:
        found.update(QUOTED_FLAG.findall(path.read_text(encoding="utf-8")))
    return found


def _scene_config_literals():
    """Quoted literals inside the --scene-config parse block of main_client.cpp."""
    text = (SRC / "main_client.cpp").read_text(encoding="utf-8")
    start = text.index('GetCommandLineOption(argc, argv, "--scene-config", "")')
    end = text.index("// framescan", start)
    return set(re.findall(r'"([a-z_]+)"', text[start:end]))


def _isolation_literals():
    text = (SRC / "core" / "IsolationConfig.h").read_text(encoding="utf-8")
    return set(re.findall(r'name == "([a-z_]+)"', text))


def _validator_flags():
    text = VALIDATOR_PATH.read_text(encoding="utf-8")
    return set(re.findall(r"add_argument\(['\"](--[a-z0-9-]+)['\"]", text))


def _json_keys(value):
    if isinstance(value, dict):
        for key, child in value.items():
            yield key
            yield from _json_keys(child)
    elif isinstance(value, list):
        for child in value:
            yield from _json_keys(child)


def _load_matrix():
    return json.loads(MATRIX_PATH.read_text(encoding="utf-8"))


def _run(argv):
    stderr = io.StringIO()
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
        code = sm.main(argv)
    return code, stderr.getvalue()


class MatrixSchemaTests(unittest.TestCase):
    def test_world_content_route_pins(self):
        path = HERE / "world_content_routes.v1.json"
        pins = json.loads(path.read_text(encoding="utf-8"))
        canonical = json.dumps(pins, sort_keys=True, separators=(",", ":")).encode()
        self.assertEqual(hashlib.sha256(canonical).hexdigest(),
                         "3ce62c68e08ed50f7ec606b58b1209087b46a29f618cdc8c4796333b7378caf2",
                         "review the world content routes before changing the pin")
        machine = pins["machine"].copy()
        source = REPO_ROOT / machine.pop("source")
        profile = json.loads(source.read_text(encoding="utf-8"))["profile"]
        self.assertEqual(machine, {key: profile[key] for key in machine})
        recipe = pins["recipe"]
        self.assertEqual(REPO_ROOT / recipe["matrix"], MATRIX_PATH)
        self.assertEqual(recipe["seed"], sm.IMPLIED_SEED)
        self.assertEqual({a for a in recipe["arguments"] if a.startswith("--")}
                         - _client_flag_literals(), set())
        for row in _load_matrix()["scenes"]:
            self.assertEqual(pins["poses"][row["id"]], row["scene"]["camera"])
        self.assertEqual(set(pins["routes"]), {"forest", "coast", "falls", "cave"})
        for route in pins["routes"].values():
            preset = REPO_ROOT / "worlds/atlas/presets" / (route["preset"] + ".json")
            self.assertTrue(preset.is_file(), preset)
            for endpoint in route["endpoints"]:
                self.assertIn(endpoint["pose"], pins["poses"])
                weather = endpoint["weather"]
                self.assertEqual(pins["weather"][weather], WEATHER_VARIANTS[weather])

    def test_checked_in_matrix_is_valid(self):
        sm.validate_matrix(_load_matrix())

    def test_scene_ids_and_world(self):
        data = _load_matrix()
        self.assertEqual(data["schema"], "luminumbra.scene_matrix.v1")
        self.assertEqual(data["world"], {"preset": "default", "world_seed_implied": 424242})
        self.assertEqual(
            [scene["id"] for scene in data["scenes"]],
            ["elevated", "ground", "high", "cave_air"],
        )

    def test_elevated_pose_is_the_g04_pose(self):
        elevated = _load_matrix()["scenes"][0]
        self.assertEqual(elevated["pose_source"], "explicit")
        camera = elevated["scene"]["camera"]
        self.assertEqual(camera, {"pos": [8, 56, 8], "yaw": 35, "pitch": -6, "fov": 110})
        self.assertEqual(elevated["scene"]["time_of_day"], 0.04)

    def test_all_required_scenes_resolve_completely(self):
        data = _load_matrix()
        sm.validate_matrix(data)
        entries, unresolved = sm.plan_entries(data)
        self.assertEqual(unresolved, [])
        self.assertEqual({entry["name"] for entry in entries}, EXPECTED_NAMES)
        for scene in data["scenes"]:
            self.assertEqual(scene["pose_source"], "explicit", scene["id"])
            self.assertEqual(scene["scene"]["camera"], CANONICAL_CAMERAS[scene["id"]])
            self.assertEqual(scene["scene"]["time_of_day"], 0.04)
            self.assertEqual(scene["scene"]["weather"], BASE_WEATHER)
        self.assertEqual(data["transitions"], EXPECTED_TRANSITIONS)

    def test_qualification_workloads_use_the_same_authored_poses(self):
        path = REPO_ROOT / "tools/perf/qualification/matrix.json"
        data = json.loads(path.read_text(encoding="utf-8"))
        workloads = {w["id"]: w for w in data["workloads"]}
        self.assertEqual(data["time_of_day"], 0.04)
        for sid, wid in (("ground", "ground-settled"), ("high", "high-altitude-settled"),
                         ("cave_air", "cave-air-settled")):
            camera = CANONICAL_CAMERAS[sid]
            self.assertEqual(workloads[wid]["pose"],
                             dict(zip(("x", "y", "z"), camera["pos"]),
                                  yaw=camera["yaw"], pitch=camera["pitch"]))

    def test_variants_use_only_accepted_layer_tokens(self):
        accepted = _isolation_literals()
        for scene in _load_matrix()["scenes"]:
            for variant in scene["variants"]:
                for token in variant.get("layers", []) + variant.get("exclude_layers", []):
                    self.assertIn(token, sm.FULL_LAYERS)
                    self.assertIn(token, accepted)

    def test_full_layers_are_isolation_tokens(self):
        self.assertTrue(set(sm.FULL_LAYERS) <= _isolation_literals())

    def test_no_world_seed_flag_anywhere(self):
        self.assertNotIn("--world-seed", MATRIX_PATH.read_text(encoding="utf-8"))

    def test_rejects_unknown_layer_token(self):
        data = _load_matrix()
        data["scenes"][0]["variants"][0]["layers"] = ["terrain", "bogus"]
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(data)

    def test_rejects_wrong_schema_and_duplicate_scene(self):
        data = _load_matrix()
        bad = copy.deepcopy(data)
        bad["schema"] = "luminumbra.scene_matrix.v0"
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(bad)
        dup = copy.deepcopy(data)
        dup["scenes"].append(copy.deepcopy(dup["scenes"][0]))
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(dup)

    def test_rejects_non_finite_and_out_of_range_values(self):
        data = _load_matrix()
        data["scenes"][0]["scene"]["camera"]["pos"][1] = float("nan")
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(data)
        data = _load_matrix()
        data["scenes"][0]["scene"]["camera"]["pitch"] = 120
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(data)
        data = _load_matrix()
        data["scenes"][0]["scene"]["time_of_day"] = 1.0
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(data)

    def test_rejects_recorded_scene_with_pose_and_explicit_without_pose(self):
        data = _load_matrix()
        data["scenes"][1]["pose_source"] = "recorded-evidence"
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(data)
        data = _load_matrix()
        data["scenes"][0]["scene"]["camera"]["pos"] = None
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(data)

    def test_rejects_unknown_weather_type(self):
        data = _load_matrix()
        data["scenes"][0]["variants"][1]["weather"]["type"] = "hail"
        with self.assertRaises(sm.MatrixError):
            sm.validate_matrix(data)

    def test_weather_identity_must_be_complete_in_bases_and_variants(self):
        for value in ({}, {"type": "rain"}, {"intensity": 1.0},
                      {"type": "rain", "intensity": 1.0, "unknown": 1}, [], None):
            for variant in (False, True):
                with self.subTest(value=value, variant=variant):
                    data = _load_matrix()
                    target = (data["scenes"][0]["variants"][0] if variant
                              else data["scenes"][0]["scene"])
                    target["weather"] = value
                    with self.assertRaisesRegex(sm.MatrixError, "scene elevated.*weather"):
                        sm.validate_matrix(data)
        data = _load_matrix()
        del data["scenes"][0]["scene"]["weather"]
        with self.assertRaisesRegex(sm.MatrixError, "scene elevated.*weather"):
            sm.validate_matrix(data)


class FormatTests(unittest.TestCase):
    def test_numbers_round_trip_exactly(self):
        self.assertEqual(float(sm._fmt(56.123456)), 56.123456)
        self.assertEqual(float(sm._fmt(0.9999999)), 0.9999999)
        self.assertEqual(sm._fmt(8), "8")


class VariantSemanticsTests(unittest.TestCase):
    def test_variant_layers_replace_base_layers(self):
        scene = {"id": "x", "pose_source": "explicit", "scene": {}, "base_layers": ["terrain", "water"]}
        self.assertEqual(sm._variant_layers(scene["base_layers"], {"id": "v", "layers": ["terrain"]}), ["terrain"])

    def test_variant_without_layers_inherits_base(self):
        self.assertEqual(
            sm._variant_layers(["terrain", "water"], {"id": "v", "weather": {"type": "none"}}),
            ["terrain", "water"],
        )

    def test_exclude_expands_from_full_list(self):
        layers = sm._variant_layers(["terrain"], {"id": "v", "exclude_layers": ["aerial"]})
        self.assertEqual(layers, [t for t in sm.FULL_LAYERS if t != "aerial"])


class GeneratorTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.out = Path(self._tmp.name) / "out"

    def _emit_real(self):
        code, err = _run(["--matrix", str(MATRIX_PATH), "--out", str(self.out)])
        self.assertEqual(code, 0, err)
        return sorted(p.name for p in self.out.glob("*.scene.json"))

    def test_all_required_recipes_emit_exact_requested_identities(self):
        self.assertEqual(self._emit_real(), sorted(name + ".scene.json" for name in EXPECTED_NAMES))
        manifest = json.loads((self.out / "recipes.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], "luminumbra.scene_recipes.v1")
        self.assertEqual(manifest["transitions"], EXPECTED_TRANSITIONS)
        self.assertEqual(len(manifest["recipes"]), len(EXPECTED_NAMES))
        self.assertEqual({r["name"] for r in manifest["recipes"]}, EXPECTED_NAMES)
        lines = [shlex.split(line) for line in (self.out / "commands.txt").read_text(
            encoding="utf-8").splitlines() if line and not line.startswith("#")]
        for recipe in manifest["recipes"]:
            sid, _, vid = recipe["name"].partition(".")
            camera = CANONICAL_CAMERAS[sid]
            weather = WEATHER_VARIANTS.get(vid, BASE_WEATHER)
            path = self.out / (recipe["name"] + ".scene.json")
            self.assertEqual(recipe, {
                "name": recipe["name"], "scene": sid, "variant": vid or "base",
                "preset": "default", "seed": 424242, "camera": camera,
                "time_of_day": 0.04, "weather": weather,
                "layers": ISOLATION_VARIANTS.get(vid), "scene_config": path.as_posix(),
            })
            config = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(config, {
                "camera": camera, "time_of_day": 0.04, "weather": weather,
                "screenshot": str(self.out / (recipe["name"] + ".ppm")),
            })
            clients = [argv for argv in lines if "--scene-config" in argv
                       and argv[argv.index("--scene-config") + 1] == path.as_posix()]
            self.assertEqual(len(clients), 2)
            for argv in clients:
                self.assertEqual(argv[argv.index("--world-preset") + 1], "default")
                if recipe["layers"] is None:
                    self.assertNotIn("--isolation-layers", argv)
                else:
                    self.assertEqual(argv[argv.index("--isolation-layers") + 1],
                                     ",".join(recipe["layers"]))
            report = self.out / (recipe["name"] + ".render_benchmark.json")
            validators = [argv for argv in lines if len(argv) > 2
                          and argv[1] == sm.VALIDATOR and argv[2] == report.as_posix()]
            self.assertEqual(len(validators), 1)
            argv = validators[0]
            pos_index = argv.index("--position")
            self.assertEqual([float(v) for v in argv[pos_index + 1:pos_index + 4]], camera["pos"])
            for flag, expected in (("--yaw", camera["yaw"]), ("--pitch", camera["pitch"]),
                                   ("--fov", 110), ("--tod", 0.04)):
                self.assertEqual(float(argv[argv.index(flag) + 1]), expected)
        self.assertTrue((self.out / "commands.txt").is_file())

    def test_elevated_config_contents(self):
        self._emit_real()
        config = json.loads((self.out / "elevated.scene.json").read_text(encoding="utf-8"))
        self.assertEqual(
            config["camera"], {"pos": [8, 56, 8], "yaw": 35, "pitch": -6, "fov": 110}
        )
        self.assertEqual(config["time_of_day"], 0.04)
        self.assertEqual(config["weather"], BASE_WEATHER)
        self.assertTrue(Path(config["screenshot"]).is_absolute())
        self.assertEqual(Path(config["screenshot"]).name, "elevated.ppm")

    def test_storm_variant_and_layer_variants(self):
        self._emit_real()
        storm = json.loads((self.out / "elevated.storm.scene.json").read_text(encoding="utf-8"))
        self.assertEqual(storm["weather"], {"type": "storm", "intensity": 1.0})
        terrain = json.loads((self.out / "elevated.terrain-only.scene.json").read_text(encoding="utf-8"))
        self.assertEqual(terrain["weather"], BASE_WEATHER)
        commands = (self.out / "commands.txt").read_text(encoding="utf-8")
        self.assertIn("--isolation-layers terrain", commands)
        no_aerial = ",".join(t for t in sm.FULL_LAYERS if t != "aerial")
        self.assertIn(f"--isolation-layers {no_aerial}", commands)

    def test_unique_screenshot_paths(self):
        self._emit_real()
        shots = [
            json.loads(p.read_text(encoding="utf-8"))["screenshot"]
            for p in self.out.glob("*.scene.json")
        ]
        self.assertGreater(len(shots), 1)
        self.assertEqual(len(shots), len(set(shots)))

    def test_every_block_is_marked_needs_native_run(self):
        self._emit_real()
        lines = (self.out / "commands.txt").read_text(encoding="utf-8").splitlines()
        marks = [line for line in lines if "NEEDS-NATIVE-RUN" in line]
        self.assertEqual(len(marks), 2 * len(EXPECTED_NAMES))
        for line in marks:
            self.assertTrue(line.startswith("#"), line)

    def test_each_scene_emits_benchmark_and_screenshot_forms(self):
        self._emit_real()
        commands = [
            line
            for line in (self.out / "commands.txt").read_text(encoding="utf-8").splitlines()
            if line and not line.startswith("#")
        ]
        self.assertEqual(len(commands), 3 * len(EXPECTED_NAMES))
        benchmark = [c for c in commands if "--render-benchmark" in c]
        self.assertEqual(len(benchmark), len(EXPECTED_NAMES))
        validators = [c for c in commands
                      if shlex.split(c)[:2] == [Path(sys.executable).as_posix(), sm.VALIDATOR]]
        self.assertEqual(len(validators), len(EXPECTED_NAMES))
        for line in validators:
            self.assertIn("--require-settled", line)

    def test_no_world_seed_flag_emitted(self):
        self._emit_real()
        self.assertNotIn("--world-seed", (self.out / "commands.txt").read_text(encoding="utf-8"))

    def test_each_unresolved_required_pose_names_scene_before_writing(self):
        for sid in CANONICAL_CAMERAS:
            with self.subTest(scene=sid):
                data = _load_matrix()
                scene = next(s for s in data["scenes"] if s["id"] == sid)
                scene["pose_source"] = "recorded-evidence"
                scene["scene"]["camera"].update(pos=None, yaw=None, pitch=None)
                scene["scene"]["time_of_day"] = None
                data["scenes"] = [scene]
                data["transitions"] = []
                matrix = Path(self._tmp.name) / "unresolved.json"
                matrix.write_text(json.dumps(data), encoding="utf-8")
                code, err = _run(["--matrix", str(matrix), "--out", str(self.out)])
                self.assertEqual(code, sm.EXIT_UNRESOLVED, err)
                self.assertIn(sid, err)
                self.assertFalse(self.out.exists())
                # Explicitly requested partial output is empty, never a substituted pose.
                code, err = _run(["--matrix", str(matrix), "--out", str(self.out),
                                  "--allow-unresolved"])
                self.assertEqual(code, 0, err)
                self.assertEqual(list(self.out.glob("*.scene.json")), [])
                self.assertEqual(json.loads((self.out / "recipes.json").read_text(
                    encoding="utf-8"))["recipes"], [])
                for path in self.out.iterdir():
                    path.unlink()
                self.out.rmdir()

    def test_each_null_required_identity_names_scene_before_writing(self):
        fields = (("camera", "pos"), ("camera", "yaw"), ("camera", "pitch"),
                  ("camera", "fov"), ("time_of_day",), ("weather",),
                  ("weather", "type"), ("weather", "intensity"),
                  *(("camera", "pos", axis) for axis in range(3)))
        for sid in CANONICAL_CAMERAS:
            for field in fields:
                with self.subTest(scene=sid, field=field):
                    data = _load_matrix()
                    node = next(s for s in data["scenes"] if s["id"] == sid)["scene"]
                    for key in field[:-1]:
                        node = node[key]
                    node[field[-1]] = None
                    matrix = Path(self._tmp.name) / "null-identity.json"
                    matrix.write_text(json.dumps(data), encoding="utf-8")
                    code, err = _run(["--matrix", str(matrix), "--out", str(self.out)])
                    self.assertEqual(code, sm.EXIT_INVALID, err)
                    self.assertIn(f"scene {sid}", err)
                    self.assertFalse(self.out.exists())

    def test_bad_transitions_are_refused_before_writing(self):
        invalid = [None, {}, {"id": None, "kind": "camera", "endpoints": ["ground", "high"]},
                   {"id": "bad", "kind": "unknown", "endpoints": ["ground", "high"]},
                   {"id": "bad", "kind": "camera", "endpoints": None},
                   {"id": "bad", "kind": "camera", "endpoints": []},
                   {"id": "bad", "kind": "camera", "endpoints": ["ground"]},
                   {"id": "bad", "kind": "camera", "endpoints": ["ground", "missing"]},
                   {"id": "bad", "kind": "camera", "endpoints": ["ground", None]}]
        for transition in invalid:
            with self.subTest(transition=transition):
                data = _load_matrix()
                data["transitions"] = [transition]
                matrix = Path(self._tmp.name) / "bad-transition.json"
                matrix.write_text(json.dumps(data), encoding="utf-8")
                code, err = _run(["--matrix", str(matrix), "--out", str(self.out)])
                self.assertEqual(code, sm.EXIT_INVALID, err)
                self.assertIn("transition", err)
                self.assertFalse(self.out.exists())
        data = _load_matrix()
        for transitions in (None, [data["transitions"][0]] * 2):
            data["transitions"] = transitions
            with self.assertRaises(sm.MatrixError):
                sm.validate_matrix(data)

    def test_referenced_unresolved_scenes_refuse_or_emit_complete_remaining_transitions(self):
        for skipped in (("ground",), ("high",), ("cave_air",), ("elevated",),
                        tuple(CANONICAL_CAMERAS)):
            with self.subTest(skipped=skipped):
                data = _load_matrix()
                for scene in data["scenes"]:
                    if scene["id"] in skipped:
                        scene["pose_source"] = "recorded-evidence"
                        scene["scene"]["camera"].update(pos=None, yaw=None, pitch=None)
                        scene["scene"]["time_of_day"] = None
                matrix = Path(self._tmp.name) / "unresolved-transitions.json"
                matrix.write_text(json.dumps(data), encoding="utf-8")
                out = self.out / "-".join(skipped)
                code, err = _run(["--matrix", str(matrix), "--out", str(out)])
                self.assertEqual(code, 2, err)
                self.assertIn("unresolved scenes", err)
                self.assertFalse(out.exists())
                code, err = _run(["--matrix", str(matrix), "--out", str(out),
                                  "--allow-unresolved"])
                self.assertEqual(code, 0, err)
                manifest = json.loads((out / "recipes.json").read_text(encoding="utf-8"))
                expected = {name for name in EXPECTED_NAMES
                            if name.partition(".")[0] not in skipped}
                self.assertEqual({r["name"] for r in manifest["recipes"]}, expected)
                self.assertEqual({p.name for p in out.glob("*.scene.json")},
                                 {name + ".scene.json" for name in expected})
                self.assertEqual(manifest["transitions"], [t for t in EXPECTED_TRANSITIONS
                                 if all(n in expected for n in t["endpoints"])])
                before = {p.name: p.read_bytes() for p in out.iterdir()}
                code, err = _run(["--matrix", str(matrix), "--out", str(out)])
                self.assertEqual(code, 2, err)
                self.assertIn("unresolved scenes", err)
                self.assertEqual({p.name: p.read_bytes() for p in out.iterdir()}, before)
                # Skipping a scene never excuses an undeclared variant endpoint.
                data["transitions"][0]["endpoints"].append(skipped[0] + ".missing")
                matrix.write_text(json.dumps(data), encoding="utf-8")
                code, err = _run(["--matrix", str(matrix), "--out", str(out),
                                  "--allow-unresolved"])
                self.assertEqual(code, 2, err)
                self.assertIn("unknown endpoint", err)
                self.assertEqual({p.name: p.read_bytes() for p in out.iterdir()}, before)

    def test_refusals_preserve_existing_output(self):
        self.out.mkdir()
        sentinel = self.out / "recipes.json"
        sentinel.write_bytes(b"prior evidence\n")
        bad = _load_matrix()
        bad["scenes"][1]["scene"]["camera"]["yaw"] = None
        partial = Path(self._tmp.name) / "partial.json"
        partial.write_text("{", encoding="utf-8")
        invalid = Path(self._tmp.name) / "invalid.json"
        invalid.write_text(json.dumps(bad), encoding="utf-8")
        missing = Path(self._tmp.name) / "missing.json"
        for path in (missing, partial, invalid):
            with self.subTest(path=path.name):
                code, err = _run(["--matrix", str(path), "--out", str(self.out)])
                self.assertEqual(code, sm.EXIT_INVALID, err)
                self.assertEqual(list(self.out.iterdir()), [sentinel])
                self.assertEqual(sentinel.read_bytes(), b"prior evidence\n")

    def test_legacy_matrix_without_transitions_emits_no_transition_claim(self):
        data = _load_matrix()
        del data["transitions"]
        matrix = Path(self._tmp.name) / "legacy.json"
        matrix.write_text(json.dumps(data), encoding="utf-8")
        code, err = _run(["--matrix", str(matrix), "--out", str(self.out)])
        self.assertEqual(code, 0, err)
        manifest = json.loads((self.out / "recipes.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["transitions"], [])
        self.assertEqual({r["name"] for r in manifest["recipes"]}, EXPECTED_NAMES)

    def test_unknown_layer_token_is_rejected_by_generator(self):
        data = _load_matrix()
        data["scenes"][0]["variants"][0]["layers"] = ["terrain", "nope"]
        matrix = Path(self._tmp.name) / "bad.json"
        matrix.write_text(json.dumps(data), encoding="utf-8")
        code, err = _run(["--matrix", str(matrix), "--out", str(self.out)])
        self.assertEqual(code, 2)
        self.assertIn("nope", err)
        self.assertFalse((self.out / "commands.txt").exists())

    def test_build_dir_is_substituted(self):
        build_dir = self.out.parent / "lum build"
        code, _ = _run(
            [
                "--matrix",
                str(MATRIX_PATH),
                "--out",
                str(self.out),
                "--allow-unresolved",
                "--build-dir",
                str(build_dir),
            ]
        )
        self.assertEqual(code, 0)
        text = (self.out / "commands.txt").read_text(encoding="utf-8")
        commands = [shlex.split(line) for line in text.splitlines()
                    if line and not line.startswith("#")]
        clients = [argv for argv in commands if "--scene-config" in argv]
        self.assertEqual(len(clients), 2 * len(EXPECTED_NAMES))
        for argv in clients:
            self.assertEqual(argv[0], (build_dir / "bin" / sm.CLIENT_BINARY).as_posix())
            self.assertTrue(Path(argv[argv.index("--scene-config") + 1]).is_absolute())


class EngineContractTests(unittest.TestCase):
    """Every emitted token must be read by the engine or validator sources."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.out = Path(self._tmp.name) / "out"
        code, err = _run(["--matrix", str(MATRIX_PATH), "--out", str(self.out)])
        self.assertEqual(code, 0, err)

    def _command_lines(self):
        return [
            shlex.split(line)
            for line in (self.out / "commands.txt").read_text(encoding="utf-8").splitlines()
            if line and not line.startswith("#")
        ]

    def test_emitted_client_and_validator_flags_are_literals(self):
        client = _client_flag_literals()
        validator = _validator_flags()
        self.assertIn("--scene-config", client)
        self.assertIn("--render-benchmark", client)
        self.assertIn("--require-settled", validator)
        seen = set()
        for argv in self._command_lines():
            if argv[0].endswith(sm.CLIENT_BINARY):
                allowed = client
            elif argv[0] == Path(sys.executable).as_posix():
                allowed = validator
            else:
                self.fail(f"unexpected command {argv[0]}")
            for token in argv[1:]:
                if token.startswith("--"):
                    seen.add(token)
                    self.assertIn(token, allowed, token)
        self.assertNotIn("--world-seed", seen)
        self.assertIn("--isolation-layers", seen)

    def test_scene_config_keys_are_read_by_main_client(self):
        literals = _scene_config_literals()
        for path in self.out.glob("*.scene.json"):
            config = json.loads(path.read_text(encoding="utf-8"))
            for key in _json_keys(config):
                self.assertIn(key, literals, f"{path.name}: {key}")

    def test_visual_recapture_uses_supported_flags_and_single_layer_isolations(self):
        script = (HERE / "recapture_visual_defects.sh").read_text(encoding="utf-8")
        allowed = _client_flag_literals() | _validator_flags() | {
            "--out", "--config", "--json", "--strict", "--verdict"}
        self.assertFalse(set(re.findall(r"--[a-zA-Z0-9-]+", script)) - allowed)
        for line in script.splitlines():
            if re.search(r'"\$(client|qa)" ', line) and "sha256sum" not in line:
                self.assertIn("--hidden-window --no-audio", line)
        masks = re.findall(r"--isolation-layers ([a-z,]+)", script)
        self.assertCountEqual([mask.split(",") for mask in masks],
                              [ISOLATION_VARIANTS[k] for k in ("no-aerial", "no-particles", "no-water")])

    def test_seed_and_weather_identities_match_client_inputs(self):
        text = (SRC / "main_client.cpp").read_text(encoding="utf-8")
        self.assertIn('traversal ? std::to_string(traversal->seed) : "424242"', text)
        self.assertTrue(set(sm.WEATHER_TYPES) <= _scene_config_literals())

    def test_isolation_tokens_are_accepted_by_isolation_config(self):
        accepted = _isolation_literals()
        for argv in self._command_lines():
            for index, token in enumerate(argv):
                if token == "--isolation-layers":
                    for layer in argv[index + 1].split(","):
                        self.assertIn(layer, accepted)


class HighSoilIsolationTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.full, self.bare = [Path(tmp.name) / name for name in ("full", "no-aerial")]
        for root in (self.full, self.bare):
            root.mkdir()
            aerial = root == self.full
            sources = ({"aerial-opacity": {"status": "captured", "channels": 1,
                        "dimensions": [24, 16, 1], "files": ["aerial-opacity-0.pfm"]}}
                       if aerial else {"aerial": {"status": "unavailable"}})
            manifest = dict(schema="luminumbra.terrain_coverage_capture.v1", enabled=True, complete=True,
                            capture_phase="same_rendered_frame_after_postprocessing_before_present_unmeasured",
                            matrix_layout="column_major",
                            live=dict(render_uploads_settled=True, submit_observed=True,
                                      chunks=[dict(submitted=True)],
                                      streaming=dict(generation_pending=0, meshing_pending=0,
                                                     terrain_uploads_pending=0,
                                                     water_uploads_pending=0)),
                            lighting_uniforms=dict(u_farWorldLadder=0, u_farSunEnabled=0),
                            far=dict(enabled=True, draw_observed=True, draws=2, indices=24,
                                     wanted=2, resident_wanted=2, missing_after_eviction=0,
                                     stale_after_eviction=0, pending=0),
                            jitter_ndc=[0, 0], taau_enabled=False, lighting_sources=sources,
                            depth_convention=dict(direction="reversed", clear_value=0),
                            color_dimensions=[24, 16], gbuffer_dimensions=[24, 16],
                            view=[1]*16, gbuffer_projection=[1]*16, render_frame=401, time_of_day=0.04,
                            weather={}, ambient_color=[0.1]*3, clouds={}, volumetric_quality=0)
            (root / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
            # Only the lower half has covered soil. PFM starts there, PGM/PPM end there.
            (root / "material.pgm").write_bytes(b"P5\n24 16\n255\n" + bytes([255]*192 + [2]*192))
            (root / "depth.pfm").write_bytes(b"Pf\n24 16\n-1.0\n" + struct.pack("<f", 0.1)*192 + bytes(768))
            for name, sample in (("albedo", (0.1, 0.06, 0.04)), ("normal", (0, 1, 0))):
                (root / (name + ".pfm")).write_bytes(b"PF\n24 16\n1.0\n" + struct.pack(">3f", *sample)*192 + bytes(2304))
            def band(central, outer):
                return (outer*8 + central*8 + outer*8)*8
            if aerial:
                (root / "aerial-opacity-0.pfm").write_bytes(b"Pf\n24 16\n-1.0\n" +
                    band(struct.pack("<f", 0.1), struct.pack("<f", 0.3)) + bytes(768))
            colors = ((138, 111, 107), (150, 126, 123)) if aerial else ((123, 91, 87), (123, 91, 88))
            (root / "color.ppm").write_bytes(b"P6\n24 16\n255\n" + bytes(576) + band(*map(bytes, colors)))

    def test_matched_historical_lift_and_persistent_step(self):
        result = visual_defect_pairs.compare(self.full, self.bare)
        self.assertEqual(result["far_mode"], "legacy")
        self.assertTrue(result["aerial_dominant"])
        self.assertEqual(result["outer_minus_central"], [12, 15, 16])
        self.assertEqual(result["no_aerial_outer_minus_central"], [0, 0, 1])
        self.assertEqual(result["screen_regions"]["central"]["matched"], 64)
        (self.bare / "color.ppm").write_bytes((self.full / "color.ppm").read_bytes())
        self.assertFalse(visual_defect_pairs.compare(self.full, self.bare)["aerial_dominant"])

    @staticmethod
    def set_ladder(root, *, far_sun=1, **changes):
        target = root / "manifest.json"
        data = json.loads(target.read_text(encoding="utf-8"))
        data["far"] = dict(effective_mode="ladder", complete=True, coverage_settled=True,
                           submission_occurred=True, submission_refusal="None", draws=2,
                           indices=24, submitted_water_indices=6, bound_cave_policy=0,
                           numeric_policy=0)
        data["far"].update(changes)
        data["lighting_uniforms"].update(u_farWorldLadder=1, u_farSunEnabled=far_sun)
        target.write_text(json.dumps(data), encoding="utf-8")

    def test_high_pair_requires_both_ranges_and_the_same_far_path(self):
        path = self.bare / "manifest.json"
        receipt = json.loads(path.read_text(encoding="utf-8"))
        for change in (dict(live={**receipt["live"], "chunks": [dict(submitted=False)]}),
                       dict(far=None), dict(far={**receipt["far"], "draws": 0}),
                       dict(far={**receipt["far"], "draw_observed": False})):
            path.write_text(json.dumps({**receipt, **change}), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "submission"):
                visual_defect_pairs.compare(self.full, self.bare)

        self.set_ladder(self.bare)
        with self.assertRaisesRegex(ValueError, "mismatched far mode"):
            visual_defect_pairs.compare(self.full, self.bare)
        self.set_ladder(self.full)
        self.assertEqual(visual_defect_pairs.compare(self.full, self.bare)["far_mode"], "ladder")
        for change in (dict(submitted_water_indices=24), dict(bound_cave_policy=1),
                       dict(numeric_policy=1), dict(submission_refusal="DrawRejected")):
            self.set_ladder(self.bare, **change)
            with self.assertRaises(ValueError):
                visual_defect_pairs.compare(self.full, self.bare)

    def test_legacy_draws_require_settled_coverage(self):
        path = self.bare / "manifest.json"
        receipt = json.loads(path.read_text(encoding="utf-8"))
        for change in (dict(missing_after_eviction=1), dict(stale_after_eviction=1),
                       dict(pending=1), dict(resident_wanted=1), dict(wanted=0, resident_wanted=0),
                       dict(pending=False)):
            changed = dict(receipt, far={**receipt["far"], **change})
            path.write_text(json.dumps(changed), encoding="utf-8")
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "unsettled"):
                visual_defect_pairs.compare(self.full, self.bare)

    def test_ladder_draws_require_native_settlement(self):
        self.set_ladder(self.bare)
        for settled in (False, 1, None):
            self.set_ladder(self.full, coverage_settled=settled)
            with self.subTest(settled=settled), self.assertRaisesRegex(ValueError, "unsettled"):
                visual_defect_pairs.compare(self.full, self.bare)

    def test_soil_refuses_missing_ladder_evidence(self):
        self.set_ladder(self.full)
        for group, key in (("far", "coverage_settled"), ("lighting_uniforms", "u_farSunEnabled")):
            self.set_ladder(self.bare)
            path = self.bare / "manifest.json"
            receipt = json.loads(path.read_text(encoding="utf-8"))
            del receipt[group][key]
            path.write_text(json.dumps(receipt), encoding="utf-8")
            with self.subTest(key=key), self.assertRaises(ValueError):
                visual_defect_pairs.compare(self.full, self.bare)

    def test_soil_requires_matching_valid_far_sun_uniforms(self):
        self.set_ladder(self.full)
        self.set_ladder(self.bare, far_sun=0)
        with self.assertRaisesRegex(ValueError, "mismatched u_farSunEnabled"):
            visual_defect_pairs.compare(self.full, self.bare)
        self.set_ladder(self.full, far_sun=0)
        self.assertTrue(visual_defect_pairs.compare(self.full, self.bare)["aerial_dominant"])
        for invalid in (False, 0.0, 2, None):
            for root in (self.full, self.bare):
                self.set_ladder(root, far_sun=invalid)
            with self.subTest(invalid=invalid), self.assertRaisesRegex(
                    ValueError, "u_farSunEnabled"):
                visual_defect_pairs.compare(self.full, self.bare)

    def test_refuses_changed_pose_backlog_or_mismatched_gbuffer(self):
        path = self.bare / "manifest.json"
        original = json.loads(path.read_text(encoding="utf-8"))
        for key in ("view", "live"):
            manifest = copy.deepcopy(original)
            if key == "view":
                manifest[key][12] += 1
            else:
                manifest[key]["streaming"]["meshing_pending"] = 1
            path.write_text(json.dumps(manifest), encoding="utf-8")
            with self.assertRaises(ValueError):
                visual_defect_pairs.compare(self.full, self.bare)
        path.write_text(json.dumps(original), encoding="utf-8")
        (self.bare / "albedo.pfm").write_bytes((self.bare / "normal.pfm").read_bytes())
        with self.assertRaisesRegex(ValueError, "insufficient matched soil"):
            visual_defect_pairs.compare(self.full, self.bare)

    def test_half_scale_and_actual_canopy_control_are_required(self):
        receipt = json.loads((self.full / "manifest.json").read_text(encoding="utf-8"))
        for root, enabled in ((self.full, 1), (self.bare, 0)):
            receipt["color_dimensions"] = [48, 32]
            receipt["lighting_uniforms"] = {"u_caveAmbientOcclusion": [enabled]}
            (root / "manifest.json").write_text(json.dumps(receipt), encoding="utf-8")
        self.assertTrue(visual_defect_pairs.canopy(self.full, self.bare)["half_scale_pair"])
        for key, bad in (("lighting_uniforms", {"u_caveAmbientOcclusion": [1]}),
                         ("color_dimensions", [24, 16])):
            (self.bare / "manifest.json").write_text(json.dumps({**receipt, key: bad}), encoding="utf-8")
            with self.assertRaises(ValueError):
                visual_defect_pairs.canopy(self.full, self.bare)

    def test_world_pan_accepts_enabled_preference_but_rejects_ambiguous_or_unpaired_frames(self):
        settings = dict(ui_overlay=False, live_menu_preview=True, live_menu_preview_preference=True,
                        time_of_day=0.04, render_scale=1, isolation_layer_mask=511, weather_type=0,
                        rain_intensity=0, snow_intensity=0, cloud_coverage=0)
        receipt = dict(schema=1, status="complete", world_seed=424242, camera={"position": [8, 19, 8]},
                       resolution={"width": 1280, "height": 720}, render_settings=settings)
        for root, enabled in ((self.full, True), (self.bare, False)):
            settings["terrain_culling"] = enabled
            for index in range(145):
                receipt["simulation_tick"] = index * 60
                (root / f"frame_{index:04d}.manifest.json").write_text(json.dumps(receipt), encoding="utf-8")
        self.assertEqual(visual_defect_pairs.pan(self.full, self.bare)["matched_pan_frames"], 145)
        path = self.bare / "frame_0040.manifest.json"
        original = json.loads(path.read_text(encoding="utf-8"))
        for field in ("terrain_culling", "live_menu_preview", "ui_overlay"):
            changed = copy.deepcopy(original)
            changed["render_settings"][field] = not settings[field]
            path.write_text(json.dumps(changed), encoding="utf-8")
            with self.assertRaises(ValueError):
                visual_defect_pairs.pan(self.full, self.bare)
        original["camera"]["position"][0] += 1
        path.write_text(json.dumps(original), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "mismatched camera"):
            visual_defect_pairs.pan(self.full, self.bare)


if __name__ == "__main__":
    unittest.main()
