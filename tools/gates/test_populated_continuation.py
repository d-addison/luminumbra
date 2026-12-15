"""Exercise the real server producer and the release validator on a small fixed horizon."""
import copy
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TICKS = 16


class GateWiring(unittest.TestCase):
    def test_release_gate_requires_full_continuation(self):
        script = (HERE / "validate-engine-frontier.ps1").read_text(encoding="utf-8")
        mode = script.split("function Test-PopulatedWorldReplay {")[1].split("function Test-PopulatedAsan")[0]
        self.assertIn("--populated-continuation --ticks 54000", mode)
        self.assertIn("validate_populated_continuation.py", mode)


class PopulatedContinuation(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        spec = importlib.util.spec_from_file_location("validator", HERE / "validate_populated_continuation.py")
        cls.validator = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.validator)
        with tempfile.TemporaryDirectory() as temp:
            artifact = Path(temp) / "evidence.json"
            subprocess.run([SERVER, "--root", str(ROOT), "--populated-continuation",
                            "--ticks", str(TICKS), "--artifact", str(artifact)],
                           cwd=temp, check=True)
            cls.valid = json.loads(artifact.read_text(encoding="utf-8"))
        cls.validator.validate(cls.valid, TICKS)

    def setUp(self):
        self.evidence = copy.deepcopy(self.valid)

    def reject(self, reason):
        with self.assertRaisesRegex(ValueError, reason):
            self.validator.validate(self.evidence, TICKS)

    def test_short_run_cannot_qualify_long_gate(self):
        with self.assertRaisesRegex(ValueError, "duration"):
            self.validator.validate(self.evidence)

    def test_promotion_is_still_recorded_after_later_demotion(self):
        for branch in ("uninterrupted", "continued"):
            run = self.evidence[branch]
            state = run["final"]
            actor = state["projection"]["entities"][0]
            actor["components"]["Coarse"]["data"]["tier"] = 1
            state["ecology"] = self.validator.checksum(state["projection"])
            run["events"].append({"id": actor["id"], "tick": TICKS,
                                  "from": [1, 0], "to": [1, 0],
                                  "tier_before": 0, "tier_after": 1})
        self.validator.validate(self.evidence, TICKS)

    def test_empty_roster_even_if_both_runs_agree(self):
        for branch in ("uninterrupted", "continued"):
            self.evidence[branch]["initial"]["projection"]["entities"] = []
        self.reject("roster")

    def test_missing_travel_even_if_both_runs_agree(self):
        for branch in ("uninterrupted", "continued"):
            run = self.evidence[branch]
            run["events"] = [e for e in run["events"] if e["from"] == e["to"]]
        self.reject("travel")

    def test_missing_promotion_even_if_both_runs_agree(self):
        for branch in ("uninterrupted", "continued"):
            run = self.evidence[branch]
            run["events"] = [e for e in run["events"] if e["tier_after"] != 0]
        self.reject("promotion")

    def test_lost_reference_with_valid_checksum(self):
        state = self.evidence["continued"]["restored"]
        data = state["projection"]["entities"][0]["components"]["Senses"]["data"]
        data["nearest_food_source"] = {"kind": "null", "id": 0}
        state["ecology"] = self.validator.checksum(state["projection"])
        self.reject("reference")

    def test_altered_continuation_with_valid_checksum(self):
        state = self.evidence["continued"]["final"]
        data = state["projection"]["entities"][0]["components"]["Genome"]["data"]
        data["reproduce_cooldown"] += 1
        state["ecology"] = self.validator.checksum(state["projection"])
        self.reject("final")

    def test_same_incomplete_projection_with_valid_checksums(self):
        for branch in ("uninterrupted", "continued"):
            state = self.evidence[branch]["final"]
            del state["projection"]["entities"][0]["components"]["Genome"]["data"]["courting_ticks"]
            state["ecology"] = self.validator.checksum(state["projection"])
        self.reject("incomplete Genome")

    def test_lost_identity(self):
        state = self.evidence["continued"]["restored"]
        state["projection"]["entities"][0]["id"] = 42
        self.reject("identity")

    def test_event_divergence(self):
        events = self.evidence["continued"]["events"]
        next(event for event in events if event["from"] != event["to"])["tick"] -= 1
        self.reject("events")


if __name__ == "__main__":
    SERVER = str(Path(sys.argv.pop(1)).resolve())
    unittest.main()
