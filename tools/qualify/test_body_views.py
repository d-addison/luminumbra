#!/usr/bin/env python3
"""A capture run becomes evidence that still needs its reviewer."""

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import body_views  # noqa: E402

COMMIT = "a" * 40


class BodyViewsTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.base = Path(folder.name)
        (self.base / "body-views").mkdir()
        self.views = []
        for number, name in enumerate(body_views.evidence.VIEWS):
            view = {"id": f"view/{name}", "tick": number + 1, "contacts": 0}
            for side, shade in (("eye", 1), ("observer", 2)):
                path = f"body-views/{name}-{side}.ppm"
                (self.base / path).write_bytes(b"P6\n2 1\n255\n" + bytes([shade, number, 0] * 2))
                view[side] = {"path": path}
            self.views.append(view)
        self.write()

    def write(self):
        text = json.dumps({"schema": body_views.SCHEMA, "resolution": [2, 1], "views": self.views})
        (self.base / "body-views" / "captures.json").write_text(text, encoding="utf-8")

    def check(self, view, index):
        body_views.evidence._check_view(view["id"], view, self.base, index)

    def test_views_pass_only_after_a_review(self):
        index = body_views.convert(self.base, COMMIT, "producer")
        self.assertEqual(len(index["views"]), 12)
        for view in index["views"]:
            with self.assertRaises(body_views.evidence.EvidenceError):
                self.check(view, index)
            view["review"].update(reviewer="someone else", verdict="approved", native=True)
            self.check(view, index)

    def test_an_incomplete_run_is_refused(self):
        self.views.pop()
        self.write()
        with self.assertRaisesRegex(ValueError, "expected views"):
            body_views.convert(self.base, COMMIT, "producer")

    def test_a_path_outside_the_run_is_refused(self):
        self.views[0]["eye"]["path"] = "../eye.ppm"
        self.write()
        with self.assertRaisesRegex(ValueError, "outside"):
            body_views.convert(self.base, COMMIT, "producer")


if __name__ == "__main__":
    unittest.main()
