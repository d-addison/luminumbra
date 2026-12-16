"""Replay reviewed changes from the original CPU calibration without a Git checkout."""

import json
from pathlib import Path
import unittest

REFERENCE = Path(__file__).parent / "fixtures" / "motion_reference.json"
METRICS = ("trail_px", "max_error")
# Original seven-frame calibration. All other scenes matched the instantaneous
# image exactly. Keep these anchors fixed when recording changes in the manifest.
INITIAL_ERROR = {"occluder": 8, "glass": 2}


def validate(document):
    if document["schema"] != "luminumbra.motion_reference.v1":
        raise ValueError("unexpected reference schema")
    fixtures = document["fixtures"]
    limits = {name: {"trail_px": 0, "max_error": INITIAL_ERROR.get(name, 0)}
              for name in fixtures}
    for change in document["threshold_changes"]:
        name, metric = change["fixture"], change["metric"]
        if name not in limits or metric not in METRICS:
            raise ValueError("unknown fixture or metric")
        previous, current = change["from"], change["to"]
        if (type(previous) is not int or type(current) is not int or current < 0
                or previous != limits[name][metric] or previous == current):
            raise ValueError(f"{name}.{metric} invalid threshold transition")
        reason = change.get("reason")
        if current > previous and (not isinstance(reason, str) or not reason.strip()):
            raise ValueError(f"{name}.{metric} increase requires a review reason")
        limits[name][metric] = current

    for name, row in fixtures.items():
        for metric in METRICS:
            actual = row[metric]
            if type(actual) is not int or actual != limits[name][metric]:
                raise ValueError(f"{name}.{metric} requires a matching threshold change "
                                 f"from {limits[name][metric]} to {actual}")


class MotionThresholdRatchet(unittest.TestCase):
    def setUp(self):
        self.document = json.loads(REFERENCE.read_text(encoding="utf-8"))

    def test_committed_thresholds(self):
        validate(self.document)

    def test_each_limit_needs_its_own_reason_for_growth(self):
        for name, row in self.document["fixtures"].items():
            for metric in METRICS:
                with self.subTest(fixture=name, metric=metric):
                    before = row[metric]
                    row[metric] += 1
                    with self.assertRaisesRegex(ValueError, "matching threshold change"):
                        validate(self.document)
                    change = {"fixture": name, "metric": metric, "from": before,
                              "to": before + 1, "reason": "  "}
                    self.document["threshold_changes"].append(change)
                    with self.assertRaisesRegex(ValueError, "review reason"):
                        validate(self.document)
                    change["reason"] = "Synthetic calibration adds one level of quantization."
                    validate(self.document)
                    row[metric] += 1
                    with self.assertRaisesRegex(ValueError, "matching threshold change"):
                        validate(self.document)
                    self.document["threshold_changes"].pop()
                    row[metric] = before

    def test_tightening_becomes_the_new_ceiling(self):
        document = {"schema": "luminumbra.motion_reference.v1",
                    "fixtures": {"glass": {"trail_px": 0, "max_error": 1}},
                    "threshold_changes": [{"fixture": "glass", "metric": "max_error",
                                           "from": 2, "to": 1}]}
        validate(document)
        document["fixtures"]["glass"]["max_error"] = 2
        with self.assertRaisesRegex(ValueError, "matching threshold change"):
            validate(document)


if __name__ == "__main__":
    unittest.main()
