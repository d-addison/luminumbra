#!/usr/bin/env python3
"""Offline rehearsal of the source release workflow against repository HEAD."""

import copy
import datetime as dt
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_sbom as generator
import validate_package
import verify_release
from validate_sbom import validate_schema


class SourceReleaseRehearsalTests(unittest.TestCase):
    def test_head_archive_inventory_and_corruption_refusals(self):
        if shutil.which("git") is None:
            self.skipTest("Git is unavailable for the source release rehearsal")
        root = Path(__file__).resolve().parents[2]
        env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        head = subprocess.run(["git", "rev-parse", "--verify", "HEAD"], cwd=root, env=env,
                              capture_output=True, text=True)
        if head.returncode != 0:
            self.skipTest("Source release rehearsal requires a Git checkout with resolvable HEAD")
        epoch_result = subprocess.run(verify_release.cmd_commit_epoch("HEAD"), cwd=root, env=env,
                                      capture_output=True, text=True)
        self.assertEqual(epoch_result.returncode, 0, epoch_result.stderr)
        epoch = epoch_result.stdout.strip()
        env["SOURCE_DATE_EPOCH"] = epoch
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        with tempfile.TemporaryDirectory() as temp:
            archive, sbom = Path(temp) / "source.tar", Path(temp) / "source.spdx.json"
            archived = subprocess.run(verify_release.cmd_git_archive(archive, "HEAD", "9.9.9"),
                                      cwd=root, env=env, capture_output=True, text=True)
            self.assertEqual(archived.returncode, 0, archived.stderr)
            with tarfile.open(archive) as stream:
                offenders = [member.name for member in stream if validate_package.is_forbidden(member.name)]
            self.assertEqual(offenders, [], "source archive contains forbidden package entries")
            generate = [sys.executable, "-B", str(Path(generator.__file__)), "--archive", str(archive),
                        "--name", "luminumbra-source", "--version", "9.9.9", "--output", str(sbom)]
            validator = [sys.executable, "-B", str(Path(generator.__file__).with_name("validate_sbom.py")),
                         str(sbom), "--archive", str(archive), "--package-name", "luminumbra-source",
                         "--package-version", "9.9.9", "--source-date-epoch", epoch]
            made = subprocess.run(generate, cwd=temp, env=env, capture_output=True, text=True)
            self.assertEqual(made.returncode, 0, made.stderr)
            good = sbom.read_bytes()
            document = json.loads(good)
            validate_schema(document)
            passed = subprocess.run(validator, cwd=temp, env=env, capture_output=True, text=True)
            self.assertEqual(passed.returncode, 0, passed.stderr)
            self.assertIn("SBOM validation: PASS", passed.stdout)
            again = subprocess.run(generate, cwd=temp, env=env, capture_output=True, text=True)
            self.assertEqual(again.returncode, 0, again.stderr)
            self.assertEqual(sbom.read_bytes(), good)

            # Each CLI invocation reads one mutation without another generation.
            for label in ("wrong epoch", "created", "comment", "version", "whitespace", "digest"):
                changed = copy.deepcopy(document)
                command = list(validator)
                if label == "wrong epoch":
                    command[-1] = str(int(epoch) + 1)
                elif label == "created":
                    created = dt.datetime.fromisoformat(changed["creationInfo"]["created"].replace("Z", "+00:00"))
                    changed["creationInfo"]["created"] = (created + dt.timedelta(seconds=1)).strftime("%Y-%m-%dT%H:%M:%SZ")
                elif label == "comment":
                    changed["creationInfo"]["comment"] = "Foreign creation convention."
                elif label == "version":
                    changed["packages"][0]["versionInfo"] = "9.9.8"
                elif label == "digest":
                    changed["files"][0]["checksums"][0]["checksumValue"] = "0" * 40
                    sha1s = [c["checksumValue"] for f in changed["files"] for c in f["checksums"]
                             if c["algorithm"] == "SHA1"]
                    changed["packages"][0]["packageVerificationCode"]["packageVerificationCodeValue"] = hashlib.sha1(
                        "".join(sorted(sha1s)).encode("ascii"), usedforsecurity=False).hexdigest()
                changed["documentNamespace"] = generator.document_namespace(changed)
                raw = (json.dumps(changed) if label == "whitespace" else generator.canonical_text(changed))
                sbom.write_bytes(raw.encode("utf-8"))
                failed = subprocess.run(command, cwd=temp, env=env, capture_output=True, text=True)
                with self.subTest(corruption=label):
                    self.assertEqual(failed.returncode, 1, failed.stderr)
                    self.assertIn("SBOM validation: FAIL", failed.stderr)

            # A coordinated identity rewrite is a fully self-consistent regeneration (name, version,
            # document name and namespace all agree), so only the tag-derived arguments can refute it.
            for label, (name, version), field in (("package name", ("luminumbra-foreign", "9.9.9"), "package name"),
                                                  ("package version", ("luminumbra-source", "9.9.8"),
                                                   "package version"),
                                                  ("name and version", ("luminumbra-foreign", "9.9.8"),
                                                   "package name")):
                forged_generate = list(generate)
                forged_generate[forged_generate.index("--name") + 1] = name
                forged_generate[forged_generate.index("--version") + 1] = version
                forged = subprocess.run(forged_generate, cwd=temp, env=env, capture_output=True, text=True)
                self.assertEqual(forged.returncode, 0, forged.stderr)
                self.assertNotEqual(sbom.read_bytes(), good)
                with self.subTest(corruption=f"rewritten {label}"):
                    own = list(validator)
                    own[own.index("--package-name") + 1] = name
                    own[own.index("--package-version") + 1] = version
                    consistent = subprocess.run(own, cwd=temp, env=env, capture_output=True, text=True)
                    self.assertEqual(consistent.returncode, 0, consistent.stderr)
                    failed = subprocess.run(validator, cwd=temp, env=env, capture_output=True, text=True)
                    self.assertEqual(failed.returncode, 1, failed.stderr)
                    self.assertIn(f"SBOM validation: FAIL - {field} mismatch", failed.stderr)


if __name__ == "__main__":
    unittest.main()
