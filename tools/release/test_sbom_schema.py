#!/usr/bin/env python3
"""Explicit release-only schema tests; requires requirements-sbom.txt."""

import copy
import json
import os
import subprocess
import tempfile
import unittest

import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))

from generate_sbom import document_namespace
from test_sbom import SCRIPT, fixture_document, write_archive
from validate_sbom import validate_schema, validate_semantics


class SchemaTests(unittest.TestCase):
    def test_generated_document_passes_official_schema_and_semantics(self):
        document = fixture_document()
        validate_schema(document)
        validate_semantics(document)

    def test_missing_creation_time_fails_official_schema(self):
        document = fixture_document()
        document["creationInfo"].pop("created")
        with self.assertRaisesRegex(ValueError, "SPDX schema"):
            validate_schema(document)

    def test_schema_valid_defects_fail_semantic_validation(self):
        original = fixture_document()
        for defect in ("SHA1", "verification", "duplicate ID", "dangling relationship", "created format"):
            document = copy.deepcopy(original)
            if defect == "SHA1":
                document["files"][0]["checksums"].pop(0)
            elif defect == "verification":
                document["packages"][0].pop("packageVerificationCode")
            elif defect == "duplicate ID":
                document["files"][0]["SPDXID"] = document["files"][1]["SPDXID"]
            elif defect == "dangling relationship":
                document["relationships"][1]["relatedSpdxElement"] = "SPDXRef-Missing"
            else:
                document["creationInfo"]["created"] = "2026-09-07T12:34:56+00:00"
            document["documentNamespace"] = document_namespace(document)
            with self.subTest(defect=defect):
                validate_schema(document)
                with self.assertRaises(ValueError):
                    validate_semantics(document)


class ValidatorCliTests(unittest.TestCase):
    """The release validator entry point: schema, semantics and exact archive bytes together."""

    def run_tool(self, script: Path, *args) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(script), *map(str, args)], capture_output=True, text=True,
                              env={**os.environ, "SOURCE_DATE_EPOCH": "1788784496"})

    IDENTITY = ("--package-name", "luminumbra-source", "--package-version", "1.2.3")

    def test_validator_cli_accepts_exact_archive_and_rejects_drift(self):
        validator_script = SCRIPT.with_name("validate_sbom.py")
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp).resolve()
            archive, sbom = base / "source.tar.gz", base / "source.spdx.json"
            entries = [("pkg/a.txt", b"same"), ("pkg/b.txt", b"other")]
            write_archive(archive, entries)
            made = self.run_tool(SCRIPT, "--archive", archive, "--name", "luminumbra-source",
                                 "--version", "1.2.3", "--output", sbom)
            self.assertEqual(made.returncode, 0, made.stderr)
            passed = self.run_tool(validator_script, sbom, "--archive", archive,
                                   "--source-date-epoch", "1788784496", *self.IDENTITY)
            self.assertEqual(passed.returncode, 0, passed.stderr)
            self.assertIn("2 archive files", passed.stdout)
            for label, drift in (("digest", [("pkg/a.txt", b"samf"), entries[1]]),
                                 ("member", [entries[0], ("pkg/z.txt", b"other")]),
                                 ("count", entries[:1])):
                write_archive(archive, drift)
                with self.subTest(drift=label):
                    failed = self.run_tool(validator_script, sbom, "--archive", archive,
                                           "--source-date-epoch", "1788784496", *self.IDENTITY)
                    self.assertEqual(failed.returncode, 1)
                    self.assertIn("archive/SBOM", failed.stderr)

    def test_required_epoch_and_canonical_bytes(self):
        with tempfile.TemporaryDirectory() as temp:
            archive, sbom = Path(temp) / "source.tar.gz", Path(temp) / "source.spdx.json"
            write_archive(archive, [("pkg/a.txt", b"same")])
            made = self.run_tool(SCRIPT, "--archive", archive, "--name", "luminumbra-source",
                                 "--version", "1.2.3", "--output", sbom)
            self.assertEqual(made.returncode, 0, made.stderr)
            script = SCRIPT.with_name("validate_sbom.py")
            argv = (sbom, "--archive", archive, *self.IDENTITY)
            missing = self.run_tool(script, *argv)
            self.assertEqual(missing.returncode, 2)
            self.assertIn("--source-date-epoch", missing.stderr)
            good = sbom.read_bytes()
            for epoch in ("1788784497", "-1", "invalid", "9" * 100):
                with self.subTest(epoch=epoch):
                    failed = self.run_tool(script, *argv, f"--source-date-epoch={epoch}")
                    self.assertEqual(failed.returncode, 1, failed.stderr)
                    self.assertIn("SBOM validation: FAIL", failed.stderr)
            reversed_keys = dict(reversed(list(json.loads(good).items())))
            for raw in (json.dumps(json.loads(good)).encode(), good.rstrip(b"\n"),
                        good.replace(b"\n", b"\r\n"),
                        (json.dumps(reversed_keys, indent=2) + "\n").encode()):
                sbom.write_bytes(raw)
                with self.subTest(raw=raw[:40]):
                    failed = self.run_tool(script, *argv, "--source-date-epoch", "1788784496")
                    self.assertEqual(failed.returncode, 1, failed.stderr)
                    self.assertIn("not canonical", failed.stderr)

    def test_package_identity_arguments_are_required_and_enforced(self):
        script = SCRIPT.with_name("validate_sbom.py")
        with tempfile.TemporaryDirectory() as temp:
            archive, sbom = Path(temp) / "source.tar.gz", Path(temp) / "source.spdx.json"
            write_archive(archive, [("pkg/a.txt", b"same")])
            made = self.run_tool(SCRIPT, "--archive", archive, "--name", "luminumbra-source",
                                 "--version", "1.2.3", "--output", sbom)
            self.assertEqual(made.returncode, 0, made.stderr)
            base = (sbom, "--archive", archive, "--source-date-epoch", "1788784496")
            for supplied, absent in ((("--package-name", "luminumbra-source"), "--package-version"),
                                     (("--package-version", "1.2.3"), "--package-name"), ((), "--package-name")):
                with self.subTest(supplied=supplied):
                    failed = self.run_tool(script, *base, *supplied)
                    self.assertEqual(failed.returncode, 2)
                    self.assertIn(absent, failed.stderr)
            for args, field in ((("--package-name", "luminumbra-other", "--package-version", "1.2.3"), "package name"),
                                (("--package-name", "luminumbra-source", "--package-version", "1.2.4"),
                                 "package version")):
                with self.subTest(args=args):
                    failed = self.run_tool(script, *base, *args)
                    self.assertEqual(failed.returncode, 1, failed.stderr)
                    self.assertIn(f"SBOM validation: FAIL - {field} mismatch", failed.stderr)


if __name__ == "__main__":
    unittest.main()
