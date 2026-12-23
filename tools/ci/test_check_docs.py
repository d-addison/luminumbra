#!/usr/bin/env python3

import importlib.util
import json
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


REQUIRED_CHARTER_HEADINGS = (
    "## Stability tiers",
    "## Save format",
    "## Modding surfaces",
    "## Native ABI",
    "## Network protocol",
    "## Supported release platforms",
    "## Cross-platform determinism",
    "## Deprecation windows",
    "## Configuration and CLI stability",
)

REQUIRED_STABILITY_TIERS = ("`stable`", "`experimental`", "`internal`")

_CROSS_FILE_FRAGMENT_RE = re.compile(
    r"\[[^\]]*\]\((?!https?://|mailto:|#)[^)#\s]+\.md#[^)\s]+\)"
)
_FORBIDDEN_LABEL_RE = re.compile(r"\b(?:phase|pr)\s+\d+\b", re.IGNORECASE)


def validate_v1_charter(charter_text: str, engine_guide_text: str) -> list[str]:
    failures: list[str] = []
    if "[v1-compatibility-charter.md](v1-compatibility-charter.md)" not in engine_guide_text:
        failures.append("docs/engine-guide.md is missing direct link to v1-compatibility-charter.md")
    if "v1-compatibility-charter.md#" in engine_guide_text:
        failures.append("docs/engine-guide.md uses forbidden fragment link to v1-compatibility-charter.md")
    for match in _CROSS_FILE_FRAGMENT_RE.findall(charter_text):
        failures.append(f"docs/v1-compatibility-charter.md uses forbidden cross-file fragment link: {match}")
    for tier in REQUIRED_STABILITY_TIERS:
        if tier not in charter_text:
            failures.append(f"docs/v1-compatibility-charter.md is missing stability tier {tier}")
    headings = {line.strip() for line in charter_text.splitlines() if line.startswith("## ")}
    for heading in REQUIRED_CHARTER_HEADINGS:
        if heading not in headings:
            failures.append(f"docs/v1-compatibility-charter.md is missing section heading: {heading}")
    for match in _FORBIDDEN_LABEL_RE.findall(charter_text):
        failures.append(f"docs/v1-compatibility-charter.md contains forbidden process label: {match}")
    return failures


class V1CompatibilityCharterTests(unittest.TestCase):
    root = Path(__file__).resolve().parents[2]

    def _read_inputs(self) -> tuple[str, str]:
        charter = (self.root / "docs/v1-compatibility-charter.md").read_text(encoding="utf-8")
        guide = (self.root / "docs/engine-guide.md").read_text(encoding="utf-8")
        return charter, guide

    def test_charter_exists_and_satisfies_contract(self):
        charter_path = self.root / "docs/v1-compatibility-charter.md"
        self.assertTrue(charter_path.is_file(), "docs/v1-compatibility-charter.md must exist")
        charter, guide = self._read_inputs()
        self.assertEqual(validate_v1_charter(charter, guide), [])

    def test_charter_names_the_frozen_revisions_and_compiler_policies(self):
        charter, _ = self._read_inputs()
        contract = self.root / "tools/release/v1_determinism.json"
        pins = json.loads(contract.read_text(encoding="utf-8"))
        section = charter.split("## Cross-platform determinism\n", 1)[1].split("\n## ", 1)[0]
        for term in (
            contract.name,
            f"kAuthorityRulesRevision = {pins['shipping']['authority_rules_revision']}",
            f"kNonRegionalAuthorityRulesRevision = {pins['historical']['authority_rules_revision']}",
            f"World hash revision | `{pins['hash_revision']}`",
            pins["world_hash_schema"], pins["world_hash_algorithm"],
            "FastNoise2", "AVX2", "-ffp-contract=off", "/fp:precise",
            "(v1-release-candidate-process.md)",
        ):
            with self.subTest(term=term):
                self.assertIn(term, section)

    def test_rejects_missing_engine_guide_link(self):
        charter, guide = self._read_inputs()
        tampered = guide.replace("[v1-compatibility-charter.md](v1-compatibility-charter.md)", "removed")
        self.assertTrue(
            any("missing direct link" in msg for msg in validate_v1_charter(charter, tampered))
        )

    def test_rejects_fragment_link_in_engine_guide(self):
        charter, guide = self._read_inputs()
        tampered = guide + "\n[bad](v1-compatibility-charter.md#save-format)\n"
        self.assertTrue(
            any("forbidden fragment link" in msg for msg in validate_v1_charter(charter, tampered))
        )

    def test_rejects_cross_file_fragment_link_in_charter(self):
        charter, guide = self._read_inputs()
        tampered = charter + "\nSee [guide](engine-guide.md#world-format-compatibility).\n"
        self.assertTrue(
            any("cross-file fragment link" in msg for msg in validate_v1_charter(tampered, guide))
        )

    def test_rejects_missing_stability_tier(self):
        charter, guide = self._read_inputs()
        for tier in REQUIRED_STABILITY_TIERS:
            with self.subTest(tier=tier):
                tampered = charter.replace(tier, "unspecified")
                self.assertTrue(
                    any(f"missing stability tier {tier}" in msg for msg in validate_v1_charter(tampered, guide))
                )

    def test_rejects_missing_required_section(self):
        charter, guide = self._read_inputs()
        for heading in REQUIRED_CHARTER_HEADINGS:
            with self.subTest(heading=heading):
                tampered = charter.replace(heading, "## Removed section")
                self.assertTrue(
                    any(f"missing section heading: {heading}" in msg for msg in validate_v1_charter(tampered, guide))
                )

    def test_rejects_forbidden_phase_or_pr_label(self):
        charter, guide = self._read_inputs()
        for prefix, number in (("Phase", "2"), ("PR", "123")):
            with self.subTest(prefix=prefix, number=number):
                tampered = charter + f"\n{prefix} {number}\n"
                self.assertTrue(
                    any("forbidden process label" in msg for msg in validate_v1_charter(tampered, guide))
                )


if __name__ == "__main__":
    unittest.main()
