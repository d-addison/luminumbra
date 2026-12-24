#!/usr/bin/env python3
"""A pinned pack must be our own work or carry the owner's approval."""

from __future__ import annotations

import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import check_provenance  # noqa: E402

OWN = {"origin": "own-work", "made_by": "tools/example.py"}
THIRD_PARTY = {
    "origin": "third-party", "author": "Someone Else", "license": "CC0-1.0",
    "source": "https://example.com/model",
    "owner_approval": {"approved_by": "owner", "date": "2026-12-23",
                       "record": "https://example.com/decision"},
}


def manifest(record=None):
    pack = {"version": "1.0.0", "required": True}
    if record is not None:
        pack["provenance"] = record
    return {"packs": {"pack": pack}}


class Provenance(unittest.TestCase):
    def run_tool(self, *arguments):
        return subprocess.run([sys.executable, "-B", str(HERE / "check_provenance.py"), *arguments],
                              capture_output=True, text=True, check=False)

    def test_the_repository_manifest_passes(self):
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_pin_without_a_record_fails(self):
        # Every pin before this check looked like this, including a third-party model that
        # was published through our own release page.
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "packs.json"
            path.write_text(json.dumps(manifest()), encoding="utf-8")
            result = self.run_tool("--manifest", str(path))
        self.assertEqual(result.returncode, 1)
        self.assertIn("pack: has no provenance record", result.stderr)

    def test_own_work_and_approved_third_party_work_pass(self):
        self.assertEqual(check_provenance.check(manifest(OWN)), [])
        self.assertEqual(check_provenance.check(manifest(THIRD_PARTY)), [])

    def test_a_free_licence_is_not_an_approval(self):
        record = {key: value for key, value in THIRD_PARTY.items() if key != "owner_approval"}
        self.assertEqual(check_provenance.check(manifest(record)),
                         ["pack: is third-party work without the owner's approval"])

    def test_incomplete_records_fail(self):
        for path, value in [(("author",), ""), (("license",), None), (("source",), "example.com"),
                            (("owner_approval", "approved_by"), " "),
                            (("owner_approval", "date"), "soon"),
                            (("owner_approval", "record"), "asked in chat"),
                            (("owner_approval", "aproved_by"), "typo"), (("origin",), "unknown")]:
            record = copy.deepcopy(THIRD_PARTY)
            target = record
            for key in path[:-1]:
                target = target[key]
            target[path[-1]] = value
            with self.subTest(path=path):
                self.assertTrue(check_provenance.check(manifest(record)))
        self.assertTrue(check_provenance.check(manifest({"origin": "own-work"})))

    def test_an_empty_manifest_is_not_a_pass(self):
        self.assertTrue(check_provenance.check({"packs": {}}))
        self.assertTrue(check_provenance.check({}))


if __name__ == "__main__":
    unittest.main()
