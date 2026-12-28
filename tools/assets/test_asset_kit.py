#!/usr/bin/env python3
"""Tests for the offline asset kit validator and its parity with the engine loader."""

from __future__ import annotations

import argparse
import copy
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import warnings
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / "tools" / "blender"))

import asset_kit as ak  # noqa: E402
import physical_materials as pm  # noqa: E402
from fixtures.make_fixtures import GlbBuilder, make_document, write_glb
from test_part_admission import surface, texture

CHECKER = None
PROCESSOR = None

FIXTURES = ROOT / "test" / "fixtures" / "world_content"
PROP_KIT = FIXTURES / "prop_kit.json"
ATLAS_KIT = FIXTURES / "atlas_kit.json"
CPP_TEST = ROOT / "test" / "client" / "world_content_kit_test.cpp"
REMOVE = object()


def path_without_asset_processor():
    """PATH minus the directories that hold asset_processor.

    Other directories stay: a native program loads its runtime libraries through PATH on
    Windows, so an empty PATH stops asset_processor even when it is named explicitly.
    """
    names = ("asset_processor", "asset_processor.exe")
    kept = [entry for entry in os.environ.get("PATH", "").split(os.pathsep)
            if entry and not any(Path(entry, name).is_file() for name in names)]
    return os.pathsep.join(kept)


def prop_manifest() -> dict:
    return json.loads(PROP_KIT.read_text(encoding="utf-8"))


def pointer_set(document, pointer: str, value):
    parts = pointer.lstrip("/").split("/")
    target = document
    for part in parts[:-1]:
        target = target[int(part)] if isinstance(target, list) else target[part]
    leaf = int(parts[-1]) if isinstance(target, list) else parts[-1]
    if value is REMOVE:
        del target[leaf]
    else:
        target[leaf] = value


def circle(count: int) -> list:
    return [[0.05 * math.cos(i * 0.19), 0.05 * math.sin(i * 0.19)] for i in range(count)]


def hull_points(count: int) -> list:
    return [[0.01 * math.cos(i), 0.01 * math.sin(i), 0.002 * i] for i in range(count)]


def point_set(*pairs):
    return [list(pair) for pair in pairs]


def many_slots() -> dict:
    return {f"slot{i}": "steel" for i in range(17)}


def many_sockets() -> list:
    identity = [[1, 0, 0], [0, 1, 0], [0, 0, 1]]
    return [{"name": f"s{i}", "origin": [0, 0, 0], "axes": identity} for i in range(17)]


P = "/parts/0/prop"
# (pointer, replacement or REMOVE, expected refusal text). Every reason is also required to
# appear in the engine loader test so the two validators cannot drift apart silently.
REFUSALS = [
    (f"{P}/variation", [], "unexpected kit fields"),
    (f"{P}/variation", {"seed": 1}, "unexpected kit fields"),
    (f"{P}/variation", {"tint": 0.251}, "tint out of range"),
    (f"{P}/variation", {"dirt": -0.1}, "dirt out of range"),
    (f"{P}/variation", {"edge_wear": 1.01}, "edge_wear out of range"),
    (f"{P}/variation", {"dirt": True}, "dirt must be a number"),
    (f"{P}/variation", {"edge_wear": "1"}, "edge_wear must be a number"),
    (f"{P}/material_id", "no_such_material", "unknown physical material"),
    (f"{P}/material_id", "Steel", "invalid material_id"),
    (f"{P}/material_id", 7, "material_id must be a string"),
    (f"{P}/material_slots/handle", "no_such_material", "unknown physical material"),
    (f"{P}/material_slots", {}, "material_slots needs 1 to 16"),
    (f"{P}/material_slots", {"bad slot": "steel"}, "invalid material slot"),
    (f"{P}/material_slots", many_slots(), "material_slots needs 1 to 16"),
    (f"{P}/bench_frame/axes/0", [2, 0, 0], "out of range"),
    (f"{P}/bench_frame/axes/0", [0.5, 0, 0], "not unit length"),
    (f"{P}/bench_frame/axes/0", [0, 1, 0], "not orthogonal"),
    (f"{P}/bench_frame/axes/2", [0, 0, -1], "not right-handed"),
    (f"{P}/bench_frame/axes", [[1, 0, 0]], "needs 3 axes"),
    (f"{P}/bench_frame/origin", [0, 0, 1000], "out of range"),
    (f"{P}/bench_frame/origin", [0, 0], "must have 3 numbers"),
    (f"{P}/bench_frame/origin", [0, "a", 0], "must be a number"),
    (f"{P}/bench_frame", {"origin": [0, 0, 0]}, "unexpected kit fields"),
    (f"{P}/item_origin", [0, 0, 101], "out of range"),
    (f"{P}/support_normal", [0, 2, 0], "out of range"),
    (f"{P}/support_normal", [0, 0.5, 0], "not unit length"),
    (f"{P}/footprint", [[0, 0], [1, 0]], "3 to 32 vertices"),
    (f"{P}/footprint", point_set((-0.04, -0.04), (-0.04, 0.04), (0.04, 0.04), (0.04, -0.04)), "positive area"),
    (f"{P}/footprint", point_set((0, 0), (0.1, -0.1), (0.2, 0.1), (0.2, 0)), "self-intersects"),
    (f"{P}/footprint", point_set((0, 0), (0.0001, 0), (0.0001, 0.1), (0, 0.1)), "edge too short"),
    (f"{P}/footprint", point_set((0, 0), (0.1, 0), (0.05, 0), (0.05, 0.1)), "self-intersects"),
    (f"{P}/footprint", [[0, 0, 0], [1, 0], [1, 1]], "2 numbers"),
    (f"{P}/footprint", circle(33), "3 to 32 vertices"),
    (f"{P}/contact_centroid", [0.5, 0], "outside the footprint hull"),
    (f"{P}/contact_centroid", [0], "needs 2 numbers"),
    (f"{P}/mass_g", 0, "mass_g out of range"),
    (f"{P}/mass_g", 10_000_001, "mass_g out of range"),
    (f"{P}/mass_g", -5, "mass_g out of range"),
    (f"{P}/mass_g", 1.5, "mass_g out of range"),
    (f"{P}/mass_g", "90", "mass_g out of range"),
    (f"{P}/extra", 1, "unexpected kit fields"),
    (f"{P}/mass_g", REMOVE, "missing field mass_g"),
    (f"{P}/sockets", REMOVE, "missing field sockets"),
    (f"{P}/proxies", REMOVE, "missing field proxies"),
    ("/parts/0/sound_id", "sound_cup", "unexpected kit fields"),
    ("/parts/0/prop", REMOVE, "unexpected kit fields"),
    (f"{P}/proxies", [], "proxies needs 1 to 8 shapes"),
    (f"{P}/proxies", [{"shape": "cone"}], "unknown proxy shape"),
    (f"{P}/proxies", [{"center": [0, 0, 0]}], "proxy needs a shape"),
    (f"{P}/proxies/0/half_extents", [0, 0.05, 0.04], "out of range"),
    (f"{P}/proxies/0/half_extents", [0.04, 0.05], "must have 3 numbers"),
    (f"{P}/proxies/0/rotation", [0, 0, 0], "unexpected kit fields"),
    (f"{P}/proxies/1/radius", -0.01, "out of range"),
    (f"{P}/proxies/1/half_height", 0, "out of range"),
    (f"{P}/proxies/2/points", hull_points(33), "hull needs 4 to 32 points"),
    (f"{P}/proxies/2/points", hull_points(3), "hull needs 4 to 32 points"),
    (f"{P}/proxies/2/points", [[0, 0, 0], [1, 0, 0], [0, 1, 0], [1, 1, 0]], "hull is degenerate"),
    (f"{P}/proxies/2/points", [[0, 0, 0], [0, 0, 0], [0, 1, 0], [0, 0, 1]], "duplicate points"),
    (f"{P}/sockets/0/name", "Grip", "invalid name"),
    (f"{P}/sockets/0/axes/1", [0, 0, 1], "not orthogonal"),
    (f"{P}/sockets", many_sockets(), "too many sockets"),
    (f"{P}/fracture", "missing.glb", "unresolved fracture GLB"),
    (f"{P}/fracture", "near.glb", "fracture GLB is also a LOD"),
    (f"{P}/fracture", REMOVE, "unused GLB"),
    (f"{P}/container", [1], "container must be an object"),
    (f"{P}/morph", 1, "morph must be a boolean"),
    (f"{P}/container", {"blob": "x" * 17000}, "container too large"),
    ("/bundle", {"index": 0, "count": 0}, "invalid bundle record"),
    ("/bundle", {"index": 2, "count": 2}, "invalid bundle record"),
    ("/bundle", {"index": 0, "count": 17}, "invalid bundle record"),
]


class ShippedFixtureTests(unittest.TestCase):
    def setUp(self) -> None:
        self.materials = set(pm.load_registry(ROOT / "data" / "common" / "physical_materials.json"))

    def test_prop_fixture_validates(self) -> None:
        summary = ak.load_manifest(prop_manifest(), materials=self.materials)
        self.assertEqual(summary["schema"], 2)
        self.assertEqual(list(summary["parts"]), ["tin_cup"])

    def test_prop_variation(self) -> None:
        manifest = prop_manifest()
        prop = manifest["parts"][0]["prop"]
        for ranges in ({}, {"dirt": 0}, {"tint": 0.25, "dirt": 1, "edge_wear": 0.5}):
            prop["variation"] = ranges
            ak.load_manifest(manifest, materials=self.materials)
        for invalid in (math.nan, math.inf, -math.inf):
            prop["variation"] = {"tint": invalid}
            with self.assertRaisesRegex(ak.KitError, "tint out of range"):
                ak.load_manifest(manifest, materials=self.materials)

    def test_version_one_kit_validates_unchanged(self) -> None:
        manifest = json.loads(ATLAS_KIT.read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], ak.SCHEMA_V1)
        summary = ak.load_manifest(manifest)
        self.assertEqual(summary["schema"], 1)
        self.assertEqual(len(summary["parts"]), 14)

    def test_version_one_is_closed_to_props_and_bundles(self) -> None:
        manifest = prop_manifest()
        del manifest["fracture_sidecars"]
        manifest["schema"] = ak.SCHEMA_V1
        with self.assertRaisesRegex(ak.KitError, "missing field sound_id"):
            ak.load_manifest(manifest, materials=self.materials)
        v1 = json.loads(ATLAS_KIT.read_text(encoding="utf-8"))
        v1["bundle"] = {"index": 0, "count": 1}
        with self.assertRaisesRegex(ak.KitError, "unexpected kit fields"):
            ak.load_manifest(v1)
        v1 = json.loads(ATLAS_KIT.read_text(encoding="utf-8"))
        v1["parts"][0]["kind"] = "prop"
        with self.assertRaisesRegex(ak.KitError, "unknown part kind"):
            ak.load_manifest(v1)

    def test_unknown_schema_is_refused(self) -> None:
        manifest = prop_manifest()
        manifest["schema"] = "luminumbra.asset_kit.v3"
        with self.assertRaisesRegex(ak.KitError, "unexpected kit fields|unsupported kit schema"):
            ak.load_manifest(manifest, materials=self.materials)

    def test_props_need_a_registry(self) -> None:
        with self.assertRaisesRegex(ak.KitError, "prop parts need a physical material registry"):
            ak.load_manifest(prop_manifest())

    def test_l_shaped_footprint_with_centroid_in_hull_is_accepted(self) -> None:
        manifest = prop_manifest()
        prop = manifest["parts"][0]["prop"]
        prop["footprint"] = point_set((0, 0), (0.2, 0), (0.2, 0.05), (0.05, 0.05), (0.05, 0.2), (0, 0.2))
        prop["contact_centroid"] = [0.08, 0.08]
        ak.load_manifest(manifest, materials=self.materials)

    def test_caps_are_inclusive(self) -> None:
        manifest = prop_manifest()
        prop = manifest["parts"][0]["prop"]
        prop["proxies"] = [prop["proxies"][0]] * 8
        ak.load_manifest(manifest, materials=self.materials)
        manifest = prop_manifest()
        manifest["parts"][0]["prop"]["proxies"][2]["points"] = hull_points(32)
        ak.load_manifest(manifest, materials=self.materials)

    def test_optional_fields_may_be_absent(self) -> None:
        manifest = prop_manifest()
        prop = manifest["parts"][0]["prop"]
        del prop["container"], prop["material_slots"]
        ak.load_manifest(manifest, materials=self.materials)
        prop["morph"] = True
        ak.load_manifest(manifest, materials=self.materials)


class DetailTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.doc = prop_manifest()
        self.part = self.doc["parts"][0]
        self.part["prop"].pop("fracture")
        del self.doc["fracture_sidecars"]
        self.part["lods"] = []
        self.doc["glbs"] = {}
        self.glbs = {}

    def test_body_tags_require_a_complete_chain_without_library_bindings(self):
        doc, data = make_document(skinned=True)
        doc["asset"]["extras"] = {"body_role": "player"}
        doc["meshes"][0]["extras"] = {"body_lod": 0}
        path = self.root / "body.glb"
        write_glb(path, doc, data)
        self.part["lods"].append({"level": 0, "glb": path.name})
        with self.assertRaisesRegex(ak.KitError, "skin.lod.chain"):
            ak.check_library_parts([self.part], {path.name: path.read_bytes()}, None, False)

    def level(self, level, triangles, edge=None, instances=1):
        doc, data = make_document(skinned=False)
        data = data[:-6] + data[-6:] * triangles
        doc["bufferViews"][3]["byteLength"] = triangles * 6
        doc["accessors"][3]["count"] = triangles * 3
        # The last instance belongs to another scene.
        doc["nodes"] = [{"mesh": 0}] * (instances + 1)
        doc["scenes"] = [{"nodes": list(range(instances))}, {"nodes": [instances]}]
        if edge:
            doc["materials"] = [surface()]
            doc["meshes"][0]["primitives"][0]["material"] = 0
            width = edge if edge == 4096 else 1
            doc, data = texture((doc, data), "baseColorTexture", [(120, 120, 120)] * width,
                                repeats=edge)
        name = f"level{level}.glb"
        write_glb(self.root / name, doc, data)
        self.glbs[name] = (self.root / name).read_bytes()
        self.doc["glbs"][name] = ak.sha256_hex(self.glbs[name])
        if level == len(self.part["lods"]):
            self.part["lods"].append(dict(level=level, glb=name))

    def check(self, reason=None):
        if CHECKER:
            raw = json.dumps(self.doc, sort_keys=True, separators=(",", ":")).encode()
            (self.root / "manifest.json").write_bytes(raw)
            result = subprocess.run([CHECKER, "--admit", self.root, ak.sha256_hex(raw)],
                                    text=True, capture_output=True)
            self.assertEqual(result.returncode, int(reason is not None), result.stderr)
            self.assertEqual(result.stderr.strip(), reason or "")
        try:
            ak.load_manifest(self.doc, self.glbs, {"steel", "wood_dry"})
        except ak.KitError as error:
            self.assertEqual(str(error), reason)
        else:
            self.assertIsNone(reason)

    def test_triangle_chains(self):
        for role, tier, limits in (
            ("placed", "default", (12000, 7200, 4200, 2400, 600)),
            ("placed", "hero", (24000, 14400, 8400, 4800, 600)),
            ("held", "default", (30000, 18000, 10500, 6000, 600)),
            ("held", "hero", (60000, 36000, 21000, 12000, 600)),
        ):
            self.part.update(detail_role=role, detail_tier=tier)
            for level, cap in enumerate(limits):
                self.level(level, cap // 2, instances=2)
            for level, cap in enumerate(limits):
                with self.subTest(role=role, tier=tier, level=level):
                    self.check()
                    self.level(level, cap + 1)
                    self.check(f"triangle budget exceeded tin_cup LOD{level} limit {cap}")
                    self.level(level, cap // 2, instances=2)

    def test_defaults_and_shared_files(self):
        self.level(0, 6001, instances=2)
        self.check("triangle budget exceeded tin_cup LOD0 limit 12000")
        self.level(0, 12001)
        self.check("triangle budget exceeded tin_cup LOD0 limit 12000")
        self.part["detail_role"] = "held"
        self.check()
        self.level(0, 30001)
        self.check("triangle budget exceeded tin_cup LOD0 limit 30000")
        self.part["detail_tier"] = "hero"
        self.check()
        self.doc["parts"].append(dict(self.part, id="other", detail_tier="default"))
        self.check("triangle budget exceeded other LOD0 limit 30000")

    def test_texture_edges(self):
        self.part["detail_role"] = "held"
        self.level(0, 1, 2048)
        self.check()
        for edge in (2049, 4096):
            self.level(0, 1, edge)
            self.check("texture budget exceeded tin_cup LOD0 limit 2048")
        self.part["detail_role"] = "placed"
        self.check("texture budget exceeded tin_cup LOD0 limit 4095")
        self.part.update(detail_role="held", detail_tier="hero")
        self.check()
        self.level(0, 1, 4097)
        self.check("texture budget exceeded tin_cup LOD0 limit 4096")

    def test_deviations_across_missing_levels(self):
        for level in range(3):
            self.level(level, 1)
        lods = self.part["lods"]
        lods[0]["max_deviation_m"] = 0.01
        for value in (0.01, 0.02):
            lods[2]["max_deviation_m"] = value
            self.check()
        for value in (0.001, 0, -1, True, "0.1", None):
            lods[2]["max_deviation_m"] = value
            self.check("invalid max_deviation_m tin_cup LOD2")
        for value in (math.inf, -math.inf, math.nan):
            lods[2]["max_deviation_m"] = value
            with self.assertRaisesRegex(ak.KitError, "invalid max_deviation_m"):
                ak.load_manifest(self.doc, materials={"steel", "wood_dry"})

    def test_generated_metadata_stays_out_of_source(self):
        self.level(0, 1)
        lod = self.part["lods"][0]
        lod["max_deviation_m"] = 0.005
        self.check()
        for key, value in (("generator_version", 3), ("error_ppm", 5000)):
            lod[key] = value
            self.check("unexpected kit fields")
            del lod[key]

    def test_closed_fields(self):
        self.level(0, 1)
        for key, value in (("detail_tier", "high"), ("detail_tier", True), ("detail_role", "mob")):
            self.part[key] = value
            self.check(f"invalid {key} tin_cup")
            del self.part[key]
        self.part.pop("prop")
        self.part.update(kind="surface", sound_id="stone")
        for tier in ("hero", "default"):
            self.part["detail_tier"] = tier
            self.check("unexpected kit fields")
        del self.part["detail_tier"]
        self.level(0, 1, 4096)
        self.check("texture budget exceeded tin_cup LOD0 limit 4095")
        self.part["lods"][0]["max_deviation_m"] = 0.1
        ak.load_manifest(self.doc)
        self.doc["schema"] = ak.SCHEMA_V1
        with self.assertRaisesRegex(ak.KitError, "unexpected kit fields"):
            ak.load_manifest(self.doc)


class SpeciesVariantTests(unittest.TestCase):
    @staticmethod
    def kit(count):
        manifest = ak.read_manifest(ATLAS_KIT)
        manifest["schema"] = ak.SCHEMA_V2
        names = ["oak"] + [f"oak_{i}" for i in range(1, count)]
        manifest["species_variants"] = {"oak": names}
        manifest["parts"] = [
            {"id": name, "kind": "scatter", "sound_id": f"sound_{name}",
             "lods": [{"level": 0, "glb": "near.glb"}, {"level": 1, "glb": "far.glb"}]}
            for name in names
        ]
        return manifest

    def test_species_count_and_inclusive_limits(self):
        for count in (1, 2):
            with self.subTest(count=count), self.assertWarnsRegex(UserWarning, "oak.*3 to 5"):
                ak.load_manifest(self.kit(count))
            for admission in ("first-party", "official-server-list"):
                with self.assertRaisesRegex(ak.KitError, "oak.*3 to 5"):
                    ak.load_manifest(self.kit(count), admission=admission)
        with self.assertRaisesRegex(ak.KitError, "oak.*1 to 5"):
            ak.load_manifest(self.kit(6))
        for count in (3, 4, 5):
            with self.subTest(count=count), warnings.catch_warnings():
                warnings.simplefilter("error")
                kit = self.kit(count)
                self.assertEqual(ak.load_manifest(kit)["species_variants"], kit["species_variants"])

    def test_legacy_warns_until_strict_admission(self):
        kit = ak.read_manifest(ATLAS_KIT)
        with self.assertWarnsRegex(UserWarning, "fern.*3 to 5"):
            self.assertEqual(ak.load_manifest(kit)["schema"], 1)
        with self.assertRaisesRegex(ak.KitError, "3 to 5"):
            ak.load_manifest(kit, strict=True)
        kit["schema"] = ak.SCHEMA_V2
        with self.assertRaisesRegex(ak.KitError, "3 to 5"):
            ak.load_manifest(kit)

    def test_unique_scatter_ownership(self):
        for replacement in ("oak", "missing", "stone", 3):
            kit = self.kit(4)
            kit["parts"].append(ak.read_manifest(ATLAS_KIT)["parts"][0])
            kit["species_variants"]["oak"][1] = replacement
            with self.subTest(replacement=replacement), self.assertRaises(ak.KitError):
                ak.load_manifest(kit)
        kit = self.kit(4)
        kit["species_variants"]["oak"].pop()
        with self.assertRaisesRegex(ak.KitError, "oak_3"):
            ak.load_manifest(kit)


class PlantGrowthTests(unittest.TestCase):
    """Use identical digests, bytes, policies and diagnostics in both admission paths."""

    stages = ("sprout", "young", "adult", "old", "dead")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.doc = SpeciesVariantTests.kit(3)
        self.doc["tree_species"] = ["oak"]
        for part in self.doc["parts"]:
            part["lods"] = [{"level": 0, "glb": "plain.glb"}]
        write_glb(self.root / "plain.glb", *make_document(skinned=False))
        self.part = self.doc["parts"][1]  # A tree variant needs no separate anchor.
        self.growth = self.part["plant_growth"] = dict(
            schema="luminumbra.plant_growth.v1", root=[0, 0, 0], up="+Y",
            texture_page="leaves", grows=True, stages=[])
        for label in self.stages:
            chain = [{"level": i, "glb": f"{label}_{i}.glb"} for i in range(5)]
            self.growth["stages"].append(dict(stage=label, lods=chain))
        self.part["lods"] = copy.deepcopy(self.growth["stages"][2]["lods"])
        self.write_stages()

    def write_stages(self):
        for row in self.growth["stages"]:
            for lod in row["lods"]:
                self.model(lod["glb"])

    def model(self, name="young_1.glb", *, edit=None, triangles=2, size=None, order=None,
              grows=None, shade=120):
        b = GlbBuilder()
        attrs = {}
        positions = [0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0]
        attrs["POSITION"] = b.accessor("f", positions, "VEC3", 5126, count=4)
        b.accessors[0].update(min=[0, 0, 0], max=[1, 1, 0])
        attrs["NORMAL"] = b.accessor("f", [0, 0, 1] * 4, "VEC3", 5126, count=4)
        attrs["TEXCOORD_0"] = b.accessor("f", [0, 0, 1, 0, 0, 1, 1, 1], "VEC2", 5126, count=4)
        attrs["_WIND"] = b.accessor("B", [0] * 8 + [255, 0, 0, 0] * 2, "VEC4", 5121,
                                    count=4, normalized=True)
        if grows is None:
            grows = self.growth["grows"]
        if grows:
            # Poison the gaps to catch readers that ignore byteOffset or byteStride.
            values = [x for value in (order or [0, 0, 0, 1]) for x in (-2, value)]
            attrs["_GROWTH_ORDER"] = b.accessor("f", values, "SCALAR", 5126, count=4)
            b.views[-1]["byteStride"] = 8
            b.accessors[-1]["byteOffset"] = 4
        indices = ([0, 1, 2, 2, 1, 3] * ((triangles + 1) // 2))[:3 * triangles]
        draw = dict(attributes=attrs, material=0,
                    indices=b.accessor("H", indices, "SCALAR", 5123, count=len(indices)))
        scale = self.stages.index(name.split("_")[0]) + 1
        doc = dict(asset={"version": "2.0", "extras": {"texture_page": "leaves"}},
                   buffers=[{}], bufferViews=b.views, accessors=b.accessors,
                   meshes=[{"primitives": [draw]}], materials=[surface()],
                   nodes=[dict(mesh=0, scale=[scale] * 3)], scenes=[{"nodes": [0]}], scene=0)
        doc, data = texture((doc, bytes(b.binary)), "baseColorTexture", [(shade,) * 3])
        if edit:
            edit(doc, draw)
        path = self.root / name
        write_glb(path, doc, data)
        if size:
            raw = path.read_bytes()
            length = struct.unpack_from("<I", raw, 12)[0]
            pad = size - len(raw)
            self.assertGreaterEqual(pad, 0)
            path.write_bytes(raw[:8] + struct.pack("<II", size, length + pad)
                             + raw[16:20 + length] + b" " * pad + raw[20 + length:])

    def compare(self, reason=None, *, warning=None, doc=None):
        manifest = self.doc if doc is None else doc
        files = {path.name: path.read_bytes() for path in self.root.glob("*.glb")}
        manifest["glbs"] = {name: ak.sha256_hex(data) for name, data in files.items()}
        raw = json.dumps(manifest, sort_keys=True, separators=(",", ":")).encode()
        (self.root / "manifest.json").write_bytes(raw)
        messages = []
        policy = "official-server-list"
        if CHECKER:
            run = subprocess.run([CHECKER, "--variety", self.root, ak.sha256_hex(raw), policy],
                                 text=True, capture_output=True)
            self.assertEqual(run.returncode, int(reason is not None), run.stderr)
            self.assertEqual(run.stderr.strip(), reason or warning or "")
        try:
            ak.load_manifest(manifest, files, admission=policy, warning_sink=messages)
        except ak.KitError as error:
            self.assertEqual(str(error), reason)
        else:
            self.assertIsNone(reason, f"accepted a broken kit: {reason}")
            self.assertEqual(messages, [warning] if warning else [])

    def test_standalone_plant_admission(self):
        if not CHECKER:
            self.skipTest("needs --checker")
        (self.root / "plain.glb").unlink()
        glbs = {p.name: ak.sha256_hex(p.read_bytes()) for p in self.root.glob("*.glb")}
        doc = dict(schema=ak.SCHEMA_V2, kit_id="garden", material_version=1, acoustic_version=1,
                   parts=[self.part], glbs=glbs, species_variants={"oak_1": ["oak_1"]})
        raw = json.dumps(doc, sort_keys=True, separators=(",", ":")).encode()
        (self.root / "manifest.json").write_bytes(raw)
        run = subprocess.run([CHECKER, "--admit", self.root, ak.sha256_hex(raw)],
                             text=True, capture_output=True)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("Admitted garden", run.stdout)

    def test_growing_and_non_growing(self):
        self.compare()
        self.growth["grows"] = False
        self.write_stages()
        self.compare()
        self.model(grows=True)
        self.compare("young_1.glb: plant.order_forbidden")

    def test_growth_order_escapes_scoped_to_stage_members(self):
        self.growth["grows"] = False
        self.write_stages()
        plain = self.root / "plain.glb"
        doc, binary = make_document(skinned=False)
        doc["asset"]["extras"] = {"otherauthor": "x"}
        write_glb(plain, doc, binary)
        plain.write_bytes(plain.read_bytes().replace(b"otherauthor", br"\u0061uthor"))
        self.compare()

        stage = self.root / "young_1.glb"
        self.model(edit=lambda model, _: model["asset"]["extras"].update(otherauthor="x"))
        stage.write_bytes(stage.read_bytes().replace(b"otherauthor", br"\u0061uthor"))
        self.compare("young_1.glb: glb.escaped_key")
        self.model(edit=lambda model, _: model["accessors"][0].update(type="otherVEC3"))
        stage.write_bytes(stage.read_bytes().replace(b"otherVEC3", br"\u0056EC3"))
        self.compare("young_1.glb: glb.escaped_value")

    def test_growth_order_forbidden_on_plain_and_shared_members(self):
        plain = self.root / "plain.glb"
        original = plain.read_bytes()
        plain.write_bytes((self.root / "sprout_0.glb").read_bytes())
        self.compare("plain.glb: plant.order_forbidden")
        plain.write_bytes(original)
        self.doc["parts"][0]["lods"][0]["glb"] = "young_1.glb"
        self.compare("young_1.glb: plant.order_forbidden")

    def _build_ktx2_plant_kit(self, ktx2_bytes):
        import meshopt_bundle as bundle
        import parts_library as parts
        from test_kit_textures import DIRECT, twin

        source = self.root / "source"
        source.mkdir()
        # All variants share a single textured LOD at each of the five stages.
        for stage in self.growth["stages"]:
            stage["lods"] = stage["lods"][:1]
            name = stage["lods"][0]["glb"]
            doc, data = parts.parse_glb_bytes((self.root / name).read_bytes())
            twin((doc, data), [ktx2_bytes], source / name, fallback=True, extension=DIRECT)
        for part in self.doc["parts"]:
            part.update(plant_growth=self.growth, lods=self.growth["stages"][2]["lods"])
        self.doc["glbs"] = {p.name: parts.file_digest(p) for p in source.glob("*.glb")}
        manifest = bundle.canonical(self.doc) + b"\n"
        (source / parts.MANIFEST).write_bytes(manifest)
        members = {p.name: bundle.identity(p) for p in source.iterdir()}
        archive = self.root / "source.zip"
        parts.pack(source, archive)
        kit = parts.Kit("oak-v1", bundle.identity(archive), members, ak.sha256_hex(manifest))
        return kit, source, archive, members

    def _assert_plant_ktx2_uses_only_explicit_processor(self, kit, source, archive, members, processor):
        import meshopt_bundle as bundle
        import parts_library as parts

        with mock.patch.dict(os.environ, PATH=path_without_asset_processor()):
            os.environ.pop("LUMINUMBRA_ASSET_PROCESSOR", None)
            # The lookup the tools use must find nothing, so only the explicit executable works.
            self.assertIsNone(shutil.which("asset_processor"))
            with self.assertRaisesRegex(ak.KitError, "material.texture"):
                parts.plant_files(self.doc, source)
            with self.assertRaisesRegex(ak.KitError, "material.texture"):
                parts.validate_parts(kit, source, None)
            with self.assertRaisesRegex(ak.KitError, "material.texture"):
                bundle.encode(kit, source, self.root / "refused.zip", processor=None)
            installed = parts.fetch(kit, self.root / "tree", self.root / "cache", offline=True,
                                    archive=archive, processor=processor)
            parts.validate_parts(kit, installed, processor)
            ak.load_manifest(self.doc, ak.read_glbs(self.doc, installed), processor=processor)
            output = self.root / "candidate.zip"
            report = bundle.encode(kit, installed, output, processor=processor)
            self.assertEqual(report["members"], members)
            # Even if the environment names a broken processor, an explicit executable wins.
            os.environ["LUMINUMBRA_ASSET_PROCESSOR"] = str(self.root / "missing_asset_processor")
            parts.validate_parts(kit, installed, processor)

    # Valid 104-byte direct BC7 KTX2 header matching the 1x1 leaf PNG fallback.
    DIRECT_KTX2 = b"\xabKTX 20\xbb\r\n\x1a\n" + struct.pack("<IIII", 146, 1, 1, 1) + bytes(76)

    def _write_decode_stub(self):
        """A real standalone executable outside PATH and the environment, and its call log."""
        tool_dir = self.root / "explicit_tool"
        tool_dir.mkdir()
        calls = tool_dir / "calls.log"
        body = (
            "import pathlib, struct, sys\n"
            "assert sys.argv[1] == '--decode-ktx2' and len(sys.argv) == 5, sys.argv\n"
            "data = pathlib.Path(sys.argv[3]).read_bytes()\n"
            "w, h = struct.unpack_from('<II', data, 20)\n"
            "pathlib.Path(sys.argv[4]).write_bytes(bytes((120, 120, 120, 255)) * (w * h))\n"
            f"with open({str(calls)!r}, 'a', encoding='utf-8') as log:\n"
            "    log.write(sys.argv[2] + '\\n')\n"
        )
        if os.name == "nt":
            script = tool_dir / "decode_stub.py"
            script.write_text(body, encoding="utf-8")
            processor = tool_dir / "decode_stub.cmd"
            processor.write_text(f'@"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
        else:
            script = tool_dir / "decode_stub.py"
            script.write_text(body, encoding="utf-8")
            processor = tool_dir / "decode_stub"
            processor.write_text(
                f'#!/bin/sh\nexec "{sys.executable}" "{script}" "$@"\n',
                encoding="utf-8",
            )
            processor.chmod(0o755)
        return processor, calls

    def test_plant_ktx2_threads_explicit_processor_standalone(self):
        # Always run without --processor.
        processor, calls = self._write_decode_stub()
        kit, source, archive, members = self._build_ktx2_plant_kit(self.DIRECT_KTX2)
        self._assert_plant_ktx2_uses_only_explicit_processor(kit, source, archive, members, processor)
        # fetch + validate_parts + load_manifest + encode + decoy-env validate_parts (5 stages each).
        self.assertEqual(calls.read_text(encoding="utf-8").splitlines(), ["color"] * 25)

    def test_command_lines_take_the_explicit_processor(self):
        import contextlib
        import io
        import validate_glb

        processor, calls = self._write_decode_stub()
        _, source, _, _ = self._build_ktx2_plant_kit(self.DIRECT_KTX2)
        manifest = [str(source / "manifest.json"), "--glb-dir", str(source)]
        glb = str(source / self.growth["stages"][0]["lods"][0]["glb"])

        def run(main, arguments):
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = main(arguments)
            return code, out.getvalue(), err.getvalue()

        with mock.patch.dict(os.environ, PATH=path_without_asset_processor()):
            os.environ.pop("LUMINUMBRA_ASSET_PROCESSOR", None)
            self.assertIsNone(shutil.which("asset_processor"))
            code, _, error = run(ak.main, manifest)
            self.assertEqual(code, 1)
            self.assertIn("material.texture", error)
            code, output, error = run(ak.main, [*manifest, "--processor", str(processor)])
            self.assertEqual((code, output.strip(), error), (0, "valid", ""))

            def rules(arguments):
                _, output, _ = run(validate_glb.main, ["--profile", "kit", *arguments, glb])
                return {finding["rule_id"] for finding in json.loads(output)["findings"]}

            # The growth attribute belongs to the plant profile; only the texture rule matters here.
            self.assertIn("material.texture", rules([]))
            self.assertNotIn("material.texture", rules(["--processor", str(processor)]))
        self.assertTrue(calls.read_text(encoding="utf-8").splitlines())

    def test_plant_ktx2_uses_only_the_explicit_processor(self):
        if PROCESSOR is None:
            self.skipTest("requires --processor")
        import parts_library as parts

        png = self.root / "leaf.png"
        encoded = png.with_suffix(".ktx2")
        first = self.growth["stages"][0]["lods"][0]["glb"]
        doc, data = parts.parse_glb_bytes((self.root / first).read_bytes())
        view = doc["bufferViews"][doc["images"][0]["bufferView"]]
        start = view.get("byteOffset", 0)
        png.write_bytes(data[start:start + view["byteLength"]])
        subprocess.run([PROCESSOR, "--encode-ktx2", "color", png, encoded], check=True)
        kit, source, archive, members = self._build_ktx2_plant_kit(encoded.read_bytes())
        self._assert_plant_ktx2_uses_only_explicit_processor(kit, source, archive, members, PROCESSOR)

    def test_mixed_plant_bundle_preserves_all_stages_through_admission(self):
        import meshopt_bundle as bundle
        import parts_library as parts

        # Two variants share the swaying stages. The third uses growth order.
        sway = copy.deepcopy(self.growth)
        sway["grows"] = False
        for stage in sway["stages"]:
            for lod in stage["lods"]:
                lod["glb"] = f"{stage['stage']}_sway_{lod['level']}.glb"
                self.model(lod["glb"], grows=False)
        for index in (0, 2):
            self.doc["parts"][index].update(plant_growth=sway, lods=sway["stages"][2]["lods"])
        (self.root / "plain.glb").unlink()
        self.doc["glbs"] = {p.name: parts.file_digest(p) for p in self.root.glob("*.glb")}
        manifest = bundle.canonical(self.doc)
        (self.root / parts.MANIFEST).write_bytes(manifest)
        members = {p.name: bundle.identity(p) for p in self.root.iterdir()}
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            archive = work / "source.zip"
            parts.pack(self.root, archive)
            kit = parts.Kit("oak-v1", bundle.identity(archive), members, ak.sha256_hex(manifest))
            source = parts.fetch(kit, work / "tree", work / "cache", offline=True, archive=archive)
            output = work / "candidate.zip"
            report = bundle.encode(kit, source, output, processor=None)
            tree = work / "readback"
            parts.extract(output, tree, report["members"])
            encoded = ak.read_manifest(tree / parts.MANIFEST)
            self.assertEqual(encoded, self.doc)
            ak.load_manifest(encoded, ak.read_glbs(encoded, tree), admission="official-server-list")
            check = subprocess.run([sys.executable, "-I", "-B", ROOT / "tools/blender/kit_check.py",
                                    "--input", tree, "--offline", "--admission",
                                    "official-server-list"], text=True, capture_output=True)
            self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
            if CHECKER:
                subprocess.run([CHECKER, "--variety", tree, kit.world_content_sha256,
                                "official-server-list"], check=True)
            self.model("young_sway_1.glb", grows=True)
            with self.assertRaisesRegex(ak.KitError, "plant.order_forbidden"):
                parts.validate_parts(kit, self.root, None)

    def test_manifest(self):
        path = "/parts/1/plant_growth"
        for field, value, reason in [
            ("/schema", "other", "invalid plant_growth schema"),
            ("/root", [0, 1, 0], "plant root out of range"),
            ("/root", [0, False, 0], "plant root must be a number"),
            ("/up", "+Z", "invalid plant up"),
            ("/texture_page", "bad page", "invalid texture_page"),
            ("/grows", 1, "grows must be a boolean"),
            ("/grows", REMOVE, "unexpected kit fields"),
            ("/extra", 0, "unexpected kit fields"),
            ("/stages", self.growth["stages"][:-1], "expected five plant stages"),
            ("/stages/1/stage", "old", "expected plant stage young"),
            ("/stages/1/other", 0, "unexpected kit fields"),
            ("/stages/1/lods/4", REMOVE, "plant LOD count mismatch young"),
            ("/stages/1/lods", [], "invalid LOD count oak_1 young"),
            ("/stages/1/lods/1/level", 2, "non-contiguous LOD oak_1 young"),
            ("/stages/1/lods/1/glb", "missing.glb", "unresolved GLB missing.glb"),
            ("/stages/1/lods/1/glb", "young_0.glb", "repeated LOD file oak_1 young"),
            ("/stages/1/lods/1/glb", "sprout_0.glb", "repeated plant GLB young"),
            ("/stages/1/lods/1/max_deviation_m", -1, "invalid max_deviation_m oak_1 young LOD1"),
            ("/stages/1/lods/1/sound_id", "x", "per-LOD sound change oak_1 young"),
            ("/stages/2/lods/0/glb", "plain.glb", "adult LOD mismatch"),
            ("/stages/2/lods/1/max_deviation_m", 2, "adult LOD mismatch"),
        ]:
            with self.subTest(field=field, reason=reason):
                doc = copy.deepcopy(self.doc)
                pointer_set(doc, path + field, value)
                self.compare(reason, doc=doc)
        self.part["kind"] = "surface"
        self.compare("plant_growth requires scatter")

    def test_static_geometry_and_page(self):
        for edit, reason in [
            (lambda d, p: d.update(skins=[{"joints": [0]}]), "plant.skin"),
            (lambda d, p: d["nodes"][0].update(skin=0), "plant.skin"),
            (lambda d, p: p["attributes"].update(JOINTS_0=3), "plant.skin"),
            (lambda d, p: p["attributes"].update(WEIGHTS_0=3), "plant.skin"),
            (lambda d, p: p.update(targets=[{"POSITION": 0}]), "primitive.morph_targets"),
            (lambda d, p: d["meshes"][0].update(weights=[0]), "plant.morph"),
            (lambda d, p: d.update(animations=[{}]), "animation.static"),
            (lambda d, p: d["nodes"][0].update(translation=[1, 0, 0]), "plant.root"),
            (lambda d, p: d["nodes"][0].update(rotation=[1, 0, 0, 0]), "plant.up"),
            (lambda d, p: d["asset"]["extras"].update(texture_page="other"),
             "plant.texture_page"),
            (lambda d, p: p["attributes"].update(_EXTRA=3), "attribute.custom"),
            (lambda d, p: p["attributes"].pop("_WIND"), "attribute.wind_missing"),
            (lambda d, p: d["accessors"][3].update(type="VEC3"), "accessor.format"),
            (lambda d, p: d["accessors"][3].update(componentType=5120), "accessor.format"),
            (lambda d, p: d["accessors"][3].update(normalized=False), "attribute.wind_normalized"),
            (lambda d, p: d["accessors"][3].update(count=3), "attribute.count"),
        ]:
            with self.subTest(reason=reason):
                self.model(edit=edit)
                self.compare("young_1.glb: " + reason)
        self.model(edit=lambda d, p: d["materials"][0].update(name="other"))
        self.compare("plant material slots mismatch oak_1 young LOD1")
        self.model(shade=125)
        self.compare("plant texture page mismatch oak_1 young LOD1")

    def test_growth_accessors(self):
        for change, reason in [
            ({"type": "VEC2"}, "plant.order_format"),
            ({"type": 1}, "plant.order_format"),
            ({"componentType": 5125}, "plant.order_format"),
            ({"componentType": 5126.0}, "plant.order_format"),
            ({"normalized": True}, "plant.order_normalized"),
            ({"normalized": 0}, "plant.order_normalized"),
            ({"count": 3}, "plant.order_count"),
            ({"count": True}, "plant.order_count"),
            ({"byteOffset": 8}, "accessor.data"),
            ({"sparse": {}}, "accessor.sparse"),
        ]:
            with self.subTest(change=change):
                self.model(edit=lambda d, p: d["accessors"][4].update(change))
                self.compare("young_1.glb: " + reason)
        for bad in (-0.01, 1.01, math.inf, -math.inf, math.nan):
            with self.subTest(value=bad):
                self.model(order=[0, 0, 0, bad])
                self.compare("young_1.glb: plant.order_range")
        self.model(grows=False)
        self.compare("young_1.glb: plant.order_missing")
        for attr, reason in [("_WIND", "attribute.wind_missing"),
                             ("_GROWTH_ORDER", "plant.order_missing")]:
            def missing(doc, draw):
                second = copy.deepcopy(draw)
                second["attributes"].pop(attr)
                doc["meshes"][0]["primitives"].append(second)

            with self.subTest(attribute=attr):
                self.model(edit=missing)
                self.compare("young_1.glb: " + reason)

    def test_scale_fit_and_empty_initial_model_are_only_advice(self):
        warning = "plant initial bounds differ by over 25% oak_1 dead LOD3"
        for width, expected in [(5, None), (5.01, warning)]:
            # Against a square, 5 by 3 just fits at the two opposite 25% limits.
            self.model("dead_3.glb", edit=lambda d, p: d["nodes"][0].update(scale=[width, 3, 1]))
            self.compare(warning=expected)
        self.model("dead_3.glb", order=[0.1, 0.2, 0.5, 1])
        self.compare(warning=warning)

    def test_offline_checker_distinguishes_advice_from_refusal(self):
        command = [sys.executable, "-I", "-B", ROOT / "tools/blender/kit_check.py",
                   "--input", self.root, "--admission", "first-party", "--strict"]
        warning = "plant initial bounds differ by over 25% oak_1 dead LOD0"
        self.model("dead_0.glb", order=[0, 0, 1, 1])
        self.compare(warning=warning)
        run = subprocess.run(command, text=True, capture_output=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(json.loads(run.stdout)["warnings"], [warning])
        self.model("dead_0.glb", order=[0, 0, 0, 2])
        reason = "dead_0.glb: plant.order_range"
        self.compare(reason)
        run = subprocess.run(command, text=True, capture_output=True)
        self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
        self.assertEqual(json.loads(run.stdout)["findings"][0]["rule_id"], "plant.order_range")

    def test_zero_subset_and_finished_predecessor(self):
        # The finished quad spans both axes. Its two initial vertices form a flat line.
        self.model("adult_2.glb", order=[0, 0, 0.1, 1])
        self.compare(warning="plant initial bounds differ by over 25% oak_1 adult LOD2")

    def test_selected_instances_and_child_transforms(self):
        def instances(doc, draw):
            doc["nodes"] = [dict(children=[1, 2]), dict(mesh=0), dict(mesh=0), dict(mesh=0)]
            doc["scenes"].append(dict(nodes=[3]))

        self.model("sprout_0.glb", triangles=600, edit=instances)
        self.compare()
        self.model("sprout_0.glb", triangles=601, edit=instances)
        self.compare("triangle budget exceeded oak_1 sprout LOD0 limit 1200")
        self.model("sprout_0.glb")

        def stretch(doc, draw):
            doc["nodes"] = [dict(children=[1]), dict(mesh=0, scale=[2, 1, 1])]

        self.model("dead_0.glb", edit=stretch)
        self.compare(warning="plant initial bounds differ by over 25% oak_1 dead LOD0")

    def test_closeup_declarations(self):
        stages = self.growth["stages"]
        for index, updates, reason in [
            (0, dict(closeup_triangles=20000, closeup_reason="detail"),
             "closeup requires adult or old"),
            (2, dict(closeup_triangles=20001, closeup_reason="detail"),
             "invalid closeup_triangles"),
            (2, dict(closeup_triangles=True, closeup_reason="detail"),
             "invalid closeup_triangles"),
            (2, dict(closeup_reason="detail"), "invalid closeup_triangles"),
            (3, dict(closeup_triangles=20000), "invalid closeup_reason"),
            (3, dict(closeup_triangles=20000, closeup_reason="  "), "invalid closeup_reason"),
        ]:
            with self.subTest(updates=updates):
                doc = copy.deepcopy(self.doc)
                doc["parts"][1]["plant_growth"]["stages"][index].update(updates)
                self.compare(reason, doc=doc)
        stages[2].update(closeup_triangles=20000, closeup_reason="Visible leaf edges")
        self.doc["tree_species"] = []
        self.compare("closeup requires tree_species")
        del self.doc["tree_species"]
        self.compare("closeup requires tree_species")

    def test_budgets_and_tree_exceptions(self):
        for index, (cap, mib) in enumerate([(1200, 1), (4000, 2), (12000, 4), (10000, 4),
                                            (6000, 3)]):
            label = self.stages[index]
            name = f"{label}_0.glb"
            with self.subTest(stage=label):
                self.model(name, triangles=cap)
                self.compare()
                self.model(name, triangles=cap + 1)
                self.compare(f"triangle budget exceeded oak_1 {label} LOD0 limit {cap}")
                self.model(name, size=(mib << 20) + 4)
                self.compare(f"byte budget exceeded oak_1 {label} LOD0 limit {mib << 20}")
                self.model(name)
        for index, cap in [(2, 20000), (3, 18000)]:
            label = self.stages[index]
            self.growth["stages"][index].update(
                closeup_triangles=cap, closeup_reason="Forks visible from below")
            name = f"{label}_0.glb"
            self.model(name, triangles=cap, size=6 << 20)
            self.compare()
            self.model(name, triangles=cap + 1)
            self.compare(f"triangle budget exceeded oak_1 {label} LOD0 limit {cap}")
            self.model(name, size=(6 << 20) + 4)
            self.compare(f"byte budget exceeded oak_1 {label} LOD0 limit {6 << 20}")
            self.model(name)
        for label, caps in [("sprout", [720, 420, 240, 600]), ("adult", [7200, 4200, 2400, 600]),
                            ("old", [6000, 3500, 2000, 600])]:
            for level, cap in enumerate(caps, 1):
                with self.subTest(stage=label, level=level):
                    name = f"{label}_{level}.glb"
                    self.model(name, triangles=cap + 1)
                    self.compare(f"triangle budget exceeded oak_1 {label} LOD{level} limit {cap}")
                    self.model(name)


class VarietyAdmissionTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / "kit"
        self.root.mkdir()
        self.doc = SpeciesVariantTests.kit(3)
        self.doc["parts"] = [
            dict(self.doc["parts"][0], id=name, sound_id=f"sound_{name}", kind="surface")
            for name in ("rock", "pebble", "sand", "soil", "stone")
        ]
        del self.doc["species_variants"]
        for name in self.doc["glbs"]:
            write_glb(self.root / name, *make_document(skinned=False))
        self.sidecar = ak.read_manifest(FIXTURES / "variation_sets.json")
        self.sidecar["sets"] = self.sidecar["sets"][:1]
        self.row = self.sidecar["sets"][0]
        self.row.update(
            id="rocks", pool=[dict(part="rock", weight=8), dict(part="pebble", weight=2)]
        )
        self.sidecar["bindings"] = {"cover": {"forest": "rocks"}}
        self.library = None
        self.library_args = []

    def compare(self, expected):
        glbs = {name: (self.root / name).read_bytes() for name in self.doc["glbs"]}
        self.doc["glbs"] = {name: ak.sha256_hex(data) for name, data in glbs.items()}
        raw = json.dumps(self.doc, sort_keys=True, separators=(",", ":")).encode()
        (self.root / "manifest.json").write_bytes(raw)
        if self.sidecar:
            path = self.root / "variation_sets.json"
            path.write_text(json.dumps(self.sidecar), encoding="utf-8")
        for policy in ("mod", "first-party", "official-server-list"):
            with self.subTest(policy=policy, expected=expected):
                failed = bool(expected) and policy != "mod"
                messages = []
                try:
                    kit = ak.load_manifest(self.doc, glbs, library=self.library, admission=policy,
                                           warning_sink=messages)
                    if self.sidecar:
                        ak.load_variation_sets(kit, json.dumps(self.sidecar), warning_sink=messages)
                except ak.KitError as error:
                    self.assertTrue(failed, error)
                    messages = str(error).splitlines()
                else:
                    self.assertFalse(failed, "accepted a kit with blocking variety findings")
                self.assertEqual(messages, expected)
                if CHECKER:
                    command = [CHECKER, "--variety", self.root, ak.sha256_hex(raw), policy]
                    result = subprocess.run(command + self.library_args, text=True,
                                            capture_output=True)
                    self.assertEqual(result.returncode, int(failed), result.stderr)
                    self.assertEqual(result.stderr.splitlines(), messages)

    def test_rock_weight_and_inclusive_limit(self):
        self.compare(["pool rocks part rock exceeds 60% of total weight (about 80%)"])
        command = [sys.executable, "-I", "-B", HERE / "asset_kit.py", self.root / "manifest.json",
                   "--glb-dir", self.root, "--admission", "first-party"]
        result = subprocess.run(command, text=True, capture_output=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("about 80%", result.stderr)
        self.row["pool"][0]["weight"] = 3
        self.compare([])
        result = subprocess.run(command, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.row["pool"][0]["weight"] = 3.01
        self.compare(["pool rocks part rock exceeds 60% of total weight"])

    def test_each_short_binding_and_shared_weight_finding(self):
        self.sidecar["bindings"].update(canopy={"oak": "rocks"},
                                        vignette_slots={"river": "rocks", "bank": "rocks"})
        self.row["pool"].pop()
        expected = [
            "cover forest needs at least 2 positive weights",
            "canopy oak needs at least 3 positive weights",
            "vignette_slots bank needs at least 2 positive weights",
            "vignette_slots river needs at least 2 positive weights",
            "pool rocks part rock exceeds 60% of total weight (about 100%)",
        ]
        self.compare(expected)
        self.row["pool"].append(dict(part="pebble", weight=0))
        self.compare(expected)
        self.row["pool"][1]["weight"] = 8
        self.compare(["canopy oak needs at least 3 positive weights"])
        self.row["pool"].append(dict(part="sand", weight=8))
        self.compare([])

    def test_tree_species(self):
        self.sidecar = None
        self.doc = SpeciesVariantTests.kit(2)
        self.doc["tree_species"] = ["oak"]
        self.compare(["species oak needs 3 to 5 variants, found 2"])

    def test_non_tree_scatter(self):
        self.sidecar = None
        for count in (1, 2):
            self.doc = SpeciesVariantTests.kit(count)
            self.doc["tree_species"] = []
            self.compare(["scatter oak needs at least 2 variants"] if count == 1 else [])
        for invalid in (["missing"], ["oak", "oak"], "oak"):
            self.doc["tree_species"] = invalid
            with self.assertRaisesRegex(ak.KitError, "invalid tree_species"):
                ak.load_manifest(self.doc)

    def test_library_sharing_counts_parts_across_lods_and_strips(self):
        import make_matlib_seed
        import matlib
        import test_matlib

        self.sidecar = None
        directory = self.root.parent / "library"
        make_matlib_seed.generate(directory)
        path = directory / "matlib.json"
        doc = ak.read_manifest(path)
        for amplitude in (0, 0.06):
            doc["materials"][1]["macro_amplitude"] = amplitude
            path.write_text(json.dumps(doc), encoding="utf-8")
            pin = ak.sha256_hex(path.read_bytes())
            self.library = pin, matlib.load(directory, pin, test_matlib.REGISTRY)[1]
            self.library_args = [directory, pin]
            rows = [test_matlib.surface(pin, "wood_trim", strip=strip)
                    for strip in ("rail", "bead")]
            for name in self.doc["glbs"]:
                test_matlib.write_part(self.root / name, rows)
            last = self.doc["parts"].pop()
            self.compare([])
            self.doc["parts"].append(last)
            reason = "material wood_trim shared by 5 parts needs macro tint"
            self.compare([] if amplitude else [reason])
            glbs = {name: (self.root / name).read_bytes() for name in self.doc["glbs"]}
            parts = self.doc["parts"]
            bundles = [
                ak.load_manifest(dict(self.doc, parts=group, bundle=dict(index=i, count=2)),
                                 glbs, library=self.library, admission="first-party")
                for i, group in enumerate((parts[:2], parts[2:]))
            ]
            if amplitude:
                self.assertEqual(len(ak.merge_bundles(bundles)["parts"]), 5)
            else:
                with self.assertRaisesRegex(ak.KitError, "wood_trim shared by 5 parts"):
                    ak.merge_bundles(bundles)


class VariationSetTests(unittest.TestCase):
    def setUp(self) -> None:
        self.kit = ak.load_manifest(json.loads(ATLAS_KIT.read_text(encoding="utf-8")))
        self.document = (FIXTURES / "variation_sets.json").read_text(encoding="utf-8")
        self.cases = json.loads((FIXTURES / "variation_cases.json").read_text(encoding="utf-8"))

    def test_shared_pool_and_seed_vectors(self) -> None:
        variations = ak.load_variation_sets(self.kit, self.document)
        pool = variations["cover"]["fern"]
        for group, key in (("canopy", "fixture_oak"), ("vignette_slots", "bank_edge"),
                           ("loot", "forage"), ("soundscape", "forest")):
            self.assertIs(variations[group][key], pool)
        self.assertEqual(pool, json.loads(self.document)["sets"][0])
        for seed, part in self.cases["picks"]:
            self.assertEqual(ak.select_variation(pool, seed), part)
            self.assertEqual(ak.select_variation(variations["loot"]["special"], seed), "fern")

    def test_matches_engine_refusals_exactly(self) -> None:
        def refuses(text, reason):
            with self.assertRaises(ak.KitError) as caught:
                ak.load_variation_sets(self.kit, text)
            self.assertEqual(str(caught.exception), reason)

        for pointer, value, reason in self.cases["refusals"]:
            with self.subTest(pointer=pointer, value=value):
                data = json.loads(self.document)
                pointer_set(data, pointer, value)
                refuses(json.dumps(data), reason)
        for raw in self.cases["raw_weights"]:
            refuses(self.document.replace("0.5", raw, 1), "invalid variation JSON")
        refuses('{"sets":[],"sets":[]}', "duplicate JSON key sets")

    def test_cli_checks_the_sidecar_against_the_admitted_kit(self) -> None:
        result = subprocess.run(
            [sys.executable, "-B", str(HERE / "asset_kit.py"), str(ATLAS_KIT),
             "--variations", str(FIXTURES / "variation_sets.json")],
            capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)


class SchemaTests(unittest.TestCase):
    """The structural schema and the validator share one set of limits."""

    def setUp(self) -> None:
        self.schema = json.loads((ROOT / "docs/schemas/asset-kit.v2.schema.json").read_text(encoding="utf-8"))
        self.defs = self.schema["$defs"]

    def test_species_arrays_have_unique_bounded_ids(self) -> None:
        ids = self.schema["properties"]["species_variants"]["additionalProperties"]
        self.assertEqual((ids["minItems"], ids["maxItems"]), (1, 5))
        self.assertTrue(ids["uniqueItems"])
        self.assertEqual(ids["items"], {"$ref": "#/$defs/id"})

    def test_plant_growth_schema(self):
        biome = self.defs["biomePart"]
        self.assertEqual(biome["properties"]["plant_growth"], {"$ref": "#/$defs/plantGrowth"})
        self.assertNotIn("plant_growth", biome["required"])
        self.assertEqual(biome["then"]["properties"]["kind"]["const"], "scatter")
        growth = self.defs["plantGrowth"]
        self.assertFalse(growth["additionalProperties"])
        self.assertEqual(set(growth["required"]), set(growth["properties"]))
        fields = growth["properties"]
        self.assertEqual(fields["schema"]["const"], "luminumbra.plant_growth.v1")
        self.assertEqual(fields["root"]["const"], [0, 0, 0])
        self.assertEqual(fields["up"]["const"], "+Y")
        self.assertEqual(fields["grows"]["type"], "boolean")
        stages = fields["stages"]
        self.assertEqual((stages["minItems"], stages["maxItems"]), (5, 5))
        self.assertEqual([row["properties"]["stage"]["const"] for row in stages["prefixItems"]],
                         list(PlantGrowthTests.stages))
        row = self.defs["plantStage"]
        self.assertFalse(row["additionalProperties"])
        self.assertEqual(row["properties"]["closeup_triangles"]["maximum"], 20000)
        self.assertEqual(row["dependentRequired"]["closeup_triangles"], ["closeup_reason"])
        self.assertEqual(row["then"]["properties"]["stage"]["enum"], ["adult", "old"])

    def test_prop_fields_match_the_validator(self) -> None:
        prop = self.defs["prop"]
        self.assertEqual(set(prop["required"]), set(ak.PROP_KEYS))
        self.assertEqual(set(prop["properties"]), set(ak.PROP_KEYS) | set(ak.PROP_OPTIONAL))

    def test_detail_fields_are_optional_and_closed(self):
        props = self.defs["propPart"]
        biome = self.defs["biomePart"]
        for field, values in (("detail_tier", ["default", "hero"]), ("detail_role", ["placed", "held"])):
            self.assertEqual(props["properties"][field]["enum"], values)
            self.assertEqual(props["properties"][field]["default"], values[0])
            self.assertNotIn(field, props["required"])
            self.assertNotIn(field, biome["properties"])
        lods = self.defs["lods"]
        self.assertEqual(lods["maxItems"], 5)
        row = lods["items"]
        self.assertEqual(row["properties"]["level"]["maximum"], 4)
        self.assertEqual(row["properties"]["max_deviation_m"]["exclusiveMinimum"], 0)
        self.assertNotIn("max_deviation_m", row["required"])

    def test_limits_match_the_validator(self) -> None:
        prop = self.defs["prop"]["properties"]
        self.assertEqual(prop["proxies"]["maxItems"], ak.MAX_PROXIES)
        self.assertEqual(prop["sockets"]["maxItems"], ak.MAX_SOCKETS)
        self.assertEqual(prop["footprint"]["maxItems"], ak.MAX_FOOTPRINT_VERTICES)
        self.assertEqual(prop["mass_g"]["maximum"], ak.MAX_MASS_GRAMS)
        self.assertEqual(prop["material_slots"]["maxProperties"], ak.MAX_MATERIAL_SLOTS)
        variation = prop["variation"]
        self.assertFalse(variation["additionalProperties"])
        self.assertEqual(variation["properties"], {
            key: {"type": "number", "minimum": 0, "maximum": maximum, "default": 0}
            for key, maximum in ak.VARIATION_LIMITS.items()
        })
        hull = self.defs["proxy"]["oneOf"][3]["properties"]["points"]
        self.assertEqual(hull["maxItems"], ak.MAX_HULL_POINTS)
        self.assertEqual(self.schema["properties"]["bundle"]["properties"]["count"]["maximum"], ak.MAX_BUNDLES)

    def test_version_one_schema_is_untouched(self) -> None:
        v1 = json.loads((ROOT / "docs/schemas/asset-kit.v1.schema.json").read_text(encoding="utf-8"))
        self.assertEqual(v1["properties"]["parts"]["items"]["properties"]["kind"]["enum"], ["surface", "scatter"])
        self.assertEqual(v1["properties"]["schema"]["const"], ak.SCHEMA_V1)


class RefusalTests(unittest.TestCase):
    def setUp(self) -> None:
        self.materials = set(pm.load_registry(ROOT / "data" / "common" / "physical_materials.json"))

    def test_every_refusal_is_refused_with_the_loader_wording(self) -> None:
        for pointer, value, reason in REFUSALS:
            with self.subTest(pointer=pointer, reason=reason):
                manifest = prop_manifest()
                pointer_set(manifest, pointer, value if value is REMOVE else copy.deepcopy(value))
                with self.assertRaises(ak.KitError) as caught:
                    ak.load_manifest(manifest, materials=self.materials)
                self.assertIn(reason, str(caught.exception))

    def test_every_refusal_reason_is_also_pinned_by_the_engine_test(self) -> None:
        source = CPP_TEST.read_text(encoding="utf-8")
        for _, _, reason in REFUSALS:
            self.assertIn(f'"{reason}"', source, f"engine test does not pin: {reason}")

    def test_duplicate_json_keys_are_refused_before_validation(self) -> None:
        with self.assertRaises(pm.RegistryError):
            pm.strict_loads('{"schema": "a", "schema": "b"}')

    def test_fracture_sidecar_inventory_must_match_the_fragment_glb(self):
        for pins in ({}, {"other.fracture.json": "0" * 64},
                     {"synthetic_wall.fracture.json": "Z" * 64}):
            manifest = prop_manifest()
            manifest["fracture_sidecars"] = pins
            with self.subTest(pins=pins), self.assertRaisesRegex(ak.KitError, "fracture sidecar"):
                ak.load_manifest(manifest, materials=self.materials)

    def test_shared_fracture_file_is_refused(self) -> None:
        manifest = prop_manifest()
        second = copy.deepcopy(manifest["parts"][0])
        second["id"] = "tin_cup_b"
        manifest["parts"].append(second)
        with self.assertRaisesRegex(ak.KitError, "fracture GLB shared by two parts"):
            ak.load_manifest(manifest, materials=self.materials)

    def test_glb_bytes_are_checked_against_the_inventory(self) -> None:
        manifest = prop_manifest()
        glbs = {name: name.encode() for name in manifest["glbs"]}
        name = "synthetic_wall.fracture.json"
        glbs[name] = json.dumps({"schema": "luminumbra.fracture.v1",
                                 "glb_sha256": ak.sha256_hex(glbs["synthetic_wall.glb"])}).encode()
        manifest["fracture_sidecars"][name] = ak.sha256_hex(glbs[name])
        with self.assertRaisesRegex(ak.KitError, "GLB digest mismatch"):
            ak.load_manifest(manifest, glbs, self.materials)
        manifest["glbs"] = {key: ak.sha256_hex(glbs[key]) for key in manifest["glbs"]}
        ak.load_manifest(manifest, glbs, self.materials)
        glbs[name] += b" "
        with self.assertRaisesRegex(ak.KitError, "fracture sidecar digest mismatch"):
            ak.load_manifest(manifest, glbs, self.materials)
        del glbs["far.glb"]
        with self.assertRaisesRegex(ak.KitError, "GLB inventory mismatch"):
            ak.load_manifest(manifest, glbs, self.materials)


class BundleTests(unittest.TestCase):
    def setUp(self) -> None:
        self.materials = set(pm.load_registry(ROOT / "data" / "common" / "physical_materials.json"))

    def bundle(self, index: int, count: int, part: str, kit: str = "salvage_props") -> dict:
        manifest = prop_manifest()
        manifest["bundle"] = {"index": index, "count": count}
        manifest["kit_id"] = kit
        manifest["parts"][0]["id"] = part
        return ak.load_manifest(manifest, materials=self.materials)

    def refuses(self, summaries: list, reason: str) -> None:
        with self.assertRaisesRegex(ak.KitError, reason):
            ak.merge_bundles(summaries)

    def test_merges_every_bundle(self) -> None:
        merged = ak.merge_bundles([self.bundle(1, 2, "tin_cup_b"), self.bundle(0, 2, "tin_cup_a")])
        self.assertEqual(sorted(merged["parts"]), ["tin_cup_a", "tin_cup_b"])
        self.assertEqual(len(merged["glbs"]), 3)

    def test_refuses_incomplete_or_conflicting_bundles(self) -> None:
        self.refuses([], "no bundles to merge")
        self.refuses([self.bundle(0, 2, "tin_cup_a")], "bundle count mismatch")
        self.refuses([self.bundle(0, 2, "tin_cup_a"), self.bundle(0, 2, "tin_cup_b")], "duplicate bundle index")
        self.refuses([self.bundle(0, 2, "tin_cup"), self.bundle(1, 2, "tin_cup")], "duplicate part tin_cup")
        self.refuses([self.bundle(0, 2, "tin_cup_a"), self.bundle(1, 2, "tin_cup_b", "other_kit")],
                     "bundle kit_id mismatch")
        self.refuses([self.bundle(0, 2, "tin_cup_a"), self.bundle(1, 3, "tin_cup_b")], "bundle count mismatch")
        conflicting = self.bundle(1, 2, "tin_cup_b")
        conflicting["glbs"]["near.glb"] = "a" * 64
        self.refuses([self.bundle(0, 2, "tin_cup_a"), conflicting], "bundle GLB digest conflict near.glb")
        v1 = self.bundle(0, 1, "tin_cup_a")
        v1["schema"] = 1
        self.refuses([v1], "only v2 kits can be split")


class CommandLineTests(unittest.TestCase):
    def run_tool(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run([sys.executable, "-B", str(HERE / "asset_kit.py"), *args], check=False,
                              capture_output=True, text=True, encoding="utf-8")

    def test_cli_legacy_warning_and_strict_refusal(self) -> None:
        for flags, expected in (([], 0), (["--strict"], 1)):
            result = self.run_tool(str(ATLAS_KIT), *flags)
            self.assertEqual(result.returncode, expected, result.stderr)
            self.assertIn("3 to 5 variants", result.stderr)

    def test_cli_accepts_the_prop_fixture(self) -> None:
        result = self.run_tool(str(PROP_KIT), "--materials", str(ROOT / "data/common/physical_materials.json"))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_cli_refuses_props_without_registry(self) -> None:
        result = self.run_tool(str(PROP_KIT))
        self.assertEqual(result.returncode, 1)
        self.assertIn("physical material registry", result.stderr)

    def test_cli_merge_validates_every_bundle(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            paths = []
            for index, part in enumerate(("tin_cup_a", "tin_cup_b")):
                manifest = prop_manifest()
                manifest["bundle"] = {"index": index, "count": 2}
                manifest["parts"][0]["id"] = part
                path = Path(directory) / f"bundle{index}.json"
                path.write_text(json.dumps(manifest), encoding="utf-8")
                paths.append(str(path))
            materials = str(ROOT / "data/common/physical_materials.json")
            self.assertEqual(self.run_tool(*paths, "--merge", "--materials", materials).returncode, 0)
            self.assertEqual(self.run_tool(paths[0], "--merge", "--materials", materials).returncode, 1)
            self.assertEqual(self.run_tool(*paths, "--materials", materials).returncode, 1)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--checker", type=Path)
    parser.add_argument("--processor", type=Path)
    args, rest = parser.parse_known_args()
    CHECKER = args.checker
    PROCESSOR = args.processor.resolve() if args.processor else None
    unittest.main(argv=[sys.argv[0], *rest])
