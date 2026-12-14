#!/usr/bin/env python3

import importlib.util
import re
import sys
import tempfile
import unittest
from pathlib import Path


MODULE_PATH = Path(__file__).with_name("check_docs.py")
SPEC = importlib.util.spec_from_file_location("check_docs", MODULE_PATH)
assert SPEC and SPEC.loader
MODULE = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MODULE
SPEC.loader.exec_module(MODULE)


class DocumentationLinkTests(unittest.TestCase):
    def test_accepts_existing_local_and_external_links(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "asset.css").write_text("", encoding="utf-8")
            (root / "index.html").write_text(
                '<link href="asset.css"><a href="https://example.com">external</a>',
                encoding="utf-8",
            )
            self.assertEqual(MODULE.broken_links(root), [])

    def test_rejects_missing_and_escaping_links(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "index.html").write_text(
                '<a href="missing.html">missing</a><img src="../private.png">',
                encoding="utf-8",
            )
            failures = MODULE.broken_links(root)
            self.assertEqual(len(failures), 2)


class DistantWorldStatusTests(unittest.TestCase):
    root = Path(__file__).resolve().parents[2]

    def test_no_future_assignments_to_retired_releases(self):
        for name in ("roadmap.md", "distant-world-implementation-status.md"):
            with self.subTest(document=name):
                text = (self.root / "docs" / name).read_text(encoding="utf-8")
                stale = re.search(
                    r"(?i)\b(?:planned for|deferred to|pending for) v0\.3\.[12]\b"
                    r"|\bv0\.3\.2 (?:is |\()?in preparation",
                    " ".join(text.split()),
                )
                self.assertIsNone(stale)

    def test_roadmap_tracks_the_release_split(self):
        roadmap = (self.root / "docs/roadmap.md").read_text(encoding="utf-8")
        milestones = re.findall(
            r"^\| \[(v0\.(?:3\.[1-5]|4\.0)) — [^]]+\]"
            r"\(https://github.com/d-addison/luminumbra/milestone/(\d+)\)",
            roadmap, re.MULTILINE,
        )
        self.assertEqual(
            milestones,
            [("v0.3.2", "10"), ("v0.3.3", "11"), ("v0.3.4", "12"),
             ("v0.3.5", "2"), ("v0.4.0", "3")],
        )

    def test_implementation_rows_cite_source_and_tests(self):
        path = self.root / "docs/distant-world-implementation-status.md"
        status = path.read_text(encoding="utf-8")
        rows = re.findall(r"^\| \*\*(DW\d\d)\b(.*)$", status, re.MULTILINE)
        self.assertEqual([key for key, _ in rows], [f"DW{i:02}" for i in range(1, 10)])
        for key, row in rows:
            with self.subTest(package=key):
                _, source, tests, _ = row.split("|")
                self.assertRegex(source, r"`(?:src|tools)/")
                self.assertRegex(tests, r"`(?:test/[^\s`]+_test\.cpp|tools/[^\s`]+/test_\w+\.py)`")
                for ref in re.findall(r"`((?:src|test|tools)/[^`]+)`", row):
                    self.assertTrue((self.root / ref).is_file(), ref)


if __name__ == "__main__":
    unittest.main()
