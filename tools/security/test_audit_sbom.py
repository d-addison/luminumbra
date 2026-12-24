#!/usr/bin/env python3
"""Deterministic unit tests and negative controls for tools/security/audit_sbom.py."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
AUDIT_SCRIPT = ROOT / "tools/security/audit_sbom.py"
SPDX_SCHEMA_PATH = ROOT / "tools/release/spdx/spdx-2.3.schema.json"

_SPEC = importlib.util.spec_from_file_location("audit_sbom", AUDIT_SCRIPT)
assert _SPEC is not None and _SPEC.loader is not None
audit_sbom = importlib.util.module_from_spec(_SPEC)
sys.modules[_SPEC.name] = audit_sbom
_SPEC.loader.exec_module(audit_sbom)

COPIED_FILES = (
    "THIRD_PARTY_LICENSES.md",
    "vendor/CMakeLists.txt",
    "vendor/basisu/CMakeLists.txt",
    "vendor/basisu/LICENSE",
    "vendor/basisu/LICENSES/Zstandard.txt",
    "vendor/basisu/basisu-v1_60-source.json",
    "vendor/cgltf/cgltf.h",
    "vendor/monocypher/monocypher.c",
    "vendor/fastnoise/LICENSE",
    "vendor/fastnoise/CMakeLists.txt",
    "vendor/renderdoc/renderdoc_app.h",
    "vendor/rmlui/rmlui-6.1-source.json",
    "vendor/shader-tools.lock.json",
    "cmake/diligent.cmake",
    "cmake/gameinput.cmake",
    "cmake/patches/jolt-startup.json",
    "cmake/rmlui_source.cmake",
    "cmake/stb_resize.cmake",
    "cmake/tracy.cmake",
    "src/luminumbra_common/CMakeLists.txt",
    "tools/ci/deps-lock.json",
    "docs/security-threat-model.md",
    "docs/engine-guide.md",
)


def _stage_minimal_repo(dest: Path) -> Path:
    """Create a minimal, valid repository copy suitable for isolated mutation tests."""
    for rel in COPIED_FILES:
        src = ROOT / rel
        dst = dest / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)

    # Create stub files for every fuzz harness referenced in docs/security-threat-model.md.
    threat_text = (dest / "docs/security-threat-model.md").read_text(encoding="utf-8")
    fuzz_match = re.search(
        r"^## Fuzzing Targets and Coverage Inventory\s*\n(.*?)(?=^## |\Z)",
        threat_text,
        re.M | re.S,
    )
    assert fuzz_match is not None
    for rel in re.findall(r"`([^`]+\.(?:cpp|py))`", fuzz_match.group(1)):
        target = dest / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text("// stub harness\n", encoding="utf-8")
    return dest


class AuditSbomTests(unittest.TestCase):
    def _run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-I", "-B", str(AUDIT_SCRIPT), *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=False,
        )

    def test_real_repo_passes_check(self) -> None:
        result = self._run_cli("--root", str(ROOT), "--check")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("security-sbom-audit: PASS", result.stdout)

        records, fuzz_targets = audit_sbom.audit_repository(ROOT)
        self.assertGreaterEqual(len(records), 25)
        self.assertEqual(set(fuzz_targets), set(audit_sbom.REQUIRED_FUZZ_TARGETS))
        for rec in records:
            self.assertTrue(rec.license_declared, rec.name)
            self.assertTrue(rec.license_concluded, rec.name)
            self.assertEqual(
                audit_sbom.validate_spdx_expression(rec.license_concluded),
                rec.license_concluded,
                rec.name,
            )

    def test_write_sbom_is_byte_identical_and_spdx23_compatible(self) -> None:
        schema = json.loads(SPDX_SCHEMA_PATH.read_text(encoding="utf-8"))
        allowed_top = set(schema["properties"])
        required_top = set(schema["required"])
        allowed_pkg = set(schema["properties"]["packages"]["items"]["properties"])
        required_pkg = set(schema["properties"]["packages"]["items"]["required"])
        allowed_rel = set(schema["properties"]["relationships"]["items"]["properties"])
        allowed_rel_types = set(
            schema["properties"]["relationships"]["items"]["properties"]["relationshipType"]["enum"]
        )

        with tempfile.TemporaryDirectory() as tmp:
            first = Path(tmp) / "sbom-a.spdx.json"
            second = Path(tmp) / "sbom-b.spdx.json"
            res_a = self._run_cli("--root", str(ROOT), "--check", "--write-sbom", str(first))
            res_b = self._run_cli("--root", str(ROOT), "--write-sbom", str(second))
            self.assertEqual(res_a.returncode, 0, res_a.stderr)
            self.assertEqual(res_b.returncode, 0, res_b.stderr)

            bytes_a = first.read_bytes()
            bytes_b = second.read_bytes()
            self.assertEqual(bytes_a, bytes_b, "SBOM output must be byte-identical across runs")

            text_a = bytes_a.decode("utf-8")
            doc = json.loads(text_a)
            self.assertEqual(
                text_a,
                json.dumps(doc, indent=2, sort_keys=True, ensure_ascii=True) + "\n",
                "SBOM JSON must be canonically formatted with sorted keys",
            )
            self.assertTrue(required_top.issubset(doc.keys()))
            self.assertTrue(set(doc.keys()).issubset(allowed_top))
            self.assertEqual(doc["spdxVersion"], "SPDX-2.3")
            self.assertEqual(doc["dataLicense"], "CC0-1.0")
            self.assertEqual(doc["SPDXID"], "SPDXRef-DOCUMENT")

            pkg_ids: set[str] = set()
            for pkg in doc["packages"]:
                self.assertTrue(required_pkg.issubset(pkg.keys()), pkg.get("name"))
                self.assertTrue(set(pkg.keys()).issubset(allowed_pkg), pkg.get("name"))
                self.assertNotIn(pkg["SPDXID"], pkg_ids)
                pkg_ids.add(pkg["SPDXID"])
                self.assertIn(
                    pkg["licenseConcluded"],
                    {audit_sbom.validate_spdx_expression(pkg["licenseConcluded"])},
                )

            for rel in doc["relationships"]:
                self.assertTrue(set(rel.keys()).issubset(allowed_rel))
                self.assertIn(rel["relationshipType"], allowed_rel_types)

    def test_refuses_disallowed_copyleft_and_unknown_licenses(self) -> None:
        for bad_expr in (
            "GPL-3.0-only",
            "GPL-2.0-or-later",
            "LGPL-2.1-only",
            "AGPL-3.0-only",
            "MPL-2.0",
            "MIT AND GPL-3.0-only",
            "Unknown-License-1.0",
            "Proprietary",
        ):
            with self.subTest(expr=bad_expr):
                with self.assertRaises(audit_sbom.AuditError):
                    audit_sbom.validate_spdx_expression(bad_expr)

        # Dual-licensed permissive alternative remains allowed and concludes to the permissive branch.
        self.assertEqual(audit_sbom.validate_spdx_expression("FTL OR GPL-2.0-or-later"), "FTL")

        with tempfile.TemporaryDirectory() as tmp:
            repo = _stage_minimal_repo(Path(tmp))
            audit_sbom.audit_repository(repo)  # green baseline before mutation

            notices = repo / "THIRD_PARTY_LICENSES.md"
            original = notices.read_text(encoding="utf-8")
            mutated = original.replace(
                "| [EnTT](https://github.com/skypjack/entt) | Entity-component-system registry | MIT |",
                "| [EnTT](https://github.com/skypjack/entt) | Entity-component-system registry | GPL-3.0-only |",
                1,
            )
            self.assertNotEqual(original, mutated)
            notices.write_text(mutated, encoding="utf-8")

            with self.assertRaisesRegex(audit_sbom.AuditError, "permissive allowlist"):
                audit_sbom.audit_repository(repo)

    def test_refuses_missing_and_empty_licenses(self) -> None:
        for empty_expr in ("", "   ", "NOASSERTION", "NONE"):
            with self.subTest(expr=empty_expr):
                with self.assertRaises(audit_sbom.AuditError):
                    audit_sbom.validate_spdx_expression(empty_expr)

        with tempfile.TemporaryDirectory() as tmp:
            repo = _stage_minimal_repo(Path(tmp))
            audit_sbom.audit_repository(repo)

            notices = repo / "THIRD_PARTY_LICENSES.md"
            original = notices.read_text(encoding="utf-8")

            # Empty license cell
            notices.write_text(
                original.replace(
                    "| [EnTT](https://github.com/skypjack/entt) | Entity-component-system registry | MIT |",
                    "| [EnTT](https://github.com/skypjack/entt) | Entity-component-system registry |  |",
                    1,
                ),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(audit_sbom.AuditError, "empty license"):
                audit_sbom.audit_repository(repo)

            # Missing dependency row altogether
            notices.write_text(
                original.replace(
                    "| [EnTT](https://github.com/skypjack/entt) | Entity-component-system registry | MIT |\n",
                    "",
                    1,
                ),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(audit_sbom.AuditError, "missing license"):
                audit_sbom.audit_repository(repo)

    def test_refuses_missing_or_tampered_dependency_pins(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _stage_minimal_repo(Path(tmp))
            audit_sbom.audit_repository(repo)

            # 1) Moving branch reference even when CMake and lock agree.
            vendor_cmake = repo / "vendor/CMakeLists.txt"
            deps_lock = repo / "tools/ci/deps-lock.json"
            orig_vendor = vendor_cmake.read_text(encoding="utf-8")
            orig_lock = deps_lock.read_text(encoding="utf-8")
            vendor_cmake.write_text(orig_vendor.replace("GIT_TAG v3.15.0", "GIT_TAG main", 1), encoding="utf-8")
            deps_lock.write_text(orig_lock.replace('"revision": "v3.15.0"', '"revision": "main"', 1), encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "moving branch"):
                audit_sbom.audit_repository(repo)

            # 2) Mismatched revision between CMake and deps-lock.json.
            vendor_cmake.write_text(orig_vendor, encoding="utf-8")
            deps_lock.write_text(orig_lock.replace('"revision": "v3.15.0"', '"revision": "v3.15.9"', 1), encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "mismatch"):
                audit_sbom.audit_repository(repo)
            deps_lock.write_text(orig_lock, encoding="utf-8")

            # 3) Tampered sha256 in shader-tools.lock.json.
            shader_lock = repo / "vendor/shader-tools.lock.json"
            orig_shader = shader_lock.read_text(encoding="utf-8")
            shader_data = json.loads(orig_shader)
            shader_data["projects"][0]["sha256"] = "not-a-valid-sha256"
            shader_lock.write_text(json.dumps(shader_data, indent=2), encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "sha256"):
                audit_sbom.audit_repository(repo)
            shader_lock.write_text(orig_shader, encoding="utf-8")

            # 4) Tampered Basis Universal source_identity mismatch.
            basisu = repo / "vendor/basisu/basisu-v1_60-source.json"
            orig_basisu = basisu.read_text(encoding="utf-8")
            basisu_data = json.loads(orig_basisu)
            basisu_data["source_identity"] = "0" * 64
            basisu.write_text(json.dumps(basisu_data), encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "_basisu_identity"):
                audit_sbom.audit_repository(repo)
            basisu.write_text(orig_basisu, encoding="utf-8")

            # 5) Tampered RmlUi source_identity mismatch.
            rmlui = repo / "vendor/rmlui/rmlui-6.1-source.json"
            orig_rmlui = rmlui.read_text(encoding="utf-8")
            rmlui_data = json.loads(orig_rmlui)
            rmlui_data["source_identity"] = "0" * 64
            rmlui.write_text(json.dumps(rmlui_data), encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "_rmlui_identity"):
                audit_sbom.audit_repository(repo)
            rmlui.write_text(orig_rmlui, encoding="utf-8")

            # 6) Tampered GameInput SHA-256 pin.
            gameinput = repo / "cmake/gameinput.cmake"
            orig_gi = gameinput.read_text(encoding="utf-8")
            gameinput.write_text(re.sub(r'"[0-9a-f]{64}"', '"bad"', orig_gi, count=1), encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "SHA-256"):
                audit_sbom.audit_repository(repo)

    def test_refuses_missing_threat_model_section_or_link(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _stage_minimal_repo(Path(tmp))
            audit_sbom.audit_repository(repo)

            threat = repo / "docs/security-threat-model.md"
            orig_threat = threat.read_text(encoding="utf-8")

            # Missing required section heading
            threat.write_text(
                orig_threat.replace("## Luau Scripting Sandbox Threat Model", "## Scripting Notes", 1),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(audit_sbom.AuditError, "Luau Scripting Sandbox Threat Model"):
                audit_sbom.audit_repository(repo)

            # Missing 1.0 gate rule
            threat.write_text(
                re.sub(r"zero\s+open\s+P0/P1\s+security\s+findings", "best effort security", orig_threat, flags=re.I),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(audit_sbom.AuditError, "zero open P0/P1"):
                audit_sbom.audit_repository(repo)
            threat.write_text(orig_threat, encoding="utf-8")

            # Missing link in docs/engine-guide.md
            guide = repo / "docs/engine-guide.md"
            orig_guide = guide.read_text(encoding="utf-8")
            guide.write_text(orig_guide.replace("(security-threat-model.md)", "(missing.md)"), encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "security-threat-model.md"):
                audit_sbom.audit_repository(repo)

    def test_refuses_missing_fuzz_target_coverage_or_harness_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _stage_minimal_repo(Path(tmp))
            audit_sbom.audit_repository(repo)

            threat = repo / "docs/security-threat-model.md"
            orig_threat = threat.read_text(encoding="utf-8")

            # Remove one required fuzz target row
            stripped = "\n".join(
                line for line in orig_threat.splitlines()
                if "`network-wire-framing`" not in line
            ) + "\n"
            threat.write_text(stripped, encoding="utf-8")
            with self.assertRaisesRegex(audit_sbom.AuditError, "network-wire-framing"):
                audit_sbom.audit_repository(repo)
            threat.write_text(orig_threat, encoding="utf-8")

            # Delete one referenced harness file on disk
            (repo / "test/scripting/lua_sandbox_escape_test.cpp").unlink()
            with self.assertRaisesRegex(audit_sbom.AuditError, "missing fuzz harness file"):
                audit_sbom.audit_repository(repo)

    def test_cli_refuses_to_write_sbom_when_audit_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _stage_minimal_repo(Path(tmp) / "repo")
            out_path = Path(tmp) / "out.spdx.json"
            notices = repo / "THIRD_PARTY_LICENSES.md"
            notices.write_text(
                notices.read_text(encoding="utf-8").replace("| MIT |", "| GPL-3.0-only |", 1),
                encoding="utf-8",
            )
            result = self._run_cli("--root", str(repo), "--write-sbom", str(out_path))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("security-sbom-audit: FAIL", result.stderr)
            self.assertFalse(out_path.exists(), "failed audit must not write an SBOM file")


if __name__ == "__main__":
    unittest.main()
