#!/usr/bin/env python3
"""Contract checks for the support, crash-reporting, and diagnostic bundle flow."""

from __future__ import annotations

import importlib.util
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SUPPORT_DOC = "docs/support-and-crash-reporting.md"
TEMPLATE_PATH = ".github/ISSUE_TEMPLATE/crash-report.yml"
ENGINE_GUIDE = "docs/engine-guide.md"

_PUBLIC_TREE_PATH = Path(__file__).with_name("validate_public_tree.py")
_PUBLIC_TREE_SPEC = importlib.util.spec_from_file_location("validate_public_tree", _PUBLIC_TREE_PATH)
assert _PUBLIC_TREE_SPEC and _PUBLIC_TREE_SPEC.loader
PUBLIC_TREE = importlib.util.module_from_spec(_PUBLIC_TREE_SPEC)
sys.modules[_PUBLIC_TREE_SPEC.name] = PUBLIC_TREE
_PUBLIC_TREE_SPEC.loader.exec_module(PUBLIC_TREE)

CROSS_FILE_ANCHOR = re.compile(r"\[[^\]]*\]\((?!https?://|mailto:)[^)#\s]+\.md#[^)\s]+\)")
DIRECT_SUPPORT_LINK = re.compile(r"\[[^\]]+\]\(support-and-crash-reporting\.md\)")


def validate_no_cross_file_anchors(text: str) -> list[str]:
    return [f"cross-file fragment link rejected by Doxygen check: {m.group(0)}"
            for m in CROSS_FILE_ANCHOR.finditer(text)]


def validate_support_doc(text: str) -> list[str]:
    failures: list[str] = []
    lower = text.casefold()

    required_headings = (
        "## end-to-end crash report flow",
        "## local diagnostic log bundle contents, layout, and bounds",
        "## redaction and sanitization guarantees",
        "## privacy statement",
        "## support window and end-of-life (eol) policy for `1.x` releases",
    )
    for heading in required_headings:
        if heading not in lower:
            failures.append(f"missing required section heading: {heading}")

    required_flow_stages = ("capture", "local inspection", "submission", "triage")
    for stage in required_flow_stages:
        if f"**{stage}" not in lower:
            failures.append(f"missing crash flow stage: {stage}")

    required_privacy_tokens = (
        "what is collected locally",
        "what is not collected",
        "no personally identifiable information (pii)",
        "no credentials",
        "automatic background upload",
        "strictly opt-in user submission",
    )
    for token in required_privacy_tokens:
        if token not in lower:
            failures.append(f"missing privacy guarantee: {token}")

    required_redaction_tokens = (
        "enforced in code:",
        "user-side sanitization required before public submission:",
        "never attach `.dmp` files",
        "bundleleaf",
        "_check_name",
    )
    for token in required_redaction_tokens:
        if token not in lower:
            failures.append(f"missing redaction/sanitization requirement: {token}")

    required_eol_tokens = (
        "active support",
        "90 days",
        "end-of-life (eol)",
        "180 days",
        "security.md",
    )
    for token in required_eol_tokens:
        if token not in lower:
            failures.append(f"missing 1.x support/EOL policy token: {token}")

    required_bundle_tokens = (
        "luminumbra-crash-report v1",
        "crash-<pid>.txt",
        "crash-<timestamp>.txt",
        "hang-<ts>.txt",
        "logs/luminumbra.log",
        "luminumbra.render_crash.v1",
        ".albedo.pfm",
        ".normal.pfm",
        ".depth.pfm",
        ".material.pfm",
        ".ids.bin",
        ".draws.json",
        ".probe-x-y.json",
        ".diagnostics.json",
        "lvid",
        "512 mib",
        "16,777,216",
        "16,384",
        "64 mib",
    )
    for token in required_bundle_tokens:
        if token not in lower:
            failures.append(f"missing bundle schema/bound token: {token}")

    failures.extend(validate_no_cross_file_anchors(text))
    return failures


def validate_crash_template(text: str) -> list[str]:
    failures: list[str] = []
    lower = text.casefold()

    for key in ("name: crash report", "description:", "title:", "labels:", "body:"):
        if key not in lower:
            failures.append(f"missing issue template key: {key}")

    required_ids = (
        "id: privacy_and_redaction",
        "id: version",
        "id: component",
        "id: platform",
        "id: environment",
        "id: reproduction",
        "id: expected_vs_actual",
        "id: crash_report_excerpt",
        "id: log_excerpt",
        "id: diagnostic_bundle_summary",
    )
    for field_id in required_ids:
        if field_id not in lower:
            failures.append(f"missing issue template field: {field_id}")

    for token in (
        "strictly opt-in",
        "support-and-crash-reporting.md",
        "security.md",
        "sanitized",
        "pii",
        "credentials",
        ".dmp",
        "luminumbra-crash-report v1",
        "logs/luminumbra.log",
    ):
        if token not in lower:
            failures.append(f"missing issue template guidance token: {token}")

    # Require every checkbox option inside privacy_and_redaction to be required.
    block_match = re.search(
        r"id:\s*privacy_and_redaction\b(.*?)(?=\n  - type:|\Z)",
        text,
        re.DOTALL,
    )
    if not block_match:
        failures.append("privacy_and_redaction block could not be parsed")
    else:
        required_flags = re.findall(r"\brequired:\s*(true|false)\b", block_match.group(1), re.IGNORECASE)
        if not required_flags or any(flag.casefold() != "true" for flag in required_flags):
            failures.append("privacy_and_redaction checkbox must be required")

    return failures


def validate_engine_guide_link(text: str) -> list[str]:
    failures: list[str] = []
    if re.search(r"support-and-crash-reporting\.md#", text):
        failures.append("engine-guide.md must not use a cross-file fragment link to support-and-crash-reporting.md")
    if not DIRECT_SUPPORT_LINK.search(text):
        failures.append("engine-guide.md must link directly to support-and-crash-reporting.md")
    return failures


class SupportFlowContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.support_text = (ROOT / SUPPORT_DOC).read_text(encoding="utf-8")
        cls.template_text = (ROOT / TEMPLATE_PATH).read_text(encoding="utf-8")
        cls.engine_guide_text = (ROOT / ENGINE_GUIDE).read_text(encoding="utf-8")

    def test_support_doc_contract_passes(self) -> None:
        self.assertEqual(validate_support_doc(self.support_text), [])

    def test_crash_report_template_contract_passes(self) -> None:
        self.assertEqual(validate_crash_template(self.template_text), [])

    def test_engine_guide_links_directly_without_anchor(self) -> None:
        self.assertEqual(validate_engine_guide_link(self.engine_guide_text), [])

    def test_public_tree_policy_accepts_support_files(self) -> None:
        for relative in (SUPPORT_DOC, TEMPLATE_PATH, "tools/ci/test_support_flow_contract.py"):
            with self.subTest(path=relative):
                self.assertEqual(PUBLIC_TREE.inspect_path(relative), [])
                content = (ROOT / relative).read_text(encoding="utf-8")
                self.assertEqual(PUBLIC_TREE.inspect_text(relative, content), [])

    def test_constants_match_source_implementations(self) -> None:
        crash_src = (ROOT / "src/luminumbra_common/core/CrashReport.cpp").read_text(encoding="utf-8")
        log_src = (ROOT / "src/luminumbra_common/core/Log.cpp").read_text(encoding="utf-8")
        diag_src = (ROOT / "src/luminumbra_client/rendering/DiagnosticCapture.cpp").read_text(encoding="utf-8")
        bundle_src = (ROOT / "tools/perf/render_crash_bundle.py").read_text(encoding="utf-8")

        self.assertIn('kReportHeader = "luminumbra-crash-report v1"', crash_src)
        self.assertIn("kMaxReportTargets = 8", crash_src)
        self.assertIn("suffix < 1024", crash_src)
        self.assertIn("kSinkCapacity = 1024", crash_src)
        self.assertIn("logs/luminumbra.log", log_src)
        self.assertIn("kMaxPixels = 16777216", diag_src)
        self.assertIn("kMaxDimension = 16384", diag_src)
        self.assertIn("512U * 1024U * 1024U", diag_src)
        self.assertIn('"LVID"', diag_src)
        self.assertIn("luminumbra.render_crash.v1", bundle_src)
        self.assertIn("MAX_DUMP_BYTES = 64 * 1024 * 1024", bundle_src)
        self.assertIn("MAX_IMAGE_BYTES = 512 * 1024 * 1024", bundle_src)
        self.assertIn("MAX_FILES = 32", bundle_src)
        self.assertIn("MAX_MODULES = 512", bundle_src)

    # Independent negative controls verifying every guard fails closed.
    def test_rejects_missing_privacy_no_auto_upload_guarantee(self) -> None:
        mutated = self.support_text.replace("automatic background upload", "background sync")
        self.assertTrue(any("privacy guarantee" in f for f in validate_support_doc(mutated)))

    def test_rejects_missing_redaction_section(self) -> None:
        mutated = self.support_text.replace("## Redaction and sanitization guarantees", "## Notes")
        self.assertTrue(any("section heading" in f for f in validate_support_doc(mutated)))

    def test_rejects_missing_eol_policy_notice(self) -> None:
        mutated = self.support_text.replace("180 days", "some time")
        self.assertTrue(any("EOL" in f for f in validate_support_doc(mutated)))

    def test_rejects_missing_bundle_schema_constant(self) -> None:
        mutated = self.support_text.replace("luminumbra.render_crash.v1", "luminumbra.other.v1")
        self.assertTrue(any("bundle schema/bound token" in f for f in validate_support_doc(mutated)))

    def test_rejects_cross_file_anchor_in_support_doc(self) -> None:
        mutated = self.support_text + "\nSee [engine-guide.md](engine-guide.md#shipping-defaults).\n"
        self.assertTrue(any("cross-file fragment link" in f for f in validate_support_doc(mutated)))

    def test_rejects_missing_required_template_checkbox(self) -> None:
        # Only relax the first checkbox while later fields remain required: true.
        mutated = self.template_text.replace("required: true", "required: false", 1)
        self.assertTrue(any("must be required" in f for f in validate_crash_template(mutated)))

    def test_rejects_missing_template_field(self) -> None:
        mutated = self.template_text.replace("id: crash_report_excerpt", "id: omitted_field")
        self.assertTrue(any("crash_report_excerpt" in f for f in validate_crash_template(mutated)))

    def test_rejects_engine_guide_anchor_or_missing_link(self) -> None:
        missing = self.engine_guide_text.replace("support-and-crash-reporting.md", "other-doc.md")
        self.assertTrue(validate_engine_guide_link(missing))
        anchored = self.engine_guide_text.replace(
            "(support-and-crash-reporting.md)",
            "(support-and-crash-reporting.md#privacy-statement)",
        )
        self.assertTrue(any("fragment link" in f for f in validate_engine_guide_link(anchored)))


if __name__ == "__main__":
    unittest.main()
