#!/usr/bin/env python3
"""Tests for the standalone luminumbra GLB validator."""

from __future__ import annotations

import importlib.util
import json
import runpy
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


HERE = Path(__file__).resolve().parent
VALIDATOR = HERE / "validate_glb.py"
FIXTURE_GENERATOR = HERE / "fixtures" / "make_fixtures.py"


def load_validator_module():
    spec = importlib.util.spec_from_file_location("luminumbra_validate_glb", VALIDATOR)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def expanded_chain_document(joint_count, helper_roots=1, scene_nodes=None):
    """A skin of `joint_count` named joints in a chain under `helper_roots` unique helpers.

    Node 0..helper_roots-1 are non-joint helpers (each the parent of the next, the last
    parent of the first joint), then the joints, then the skinned mesh node.
    """
    nodes = []
    for index in range(helper_roots):
        nodes.append({"name": f"helper_{index}", "children": [index + 1]})
    for index in range(joint_count):
        node = {"name": f"joint_{index}"}
        if index + 1 < joint_count:
            node["children"] = [helper_roots + index + 1]
        nodes.append(node)
    nodes.append({"name": "body", "mesh": 0, "skin": 0})
    mesh_node = len(nodes) - 1
    document = {
        "nodes": nodes,
        "skins": [{"joints": list(range(helper_roots, helper_roots + joint_count))}],
        "scenes": [{"nodes": [0, mesh_node] if scene_nodes is None else scene_nodes}],
        "scene": 0,
    }
    return document


class ValidateGlbTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.temporary_directory = tempfile.TemporaryDirectory(prefix="luminumbra_glb_")
        cls.fixture_dir = Path(cls.temporary_directory.name)
        result = subprocess.run(
            [sys.executable, str(FIXTURE_GENERATOR), "--output-dir", str(cls.fixture_dir)],
            check=False,
            capture_output=True,
            text=True, encoding="utf-8", errors="strict",
        )
        if result.returncode != 0:
            raise RuntimeError(f"fixture generation failed: {result.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        cls.temporary_directory.cleanup()

    def validate(self, fixture: str) -> tuple[subprocess.CompletedProcess[str], dict]:
        result = subprocess.run(
            [sys.executable, str(VALIDATOR), str(self.fixture_dir / fixture)],
            check=False,
            capture_output=True,
            text=True, encoding="utf-8", errors="strict",
        )
        self.assertTrue(result.stdout, result.stderr)
        return result, json.loads(result.stdout)

    def assert_report_shape(self, report: dict) -> None:
        self.assertIn("valid", report)
        self.assertIn("profile", report)
        self.assertIsInstance(report.get("findings"), list)
        for finding in report["findings"]:
            self.assertIsInstance(finding.get("rule_id"), str)
            self.assertEqual(finding.get("severity"), "error")
            location = finding.get("location")
            self.assertIsInstance(location, dict)
            self.assertEqual(
                set(location),
                {"mesh", "primitive", "joint", "accessor", "vertex", "attribute", "extension"},
            )

    def test_clean_static(self) -> None:
        result, report = self.validate("clean_static.glb")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertTrue(report["valid"])
        self.assertEqual(report["profile"], "static")
        self.assertEqual(report["findings"], [])
        self.assert_report_shape(report)

    def test_static_placement_checks_selected_ancestors_before_export(self) -> None:
        validator = load_validator_module()
        path = self.fixture_dir / "clean_static.glb"
        for ancestor, rule in (
            ({"scale": [0, 2, 3]}, "scene.singular_transform"),
            ({"rotation": [0, 0, 0, .75]}, "scene.rotation"),
            ({"matrix": [1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]}, "scene.transform"),
            ({"matrix": [1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]}, "scene.singular_transform"),
            ({"matrix": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
              "scale": [2, 3, 4]}, "scene.transform"),
            ({"children": [1, 1]}, "scene.hierarchy"),
            ({"children": []}, "scene.empty"),
            ({"mesh": 99}, "scene.mesh"),
            ({"mesh": False}, "scene.mesh"),
            ({"matrix": [-1, 0, 0, 0, .5, 2, 0, 0, 0, 0, 1, 0, 1, 2, 3, 1]}, None),
        ):
            with self.subTest(ancestor=ancestor):
                document, binary = validator.parse_glb(path)
                document["nodes"] = [{"children": [1], **ancestor}, {"mesh": 0}, {"scale": [0, 0, 0]}]
                document["scenes"].append({"nodes": [2]})
                check = validator.Validator(path, document, binary)
                check.validate()
                self.assertEqual([f["rule_id"] for f in check.findings], [rule] if rule else [])

    def test_static_mask_cutoff_and_required_storage(self) -> None:
        validator = load_validator_module()
        path = self.fixture_dir / "clean_static.glb"
        for cutoff in (0, .37, 1, -.1, 1.1, True, "0.5", float("nan")):
            with self.subTest(cutoff=cutoff):
                document, binary = validator.parse_glb(path)
                document["materials"] = [{"alphaMode": "MASK", "alphaCutoff": cutoff}]
                document["meshes"][0]["primitives"][0]["material"] = 0
                check = validator.Validator(path, document, binary)
                check.validate()
                valid = type(cutoff) in (int, float) and 0 <= cutoff <= 1
                self.assertEqual([f["rule_id"] for f in check.findings],
                                 [] if valid else ["material.alpha_cutoff"])
        document, binary = validator.parse_glb(path)
        del document["bufferViews"][0]["buffer"]
        check = validator.Validator(path, document, binary)
        check.validate()
        self.assertEqual([f["rule_id"] for f in check.findings], ["accessor.data"])

    def test_clean_skinned(self) -> None:
        result, report = self.validate("clean_skinned.glb")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertTrue(report["valid"])
        self.assertEqual(report["profile"], "skinned")
        self.assertEqual(report["findings"], [])
        self.assert_report_shape(report)

    def test_seeded_defects(self) -> None:
        expected = {
            "missing_normal.glb": "attribute.normal",
            "nonindexed.glb": "primitive.indexed",
            "unsupported_extension.glb": "extension.unsupported",
            "mixed_geometry.glb": "geometry.mixed_static_skinned",
            "bad_weights.glb": "skin.weights_normalized",
            "joint_out_of_range.glb": "skin.joint_range",
            "multiple_skins.glb": "skin.count",
            "too_many_joints.glb": "skin.joint_limit",
        }
        for fixture, rule_id in expected.items():
            with self.subTest(fixture=fixture):
                result, report = self.validate(fixture)
                self.assertEqual(result.returncode, 1, report)
                self.assertFalse(report["valid"])
                self.assertIn(rule_id, {finding["rule_id"] for finding in report["findings"]})
                self.assert_report_shape(report)

    def test_inverse_bind_float_normalization_flag(self) -> None:
        fixture = runpy.run_path(str(FIXTURE_GENERATOR))
        for normalized in (False, True):
            with self.subTest(normalized=normalized):
                document, binary = fixture["make_document"](skinned=True)
                accessor = document["skins"][0]["inverseBindMatrices"]
                document["accessors"][accessor]["normalized"] = normalized
                path = self.fixture_dir / "inverse_bind_flag.glb"
                fixture["write_glb"](path, document, binary)
                result, report = self.validate(path.name)
                self.assertEqual(result.returncode, 1 if normalized else 0, report)
                self.assertEqual(report["valid"], not normalized)
                self.assertEqual(
                    [finding["rule_id"] for finding in report["findings"]],
                    ["skin.inverse_bind"] if normalized else [],
                )
                self.assert_report_shape(report)

    def skin_findings(self, document) -> list[str]:
        module = load_validator_module()
        validator = module.Validator(Path("expanded.glb"), document, b"")
        validator._validate_skin_profile(document["skins"])
        return [finding["rule_id"] for finding in validator.findings]

    def test_expanded_joint_limit(self) -> None:
        # The producer limit counts the joints plus every non-joint ancestor once.
        self.assertEqual(self.skin_findings(expanded_chain_document(127)), [])
        self.assertEqual(self.skin_findings(expanded_chain_document(128, helper_roots=0)), [])
        self.assertEqual(self.skin_findings(expanded_chain_document(128)), ["skin.joint_limit"])
        self.assertEqual(self.skin_findings(expanded_chain_document(126, helper_roots=2)), [])
        self.assertEqual(
            self.skin_findings(expanded_chain_document(127, helper_roots=2)), ["skin.joint_limit"]
        )

    def test_shared_ancestor_counts_once(self) -> None:
        # Two sibling joints under one helper: 1 helper + 2 joints, not 2 + 2.
        document = {
            "nodes": [
                {"name": "helper", "children": [1, 2]},
                {"name": "left"},
                {"name": "right"},
                {"name": "body", "mesh": 0, "skin": 0},
            ],
            "skins": [{"joints": [1, 2]}],
            "scenes": [{"nodes": [0, 3]}],
            "scene": 0,
        }
        self.assertEqual(self.skin_findings(document), [])
        wide = expanded_chain_document(0)
        wide["nodes"] = [{"name": "helper", "children": list(range(1, 128))}]
        wide["nodes"] += [{"name": f"leaf_{index}"} for index in range(127)]
        wide["nodes"].append({"name": "body", "mesh": 0, "skin": 0})
        wide["skins"] = [{"joints": list(range(1, 128))}]
        wide["scenes"] = [{"nodes": [0, 128]}]
        self.assertEqual(self.skin_findings(wide), [])  # 127 joints + one shared helper = 128
        wide["nodes"].insert(128, {"name": "extra"})
        wide["nodes"][0]["children"].append(128)
        wide["nodes"][129]["skin"] = 0
        wide["skins"] = [{"joints": list(range(1, 129))}]
        wide["scenes"] = [{"nodes": [0, 129]}]
        self.assertEqual(self.skin_findings(wide), ["skin.joint_limit"])  # 129 expanded

    def test_expanded_ancestry_refusals(self) -> None:
        offscene = expanded_chain_document(2, scene_nodes=[3])
        self.assertIn("skin.scene", self.skin_findings(offscene))
        two_parents = expanded_chain_document(2)
        two_parents["nodes"][0]["children"] = [1, 2]
        self.assertIn("skin.hierarchy", self.skin_findings(two_parents))
        cycle = expanded_chain_document(2)
        cycle["nodes"][2]["children"] = [0]
        self.assertIn("skin.hierarchy", self.skin_findings(cycle))
        split = expanded_chain_document(2, helper_roots=0)
        split["nodes"][0].pop("children")
        self.assertIn("skin.hierarchy", self.skin_findings(split))

    def test_usage_error(self) -> None:
        result = subprocess.run(
            [sys.executable, str(VALIDATOR)],
            check=False,
            capture_output=True,
            text=True, encoding="utf-8", errors="strict",
        )
        self.assertEqual(result.returncode, 2)
        error = json.loads(result.stderr)
        self.assertEqual(error["error"], "usage")


if __name__ == "__main__":
    unittest.main(verbosity=2)
