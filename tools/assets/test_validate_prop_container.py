import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import validate_prop_container as vpc

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "test/fixtures/prop_containers/container_kit.json"
SCHEMA = ROOT / "docs/schemas/prop-container.v1.schema.json"


def good():
    return copy.deepcopy(json.loads(FIXTURE.read_text(encoding="utf-8"))["parts"][0]["container"])


class PropContainerValidator(unittest.TestCase):
    def test_fixture_kit_is_valid(self):
        self.assertEqual(vpc.validate_file(FIXTURE), [])

    def test_minimal_container_is_valid(self):
        minimal = {"slots": 1, "max_mass_g": 1, "max_volume_ml": 1, "access": {"frame": "a"}}
        self.assertEqual(vpc.validate_container(minimal), [])

    def test_every_mutation_is_refused(self):
        def set_(*path):
            def apply(value):
                def run(obj):
                    target = obj
                    for key in path[:-1]:
                        target = target[key]
                    target[path[-1]] = value
                return run
            return apply

        def erase(*path):
            def run(obj):
                target = obj
                for key in path[:-1]:
                    target = target[key]
                del target[path[-1]]
            return run

        cases = {
            "unknown key": set_("bogus")(1),
            "missing slots": erase("slots"),
            "zero slots": set_("slots")(0),
            "too many slots": set_("slots")(65),
            "bool slots": set_("slots")(True),
            "float slots": set_("slots")(4.5),
            "negative mass": set_("max_mass_g")(-1),
            "zero volume": set_("max_volume_ml")(0),
            "huge mass": set_("max_mass_g")((1 << 40) + 1),
            "missing access": erase("access"),
            "bad frame": set_("access", "frame")("bad name"),
            "zero radius": set_("access", "radius_mm")(0),
            "huge radius": set_("access", "radius_mm")(10001),
            "bad tag": set_("allowed_tags")(["Bad"]),
            "duplicate tag": set_("denied_tags")(["liquid", "liquid"]),
            "allowed and denied": set_("allowed_tags")(["liquid"]),
            "too many tags": set_("allowed_tags")([f"t{i}" for i in range(17)]),
            "articulation type": set_("articulation")(3),
            "settle too long": set_("settle_ticks", "open")(121),
            "settle unknown key": set_("settle_ticks", "slow")(1),
            "settle without articulation": erase("articulation"),
            "bad cue event": set_("cues", "open", "event")("Not Valid"),
            "unknown cue": set_("cues", "scream")({}),
            "unknown cue field": set_("cues", "open", "volume")(1),
            "lockable type": set_("lockable")("yes"),
        }
        for name, mutate in cases.items():
            with self.subTest(name):
                bad = good()
                mutate(bad)
                self.assertTrue(vpc.validate_container(bad), name)

    def test_kit_level_rules(self):
        kit = json.loads(FIXTURE.read_text(encoding="utf-8"))
        dup = copy.deepcopy(kit)
        dup["parts"].append(copy.deepcopy(dup["parts"][0]))
        self.assertTrue(any("duplicate" in e for e in vpc.validate_kit(dup)))
        self.assertTrue(vpc.validate_kit({"parts": "no"}))
        bad_id = copy.deepcopy(kit)
        bad_id["parts"][0]["id"] = "Bad-Id"
        self.assertTrue(vpc.validate_kit(bad_id))

    def test_duplicate_json_keys_are_refused(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "kit.json"
            path.write_text('{"parts": [], "parts": []}', encoding="utf-8")
            self.assertTrue(vpc.validate_file(path))

    def test_command_line_exit_status(self):
        script = Path(vpc.__file__)
        ok = subprocess.run([sys.executable, "-B", str(script), str(FIXTURE)], capture_output=True)
        self.assertEqual(ok.returncode, 0, ok.stderr)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "kit.json"
            path.write_text('{"parts": [{"id": "x", "container": {}}]}', encoding="utf-8")
            bad = subprocess.run([sys.executable, "-B", str(script), str(path)], capture_output=True)
            self.assertEqual(bad.returncode, 1)

    def test_schema_fragment_agrees_with_the_validator_constants(self):
        schema = json.loads(SCHEMA.read_text(encoding="utf-8"))
        props = schema["properties"]
        self.assertEqual(set(schema["required"]), set(vpc.REQUIRED))
        self.assertEqual(set(props), set(vpc.REQUIRED) | set(vpc.OPTIONAL))
        self.assertEqual(props["slots"]["maximum"], vpc.MAX_SLOTS)
        self.assertEqual(props["max_mass_g"]["maximum"], vpc.MAX_LIMIT)
        self.assertEqual(props["access"]["properties"]["radius_mm"]["maximum"], vpc.MAX_ACCESS_RADIUS_MM)
        self.assertEqual(props["settle_ticks"]["properties"]["open"]["maximum"], vpc.MAX_SETTLE_TICKS)
        self.assertEqual(set(props["cues"]["properties"]), set(vpc.CUE_NAMES))
        self.assertEqual(schema["$defs"]["id"]["pattern"], vpc.ID.pattern)
        self.assertEqual(schema["$defs"]["tag"]["pattern"], vpc.TAG.pattern)
        self.assertEqual(schema["$defs"]["node_name"]["pattern"], vpc.NODE.pattern)
        self.assertEqual(schema["$defs"]["tag_list"]["maxItems"], vpc.MAX_TAGS)


if __name__ == "__main__":
    unittest.main()
