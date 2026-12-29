#!/usr/bin/env python3
"""Negative controls for the Body A evidence gate."""

from __future__ import annotations

import contextlib
import copy
import hashlib
import io
import json
import re
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_body_a_evidence as gate  # noqa: E402

COMMIT = "a" * 40


def png(shade: int, width: int = 2) -> bytes:
    def chunk(kind: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
        )

    header = struct.pack(">IIBBBBB", width, 1, 8, 0, 0, 0, 0)
    pixels = zlib.compress(b"\0" + bytes([shade]) * width)
    return gate.PNG + chunk(b"IHDR", header) + chunk(b"IDAT", pixels) + chunk(b"IEND", b"")


class BodyAEvidence(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name)
        self.pins = gate.current_pins()
        cells = [
            {
                "id": name,
                "first_failure": None,
                "repeat_digests": [hashlib.sha256(name.encode()).hexdigest()] * 2,
                "runs": ["first", "second"],
                "counts": {"samples": 60, "max_error_mm": 0.5},
            }
            for name in gate.expected_cells()
        ]
        views = []
        for number, view in enumerate(gate.VIEWS):
            images = {}
            for side, shade in (("eye", 2 * number), ("observer", 2 * number + 1)):
                data = png(shade)
                (self.base / f"{view}-{side}.png").write_bytes(data)
                images[side] = {
                    "path": f"{view}-{side}.png",
                    "sha256": hashlib.sha256(data).hexdigest(),
                    "commit": COMMIT,
                }
            views.append(
                {
                    "id": f"view/{view}",
                    **images,
                    "tick": 100 + number,
                    "contacts": 1,
                    "review": {
                        "reviewer": "reviewer",
                        "verdict": "approved",
                        "native": True,
                        "sha256": [images["eye"]["sha256"], images["observer"]["sha256"]],
                    },
                }
            )
        self.index = {
            "schema": gate.SCHEMA,
            "commit": COMMIT,
            "producer": "producer",
            "pins": self.pins,
            "cells": cells,
            "views": views,
        }

    def refuse(self, pattern: str, change) -> None:
        index = copy.deepcopy(self.index)
        change(index)
        with self.assertRaisesRegex(gate.EvidenceError, pattern):
            gate.check(index, self.base, COMMIT, self.pins)

    def test_complete_evidence_passes(self) -> None:
        size = gate.check(self.index, self.base, COMMIT, self.pins)
        self.assertEqual(size, {"cells": 3 * 11 * 2 + 9 * 2 + 9 * 4, "views": 12})

    def test_matrix_is_the_one_the_tests_run(self) -> None:
        source = (gate.ROOT / "test/physics/BodyConformance_test.cpp").read_text(encoding="utf-8")
        listed = re.search(r"expected\{(.*?)\};", source, re.S)
        self.assertIsNotNone(listed)
        self.assertEqual(set(re.findall(r'"([^"]+)"', listed.group(1))), set(gate.STATIONS))
        soak = (gate.ROOT / "test/net/BodyPredictionSoak_test.cpp").read_text(encoding="utf-8")
        cells = re.findall(r"Soak\((\d+), \{(\d+), (\d+), (\d+)\}, (\d+)\);", soak)
        self.assertEqual(
            {(int(s), f"{d}-{j}-{n}/{lead}") for s, d, j, n, lead in cells},
            {(s, w) for s in gate.SEEDS for w in gate.WIRES},
        )

    def test_a_missing_repeated_or_unknown_cell_is_refused(self) -> None:
        self.refuse("course/balanced/idle/player is missing", lambda i: i["cells"].pop(0))
        self.refuse("appears twice", lambda i: i["cells"].append(i["cells"][0]))
        self.refuse("unexpected id", lambda i: i["cells"][0].update(id="course/balanced/moon/npc"))
        self.refuse("view/recovery is missing", lambda i: i["views"].pop())

    def test_repeats_must_agree_and_be_independent(self) -> None:
        def differ(i):
            i["cells"][3]["repeat_digests"][1] = "0" * 64

        self.refuse("the repeats differ", differ)
        self.refuse("two different runs", lambda i: i["cells"][0].update(runs=["one", "one"]))
        self.refuse("two sha256", lambda i: i["cells"][0].update(repeat_digests=["0" * 64]))

    def test_the_first_failure_is_named(self) -> None:
        def fail(i):
            i["cells"][5]["first_failure"] = "tick 41"
            i["cells"][9]["first_failure"] = "tick 2"

        self.refuse(f"{re.escape(self.index['cells'][5]['id'])}: first failure 'tick 41'", fail)
        self.refuse("first failure 'absent'", lambda i: i["cells"][0].pop("first_failure"))

    def test_counts_must_be_finite_and_nonempty(self) -> None:
        for value in (float("nan"), float("inf"), -1):
            self.refuse("max_error_mm is", lambda i, v=value: i["cells"][0]["counts"].update(max_error_mm=v))
        self.refuse("not a number", lambda i: i["cells"][0]["counts"].update(samples="60"))
        self.refuse("no samples", lambda i: i["cells"][0]["counts"].update(samples=0))
        self.refuse("no counts", lambda i: i["cells"][0].update(counts={}))

    def test_wrong_commit_and_pins_are_refused(self) -> None:
        self.refuse("evidence is for", lambda i: i.update(commit="b" * 40))
        self.refuse("pins", lambda i: i.update(pins={**self.pins, "authority_rules_revision": 25}))

    def test_images_must_be_present_current_and_real(self) -> None:
        self.refuse("stale image", lambda i: i["views"][0]["eye"].update(commit="b" * 40))
        self.refuse("cannot read", lambda i: i["views"][0]["eye"].update(path="gone.png"))
        self.refuse("beside the index", lambda i: i["views"][0]["eye"].update(path="../x.png"))
        self.refuse("does not match", lambda i: i["views"][0]["eye"].update(sha256="0" * 64))
        self.refuse("the same image", lambda i: i["views"][0].update(observer=i["views"][0]["eye"]))
        (self.base / "stance-eye.png").write_bytes(b"")
        self.refuse("empty or not a PNG", lambda i: None)
        (self.base / "stance-eye.png").write_bytes(png(0, width=0))
        self.refuse("no pixels", lambda i: None)

    def test_native_approval_is_required(self) -> None:
        def review(**changes):
            return lambda i: i["views"][0]["review"].update(changes)

        self.refuse("unreviewed", review(reviewer=" "))
        self.refuse("own capture", review(reviewer="Producer"))
        self.refuse("no native approval", review(verdict="pending"))
        self.refuse("no native approval", review(native=False))
        self.refuse("of other images", review(sha256=["0" * 64] * 2))
        self.refuse("review: expected", lambda i: i["views"][0].pop("review"))

    def test_command_reports_the_defect(self) -> None:
        path = self.base / "index.json"
        for change, code, text in ((None, 0, "reviewed views"), ("cells", 1, "expected a list")):
            index = copy.deepcopy(self.index)
            if change:
                del index[change]
            path.write_text(json.dumps(index), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                self.assertEqual(gate.main([str(path), "--commit", COMMIT]), code)
            self.assertIn(text, out.getvalue())


if __name__ == "__main__":
    unittest.main()
