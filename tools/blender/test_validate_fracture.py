#!/usr/bin/env python3
"""Tests for the fracture-set validator and its pinned contract caps."""

from __future__ import annotations

import copy
import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Callable

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / "test" / "fixtures" / "fracture"))

import make_fracture_fixture as fixture  # noqa: E402
import validate_fracture as validator  # noqa: E402
from fixtures.make_fixtures import write_glb  # noqa: E402

VALIDATOR = HERE / "validate_fracture.py"
SCHEMA = ROOT / "docs" / "schemas" / "fracture-sidecar.v1.schema.json"


class ValidateFractureTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory(prefix="luminumbra_fracture_")
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name)

    def run_case(
        self,
        mutate_sidecar: Callable[[dict[str, Any]], None] | None = None,
        mutate_glb: Callable[[dict[str, Any]], None] | None = None,
        repin: bool = True,
    ) -> tuple[dict[str, Any], int]:
        document, binary, sidecar = fixture.build()
        if mutate_glb:
            mutate_glb(document)
        glb_path = self.path / "case.glb"
        write_glb(glb_path, document, binary)
        if repin:
            sidecar["glb_sha256"] = hashlib.sha256(glb_path.read_bytes()).hexdigest()
        if mutate_sidecar:
            mutate_sidecar(sidecar)
        sidecar_path = self.path / "case.fracture.json"
        sidecar_path.write_text(json.dumps(sidecar), encoding="utf-8")
        return validator.validate(glb_path, sidecar_path)

    def rules(self, report: dict[str, Any]) -> set[str]:
        return {finding["rule_id"] for finding in report["findings"]}

    def test_synthetic_wall_is_valid(self) -> None:
        report, status = self.run_case()
        self.assertEqual(status, 0, report["findings"])
        self.assertTrue(report["valid"])

    def test_generated_files_validate_through_the_cli(self) -> None:
        glb_path, sidecar_path = fixture.generate(self.path)
        result = subprocess.run(
            [sys.executable, "-B", str(VALIDATOR), str(glb_path)],
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(sidecar_path.name, "synthetic_wall.fracture.json")

    def test_fixture_generation_is_deterministic(self) -> None:
        first = fixture.generate(self.path / "a")
        second = fixture.generate(self.path / "b")
        for left, right in zip(first, second):
            self.assertEqual(left.read_bytes(), right.read_bytes())

    def refused(self, rule: str, **kwargs: Any) -> None:
        report, status = self.run_case(**kwargs)
        self.assertEqual(status, 1)
        self.assertIn(rule, self.rules(report))

    def test_refuses_unknown_sidecar_key(self) -> None:
        self.refused("sidecar.unknown_key", mutate_sidecar=lambda s: s.update(extra=1))

    def test_refuses_wrong_schema_id(self) -> None:
        self.refused("sidecar.schema", mutate_sidecar=lambda s: s.update(schema="luminumbra.fracture.v0"))

    def test_refuses_stale_glb_digest(self) -> None:
        self.refused("sidecar.glb_sha256_mismatch", mutate_sidecar=lambda s: s.update(glb_sha256="0" * 64))

    def test_refuses_too_many_fragments(self) -> None:
        def grow(sidecar: dict[str, Any]) -> None:
            template = sidecar["fragments"][0]
            sidecar["fragments"] = [
                dict(copy.deepcopy(template), id=f"f{index:03d}") for index in range(validator.MAX_FRAGMENTS + 1)
            ]

        self.refused("fracture.too_many_fragments", mutate_sidecar=grow)

    def test_refuses_duplicate_and_unsorted_fragments(self) -> None:
        self.refused(
            "fracture.duplicate_fragment",
            mutate_sidecar=lambda s: s["fragments"].append(copy.deepcopy(s["fragments"][0])),
        )
        self.refused("fracture.fragments_unsorted", mutate_sidecar=lambda s: s["fragments"].reverse())

    def test_refuses_bad_ids_and_materials(self) -> None:
        self.refused("fracture.fragment_id", mutate_sidecar=lambda s: s["fragments"][0].update(id="Bad Id"))
        self.refused("fracture.material_id", mutate_sidecar=lambda s: s["fragments"][0].update(material_id="Stone"))

    def test_refuses_bad_stage_and_missing_grounding(self) -> None:
        self.refused("fracture.stage", mutate_sidecar=lambda s: s["fragments"][0].update(stage="shatter"))

        def ungrounded(sidecar: dict[str, Any]) -> None:
            for fragment in sidecar["fragments"]:
                fragment["grounded"] = False

        self.refused("fracture.no_grounded", mutate_sidecar=ungrounded)

    def test_refuses_dangling_unsorted_and_duplicate_links(self) -> None:
        self.refused(
            "fracture.link_endpoint",
            mutate_sidecar=lambda s: s["links"].append({"a": "r0c0", "b": "zz", "strength": 5}),
        )
        self.refused(
            "fracture.link_order",
            mutate_sidecar=lambda s: s["links"].append({"a": "r1c1", "b": "r0c0", "strength": 5}),
        )
        self.refused(
            "fracture.duplicate_link",
            mutate_sidecar=lambda s: s["links"].append(copy.deepcopy(s["links"][0])),
        )
        self.refused("fracture.link_strength", mutate_sidecar=lambda s: s["links"][0].update(strength=0))

    def test_refuses_fragment_with_no_support_path(self) -> None:
        self.refused(
            "fracture.unsupported_at_rest",
            mutate_sidecar=lambda s: s["links"].__setitem__(
                slice(None), [link for link in s["links"] if "r1c1" not in (link["a"], link["b"])]
            ),
        )

    def test_refuses_bad_collider_and_mass(self) -> None:
        self.refused(
            "fracture.collider",
            mutate_sidecar=lambda s: s["fragments"][0]["collider"].update(half_extents=[0.0, 0.2, 0.2]),
        )
        self.refused("fracture.mass", mutate_sidecar=lambda s: s["fragments"][0].update(mass_g=0))
        self.refused(
            "fracture.collider_mismatch",
            mutate_sidecar=lambda s: s["fragments"][0]["collider"].update(half_extents=[0.6, 0.25, 0.1]),
        )

    def test_refuses_bad_carve(self) -> None:
        self.refused(
            "fracture.carve",
            mutate_sidecar=lambda s: s["carve"]["spheres"][0].update(radius=5.0),
        )
        self.refused(
            "fracture.carve",
            mutate_sidecar=lambda s: s["carve"].update(
                spheres=[s["carve"]["spheres"][0]] * (validator.MAX_CARVE_SPHERES + 1)
            ),
        )

    def test_refuses_glb_structure_faults(self) -> None:
        self.refused("fracture.node_missing", mutate_glb=lambda d: d["nodes"][1].update(name="frag_unknown"))
        self.refused(
            "fracture.node_name",
            mutate_glb=lambda d: d["nodes"][1].update(name="r0c0"),
        )
        self.refused("fracture.root", mutate_glb=lambda d: d["nodes"][0].update(name="other_root"))
        self.refused("fracture.root_transform", mutate_glb=lambda d: d["nodes"][0].update(translation=[0, 1, 0]))
        self.refused("fracture.node_transform", mutate_glb=lambda d: d["nodes"][1].update(scale=[2, 2, 2]))
        def grow_child(document: dict[str, Any]) -> None:
            # A singly parented extra leaf keeps the glTF hierarchy valid, so
            # only the fracture leaf rule can refuse the fragment.
            document["nodes"].append({"name": "fragment_child"})
            document["nodes"][1]["children"] = [len(document["nodes"]) - 1]

        self.refused("fracture.node_children", mutate_glb=grow_child)

        def second_scene(document: dict[str, Any]) -> None:
            document["scenes"].append({"nodes": [0]})

        self.refused("fracture.scene", mutate_glb=second_scene)

        def extra_node(document: dict[str, Any]) -> None:
            document["nodes"].append({"name": "stray"})

        self.refused("fracture.extra_nodes", mutate_glb=extra_node)

    def test_refuses_interior_material_without_second_primitive(self) -> None:
        def single(document: dict[str, Any]) -> None:
            document["meshes"][0]["primitives"] = document["meshes"][0]["primitives"][:1]

        self.refused("fracture.interior_without_primitive", mutate_glb=single)

    def test_refuses_collider_that_disagrees_with_mesh_bounds(self) -> None:
        def widen(document: dict[str, Any]) -> None:
            accessor = document["meshes"][0]["primitives"][0]["attributes"]["POSITION"]
            document["accessors"][accessor]["max"] = [1.0, 0.25, 0.1]

        self.refused("fracture.collider_mismatch", mutate_glb=widen)

    def test_refuses_extensions_via_the_base_glb_validator(self) -> None:
        def extend(document: dict[str, Any]) -> None:
            document["extensionsUsed"] = ["KHR_materials_unlit"]

        self.refused("glb.extension.unsupported", mutate_glb=extend)

    def test_refuses_unreadable_inputs(self) -> None:
        report, status = validator.validate(self.path / "nope.glb", self.path / "nope.fracture.json")
        self.assertEqual(status, 2)
        self.assertEqual(report["findings"][0]["rule_id"], "input.unreadable")

    def test_refuses_broken_sidecar_json(self) -> None:
        glb_path, sidecar_path = fixture.generate(self.path)
        sidecar_path.write_text("{not json", encoding="utf-8")
        report, status = validator.validate(glb_path, sidecar_path)
        self.assertEqual(status, 1)
        self.assertIn("sidecar.json", self.rules(report))


class ContractPinTests(unittest.TestCase):
    def test_schema_caps_match_the_validator(self) -> None:
        schema = json.loads(SCHEMA.read_text(encoding="utf-8"))
        properties = schema["properties"]
        self.assertEqual(schema["properties"]["schema"]["const"], validator.SCHEMA_ID)
        self.assertEqual(properties["fragments"]["maxItems"], validator.MAX_FRAGMENTS)
        self.assertEqual(properties["links"]["maxItems"], validator.MAX_LINKS)
        self.assertEqual(properties["carve"]["properties"]["spheres"]["maxItems"], validator.MAX_CARVE_SPHERES)
        self.assertEqual(properties["density_kg_m3"]["minimum"], validator.MIN_DENSITY)
        self.assertEqual(properties["density_kg_m3"]["maximum"], validator.MAX_DENSITY)
        fragment = properties["fragments"]["items"]
        self.assertEqual(set(fragment["properties"]), validator.FRAGMENT_KEYS)
        self.assertEqual(set(properties), validator.TOP_KEYS)
        self.assertEqual(properties["links"]["items"]["properties"]["strength"]["maximum"], validator.MAX_STRENGTH)
        radius = properties["carve"]["properties"]["spheres"]["items"]["properties"]["radius"]
        self.assertEqual((radius["minimum"], radius["maximum"]), (validator.MIN_CARVE_RADIUS, validator.MAX_CARVE_RADIUS))
        self.assertEqual(schema["$defs"]["fragment_id"]["pattern"], validator.FRAGMENT_ID.pattern)
        self.assertEqual(schema["$defs"]["material_id"]["pattern"], validator.MATERIAL_ID.pattern)


if __name__ == "__main__":
    unittest.main()
