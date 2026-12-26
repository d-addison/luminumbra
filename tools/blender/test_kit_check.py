"""OfflineKitParity, RigContractRoundTrip and PieceReadback on synthetic bytes."""

from __future__ import annotations

import argparse
from copy import deepcopy
from pathlib import Path
import json
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from fixtures.make_fixtures import generate, make_document, write_garden, write_glb
from kit_check import native_load, run
from kit_contract import Refusal, canonical, digest
from kit_geometry import preflight, sdk_piece
from test_part_admission import surface, texture


def frame(x=0):
    return dict(translation=[x, 0, 0], rotation=[0, 0, 0, 1])


def write(path, record):
    path.write_bytes(canonical(record))


def signature(path):
    return digest(path.read_bytes())


def carrier():
    doc, binary = make_document(skinned=False)
    doc["nodes"] = [
        dict(name="base", children=[1, 2], extras={"joint": "ignored", "marker": 0}),
        dict(name="fixed", mesh=0),
        dict(name="pivot", children=[3, 4], translation=[1, 0, 0]),
        dict(name="wheel", mesh=0),
        dict(name="handle", translation=[0.25, 0, 0]),
    ]
    return doc, binary


def morph():
    doc, binary = make_document(skinned=False)
    # Equal base positions, different endpoint deltas. LMOR must retain both.
    payload = bytearray(binary)
    struct.pack_into("<3f", payload, 12, 0, 0, 0)
    payload.extend(b"\0" * (-len(payload) % 4))
    doc["bufferViews"].append(dict(buffer=0, byteOffset=len(payload), byteLength=36))
    payload.extend(struct.pack("<9f", 0, 0, 0, 1, 0, 0, 0, 0, 0))
    doc["accessors"].append(dict(bufferView=4, componentType=5126, count=3, type="VEC3"))
    doc["meshes"][0]["primitives"][0]["targets"] = [{"POSITION": 4}, {"NORMAL": 1}]
    doc["meshes"][0]["weights"] = [0.5, 0.25]
    doc["nodes"][0]["weights"] = [1, 0]
    doc["nodes"].append(dict(name="parent", translation=[2, 0, 0], children=[0]))
    doc["scenes"][0]["nodes"] = [1]
    return doc, bytes(payload)


def example(root):
    for name, (doc, binary) in (
        ("solid", carrier()),
        ("skin", make_document(skinned=True)),
        ("bite", morph()),
    ):
        write_glb(root / (name + ".glb"), doc, binary)
    write(root / "materials.json", ["m004"])
    pieces = []
    for piece, profile in (("solid", "rigid"), ("skin", "skinned"), ("bite", "static_morph")):
        lods = [dict(level=i, glb=piece + ".glb") for i in range(4)]
        row = dict(id=piece, profile=profile, parent_role="base", surface="face", mask="plain", lods=lods)
        if piece == "bite":
            row.update(mask="texture", recipes=[dict(id="portion", weights=[1, 0])])
            for lod in lods:
                lod["target_ids"] = ["bite", "crease"]
        pieces.append(row)
    roles = [
        dict(
            role_id=key,
            parent_role=parent,
            node_by_lod=[key] * 4,
            frame=frame(x),
            mass_g=grams,
            center_m=[0, 0, 0],
            swept_bounds=[[-1] * 3, [1] * 3],
        )
        for key, parent, x, grams in (("base", None, 0, 3000), ("pivot", "base", 1, 1000))
    ]
    proxies = [
        dict(
            id=key,
            role=key,
            frame=frame(),
            query=False,
            surface="face",
            shape=dict(kind="box", size_m=[1, 1, 1]),
        )
        for key in ("base", "pivot")
    ]
    socket = dict(id="grip", role="pivot", node_by_lod=["handle"] * 4, frame=frame(0.25))
    drive = dict(mode="free", stiffness=0, damping=1, effort=5, speed=60, preload=0)
    joint = dict(
        id="crank",
        kind="revolute",
        parent_role="base",
        carrier_role="pivot",
        pivot_parent=frame(1),
        pivot_child=frame(),
        axis=[0, 1, 0],
        min=0,
        max=1,
        rest=0,
        drive=drive,
        period=None,
        filters=[],
        pawl=None,
        detents=[dict(q=1, capture=0.01, release=0.02, effort=1, click="click", stop="seat")],
    )
    contact = dict(
        id="latch",
        role="pivot",
        surface="face",
        joint="crank",
        q=1,
        point_m=[0.25, 0, 0],
        event_id="click",
        layer="stop",
        effect_id="seat",
    )
    clip = dict(
        id="turn",
        joint="crank",
        rate=[60, 1],
        frames=19,
        loop=True,
        q=[i / 8 for i in range(9)] + [1, 1] + [i / 8 for i in reversed(range(8))],
    )
    clip["sha256"] = digest(canonical(clip))
    clip["markers"] = [
        dict(
            clip_id="turn",
            marker_id="stop",
            role="pivot",
            event_id="click",
            sample=6400,
            frame=8,
            contact_id="latch",
            direction="forward",
            layer="stop",
        )
    ]
    path = dict(
        id="line",
        plane=frame(),
        drum="crank",
        wind_side="left",
        radius_m=0.05,
        ends=[dict(role="base", point_m=[x, 0, 0]) for x in (0, 4)],
        guides=[dict(role="pivot", point_m=[x, 1, 0], radius_m=0.05) for x in (1, 2, 3)],
        length_m=6,
        slack_m=0,
        load_n=500,
    )
    return dict(
        schema="luminumbra.prop_rig.v1",
        revision=1,
        kit_id="kit",
        part_id="p017",
        glbs={p.name: signature(p) for p in root.glob("*.glb")},
        mass_g=4000,
        pieces=pieces,
        surfaces=[dict(id="face", material_id="m004")],
        roles=roles,
        sockets=[socket],
        proxies=proxies,
        joints=[joint],
        paths=[path],
        couplings=[],
        contacts=[contact],
        clips=[clip],
    )


def atlas(root):
    source = HERE.parents[1] / "test/fixtures/world_content"
    runpy.run_path(str(source / "make_glbs.py"))["main"](root)
    (root / "readback.glb").unlink()
    (root / "kit.json").write_bytes((source / "atlas_kit.json").read_bytes().replace(b"\r\n", b"\n"))
    return json.loads((root / "kit.json").read_bytes())


def release(root, stage, build="a" * 64):
    atlas(stage)
    hashes = {p.name: signature(p) for p in stage.iterdir()}
    receipt = dict(schema="luminumbra.prop_receipt.v1", licence="MIT", exporter_build=build, files=hashes)
    write(stage / "receipt.json", receipt)
    shards = []
    for key, names in (("a.zip", ["kit.json", "receipt.json"]), ("b.zip", ["near.glb", "far.glb"])):
        with zipfile.ZipFile(root / key, "w") as archive:
            for name in names:
                info = zipfile.ZipInfo(name)
                info.create_system = 3
                info.external_attr = 0o100644 << 16
                archive.writestr(info, (stage / name).read_bytes())
        shards.append(
            dict(
                path=key,
                sha256=signature(root / key),
                bytes=(root / key).stat().st_size,
                expanded_bytes=sum((stage / name).stat().st_size for name in names),
            )
        )
    index = dict(
        schema="luminumbra.parts_set.v1",
        kit_id="atlas",
        version="1.0.0",
        manifest="kit.json",
        manifest_sha256=hashes["kit.json"],
        archives=shards,
    )
    write(root / "parts_set.json", index)


class OfflineKitParity(unittest.TestCase):
    native = None

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.root = self.tmp / "export"
        self.root.mkdir()

    def check(self, rule=None, *, source=None, profile="auto", pins=None, world=None, strict=False,
              admission="mod", matlib=None):
        args = argparse.Namespace(
            input=source or self.root,
            profile=profile,
            native=None,
            pins=pins,
            mode="release" if pins else "candidate",
            capabilities=False,
            world=world,
            strict=strict,
            admission=admission,
            matlib=matlib,
        )
        status, result = run(args)
        if self.native:
            args.native = self.native
            engine, report = run(args)
            self.assertEqual((status, result["findings"]), (engine, report["findings"]))
            self.assertEqual(canonical(report), canonical(result))
        self.assertEqual(status, int(rule is not None), result["findings"])
        if rule:
            self.assertEqual(result["findings"][0]["rule_id"], rule)
        else:
            self.assertGreater(result["counts"]["glbs"], 0)
        return result

    def test_species_variants(self):
        doc = atlas(self.root)
        self.assertTrue(any("fern" in warning for warning in self.check()["warnings"]))
        self.check("kit.variants", strict=True)
        doc["schema"] = "luminumbra.asset_kit.v2"
        fern = next(part for part in doc["parts"] if part["id"] == "fern")
        for count in (1, 2, 6, 4):
            names = ["fern"] + [f"fern_{i}" for i in range(1, count)]
            doc["parts"] = [dict(fern, id=name, sound_id=f"sound_{name}") for name in names]
            doc["species_variants"] = {"fern": names}
            write(self.root / "kit.json", doc)
            result = self.check("kit.variants" if count == 6 else None)
            if count < 3:
                self.assertIn("fern", result["warnings"][0])
                self.check("kit.variety", admission="first-party")

    def test_official_list_refuses_one_unbalanced_mod(self):
        doc = atlas(self.root)
        doc["schema"] = "luminumbra.asset_kit.v2"
        doc["parts"] = doc["parts"][:5]
        doc["parts"][0]["lods"].append(dict(level=1, glb="far.glb"))
        write(self.root / "kit.json", doc)
        good = self.tmp / "balanced"
        good.mkdir()
        for path in self.root.iterdir():
            (good / path.name).write_bytes(path.read_bytes())
        sidecar = json.loads((HERE.parents[1] / "test/fixtures/world_content/variation_sets.json")
                             .read_bytes())
        sidecar["sets"] = sidecar["sets"][:1]
        row = sidecar["sets"][0]
        row.update(id="rocks", pool=[dict(part="stone", weight=8), dict(part="sand", weight=2)])
        sidecar["bindings"] = {"cover": {"forest": "rocks"}}
        write(self.root / "variation_sets.json", sidecar)
        reason = "pool rocks part stone exceeds 60% of total weight (about 80%)"
        self.assertEqual(self.check()["warnings"], [reason])
        for policy in ("first-party", "official-server-list"):
            result = self.check("kit.variety", admission=policy)
            self.assertEqual(result["findings"][0]["location"]["reason"], reason)
        command = [sys.executable, "-I", "-B", HERE / "kit_check.py", "--input", good,
                   self.root, "--admission", "official-server-list"]
        result = subprocess.run(command, capture_output=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        first, second = json.loads(result.stdout)["kits"]
        self.assertEqual(first["findings"], [])
        self.assertEqual(second["findings"][0]["location"]["reason"], reason)
        row["pool"][0]["weight"] = 3
        write(self.root / "variation_sets.json", sidecar)
        result = subprocess.run(command, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout)
        sidecar["bindings"] = {"vignette_slots": {"bank": "rocks", "beach": "rocks"}}
        row["pool"].pop()
        write(self.root / "variation_sets.json", sidecar)
        result = self.check("kit.variety", admission="official-server-list")
        self.assertEqual([item["location"]["reason"] for item in result["findings"]], [
            "vignette_slots bank needs at least 2 positive weights",
            "vignette_slots beach needs at least 2 positive weights",
            "pool rocks part stone exceeds 60% of total weight (about 100%)",
        ])

    def test_packaged_library_variety(self):
        import make_matlib_seed
        import test_matlib

        library = self.tmp / "library"
        pin = make_matlib_seed.generate(library)
        options = [library, pin, test_matlib.REGISTRY]
        doc = atlas(self.root)
        doc["schema"] = "luminumbra.asset_kit.v2"
        doc["parts"] = doc["parts"][:5]
        doc["parts"][0]["lods"].append(dict(level=1, glb="far.glb"))
        test_matlib.write_part(self.root / "near.glb", [test_matlib.surface(pin)])
        doc["glbs"]["near.glb"] = signature(self.root / "near.glb")
        write(self.root / "kit.json", doc)
        report = self.check(matlib=options)
        reason = "material wood_raw shared by 5 parts needs macro tint"
        self.assertEqual(report["warnings"], [reason])
        self.copied(report, "--matlib", *options)
        self.check("kit.variety", admission="first-party", matlib=options)

    def test_legacy(self):
        doc = atlas(self.root)
        self.assertEqual(self.check()["normalized"]["manifest"], doc)
        common = HERE.parents[1] / "data/common"
        world = [
            common / "atlas_biomes.json",
            common / "atlas_content.json",
            "c7f79e0a84ea88d24f9db2980492fa20715744bec93fcfda2514d55e2be03b34",
        ]
        result = self.check(world=world)["normalized"]["world"]
        self.assertEqual((result["surface"], result["scatter"]), (36, 18))
        self.check("biome.digest", world=[*world[:2], "0" * 64])
        for path, value, rule in [
            (["schema"], "unknown", "kit.schema"),
            (["new"], 0, "kit.fields"),
            (["material_version"], 1.0, "kit.version"),
            (["acoustic_version"], True, "kit.version"),
            (["kit_id"], "bad-id", "kit.id"),
            (["parts", 1, "id"], "stone", "kit.duplicate"),
            (["parts", 1, "kind"], "placeable", "kit.kind"),
            (["parts", 1, "sound_id"], "sound_stone", "kit.sound"),
            (["parts", 5, "lods", 1, "level"], 2, "kit.level"),
            (["parts", 5, "lods", 1, "glb"], "near.glb", "kit.repeated"),
            (["parts", 5, "lods", 1, "glb"], "lost.glb", "kit.unresolved"),
            (["glbs", "../bad.glb"], "0" * 64, "kit.path"),
            (["glbs", "far.glb"], "a" * 64, "file.digest"),
            (["glbs", "extra.glb"], "a" * 64, "kit.unused"),
        ]:
            with self.subTest(rule=rule):
                broken = deepcopy(doc)
                row = broken
                for key in path[:-1]:
                    row = row[key]
                row[path[-1]] = value
                write(self.root / "kit.json", broken)
                self.check(rule)
        (self.root / "kit.json").write_bytes(b'{"schema":1,"schema":2}')
        self.check("json.invalid")
        write(self.root / "kit.json", doc)
        (self.root / "near.glb").unlink()
        self.check("file.missing")

    def test_glb_corpus(self):
        expected = {
            "missing_normal": "attribute.normal",
            "nonindexed": "primitive.indexed",
            "unsupported_extension": "extension.unsupported",
            "mixed_geometry": "geometry.mixed_static_skinned",
            "bad_weights": "skin.weights_normalized",
            "joint_out_of_range": "skin.joint_range",
            "multiple_skins": "skin.count",
            "too_many_joints": "skin.joint_limit",
        }
        for name in generate(self.root):
            with self.subTest(name=name):
                self.check(expected.get(Path(name).stem), source=self.root / name)

    def test_additional_glb_mutations(self):
        path = self.root / "mutant.glb"
        for rule in (
            "index.count",
            "image.external",
            "accessor.data",
            "extension.unsupported",
            "skin.joint_limit",
            "skin.joint_range",
            "attribute.texcoord",
            "material.slot",
            "animation.static",
        ):
            with self.subTest(rule=rule):
                doc, binary = make_document(
                    skinned=rule.startswith("skin"),
                    joints=[0, 0, 0, 2] * 3 if rule == "skin.joint_range" else None,
                )
                row = doc["meshes"][0]["primitives"][0]
                if rule == "index.count":
                    doc["accessors"][3]["count"] = 2
                if rule == "image.external":
                    doc["images"] = [{"uri": "other.png"}]
                if rule == "extension.unsupported":
                    doc["nodes"][0]["extras"] = {"extensions": {"x": {}}}
                if rule == "accessor.data":
                    doc["accessors"][1]["byteOffset"] = -4
                if rule == "attribute.texcoord":
                    row["attributes"]["TEXCOORD_1"] = row["attributes"].pop("TEXCOORD_0")
                if rule == "material.slot":
                    row["material"] = 2
                if rule == "animation.static":
                    doc["animations"] = [
                        dict(name="turn", channels=[dict(target=dict(path="rotation", node=0))])
                    ]
                if rule == "skin.joint_limit":
                    for i in range(127):
                        doc["nodes"].append(dict(name=f"helper{i}", children=[i + 2 if i else 0]))
                    doc["scenes"][0]["nodes"][0] = len(doc["nodes"]) - 1
                write_glb(path, doc, binary)
                self.check(rule, source=path)

    def test_growth_order_draw_digest(self):
        doc, binary = make_document(skinned=False)
        hashes = []
        for order in (0.25, 0.75):
            write_garden(self.root, doc, binary, order)
            result = self.check(profile="asset_kit.v2")
            draw = result["normalized"]["assets"]["adult.glb"]["draws"][0][0]
            # Three float positions, normals and UV pairs precede widened indices.
            expected = binary[:96] + struct.pack("<3I3f", 0, 1, 2, 0, order, 1)
            self.assertEqual(draw["sha256"], digest(expected))
            hashes.append(draw["sha256"])
        self.assertNotEqual(*hashes)
        write_garden(self.root, doc, binary, float("nan"))
        self.check("accessor.non_finite", profile="asset_kit.v2")

    def test_growth_order_direct_piece_range(self):
        doc, binary = make_document(skinned=False)
        for order in (-0.25, 1.25):
            with self.subTest(order=order):
                write_garden(self.root, doc, binary, order)
                data = (self.root / "adult.glb").read_bytes()
                model, payload = preflight(data)
                with self.assertRaisesRegex(Refusal, "^plant.order_range$") as error:
                    sdk_piece(model, payload, False, grows=True)
                self.assertEqual(error.exception.where["vertex"], 1)
                if self.native:
                    with self.assertRaisesRegex(Refusal, "^plant.order_range$") as error:
                        native_load(self.native, "ordinary", data)
                    self.assertEqual(error.exception.where["vertex"], 1)

    def test_growth_order_absent_escaped_metadata(self):
        path = self.root / "plain.glb"
        doc, binary = make_document(skinned=False)
        doc["asset"]["extras"] = {"otherauthor": "x"}
        write_glb(path, doc, binary)
        path.write_bytes(path.read_bytes().replace(b"otherauthor", br"\u0061uthor"))
        self.check(source=path)

    def test_PieceReadback(self):
        path = self.root / "morph.glb"
        doc, binary = morph()
        write_glb(path, doc, binary)
        self.check("primitive.morph_targets", source=path)
        report = self.check(source=path, profile="static_morph")
        result = report["normalized"]["assets"][path.name]
        self.assertEqual(result["targets"], 2)
        self.assertEqual(result["draws"][0][0]["vertices"], 3)
        self.assertEqual(result["nodes"][0]["matrix"][12], 2)
        self.assertEqual(len(result["lmor_sha256"]), 64)
        self.assertEqual(result["target_bounds"], [[[2, 0, 0], [3, 1, 0]], [[2, 0, 0], [2, 1, 0]]])
        for rule in ("morph.attributes", "morph.targets", "morph.delta", "morph.profile", "accessor.sparse"):
            with self.subTest(rule=rule):
                broken = deepcopy(doc)
                prim = broken["meshes"][0]["primitives"][0]
                if rule == "morph.attributes":
                    prim["attributes"]["COLOR_0"] = 2
                if rule == "morph.targets":
                    prim["targets"] = []
                if rule == "morph.delta":
                    broken["accessors"][4]["count"] = 2
                if rule == "morph.profile":
                    broken["animations"] = [{}]
                if rule == "accessor.sparse":
                    broken["accessors"][4]["sparse"] = {}
                write_glb(path, broken, binary)
                self.check(rule, source=path, profile="static_morph")

    def test_morph_boundaries(self):
        path = self.root / "case.glb"
        for kind, rule in (
            ("singular", "morph.profile"),
            ("collapsed", "morph.endpoint"),
            ("extra_node", "morph.profile"),
            ("rotation", None),
            ("stray_skin", "morph.profile"),
            ("weights", "morph.profile"),
            ("byte_stride", "accessor.data"),
            ("normalized", "accessor.format"),
        ):
            with self.subTest(kind=kind):
                doc, binary = morph()
                if kind == "singular":
                    doc["nodes"][1]["scale"] = [1, 0, 1]
                if kind == "collapsed":
                    binary = binary[:-36] + struct.pack("<9f", *([0, 0, -1] * 3))
                    doc["meshes"][0]["primitives"][0]["targets"][1] = {"NORMAL": 4}
                if kind == "extra_node":
                    doc["nodes"].append(dict(mesh=0))
                    doc["scenes"][0]["nodes"].append(2)
                if kind == "rotation":
                    doc["nodes"][0]["rotation"] = [0, 0.7071067811865476, 0, 0.7071067811865476]
                if kind == "stray_skin":
                    doc["nodes"][0]["skin"] = 0
                if kind == "weights":
                    doc["meshes"][0]["weights"] = [1, 2, 3]
                if kind == "byte_stride":
                    doc["bufferViews"][0]["byteStride"] = 300
                if kind == "normalized":
                    doc["accessors"][0]["normalized"] = True
                write_glb(path, doc, binary)
                self.check(rule, source=path, profile="static_morph")

    def test_RigContractRoundTrip(self):
        rig = example(self.root)
        path = self.root / "rig.json"
        write(path, rig)
        good = self.check()
        summary = good["normalized"]["rig"]
        self.assertEqual(summary["markers"], [["turn", "stop", 6400, "pivot", "seat", "click"]])
        self.assertEqual(summary["triangles"], [4] * 4)
        self.assertEqual(good["normalized"]["manifest"]["sockets"][0]["frame"]["translation"][0], 250000)
        equivalent = deepcopy(rig)
        equivalent["roles"].reverse()
        equivalent["sockets"][0]["frame"]["rotation"][3] = -1
        write(path, equivalent)
        self.assertEqual(self.check()["output_sha256"], good["output_sha256"])
        for rule in (
            "marker.sync",
            "marker.endpoint",
            "marker.missing",
            "marker.contact",
            "joint.axis",
            "joint.rest",
            "joint.limits",
            "rig.mass",
            "proxy.solids",
            "rig.pivot",
            "rig.socket",
            "morph.order",
            "morph.orphan",
            "mask.source",
            "material.id",
            "material.unresolved",
            "path.tangent",
            "clip.digest",
        ):
            with self.subTest(rule=rule):
                broken = deepcopy(rig)
                clip, joint, bite = broken["clips"][0], broken["joints"][0], broken["pieces"][2]
                marker = clip["markers"][0]
                if rule == "marker.sync":
                    marker["sample"] += 2
                if rule == "marker.endpoint":
                    clip["markers"].append(dict(marker, marker_id="again", frame=18, sample=14400))
                if rule == "marker.missing":
                    clip["markers"].clear()
                if rule == "marker.contact":
                    marker.update(sample=5600, frame=7)
                if rule == "joint.axis":
                    joint["axis"][1] = -2
                if rule == "joint.rest":
                    joint["pivot_child"] = frame(0.002)
                if rule == "joint.limits":
                    joint["min"] = 0.5
                if rule == "rig.mass":
                    broken["mass_g"] += 1
                if rule == "proxy.solids":
                    broken["proxies"].extend(dict(rig["proxies"][0], id=f"extra{i}") for i in range(7))
                if rule == "rig.pivot":
                    broken["roles"][1]["node_by_lod"][3] = "lost"
                if rule == "rig.socket":
                    broken["sockets"][0]["frame"] = frame(0.252)
                if rule == "morph.order":
                    bite["lods"][2]["target_ids"].reverse()
                if rule == "morph.orphan":
                    for lod in bite["lods"]:
                        lod["target_ids"].append("extra")
                    bite["recipes"][0]["weights"].append(0)
                if rule == "mask.source":
                    bite["mask"] = "vertex"
                if rule.startswith("material."):
                    broken["surfaces"][0]["material_id"] = "bad-id" if rule == "material.id" else "missing"
                if rule == "path.tangent":
                    broken["paths"][0]["guides"][1]["point_m"] = [1, 1, 0]
                if rule == "clip.digest":
                    clip["sha256"] = "0" * 64
                write(path, broken)
                self.check(rule)
        for rule in ("rig.basis", "rig.carrier", "rig.pivot"):
            doc, binary = carrier()
            if rule == "rig.basis":
                doc["nodes"][2]["scale"] = [1, 2, 1]
            if rule == "rig.carrier":
                doc["nodes"][2]["mesh"] = 0
            if rule == "rig.pivot":
                doc["nodes"][2]["translation"][0] += 0.002
            write_glb(self.root / "solid.glb", doc, binary)
            rig["glbs"]["solid.glb"] = signature(self.root / "solid.glb")
            write(path, rig)
            self.check(rule)
        (self.root / "materials.json").unlink()
        self.check("file.missing")

    def test_prop_detail(self):
        fixture = HERE.parents[1] / "test/fixtures/world_content/prop_kit.json"
        kit = json.loads(fixture.read_bytes())
        part = kit["parts"][0]
        part["prop"].pop("fracture")
        del kit["fracture_sidecars"]
        part.update(detail_role="held", detail_tier="hero")
        path = self.root / "manifest.json"
        write(self.root / "materials.json", ["steel", "wood_dry"])
        for lod in part["lods"]:
            lod["max_deviation_m"] = 0.005
            doc, data = make_document(skinned=False)
            doc["materials"] = [surface()]
            doc["meshes"][0]["primitives"][0]["material"] = 0
            write_glb(self.root / lod["glb"], *texture((doc, data), "baseColorTexture",
                                                       [(150, 150, 150)] * 4096))
        kit["glbs"] = {p.name: signature(p) for p in self.root.glob("*.glb")}
        write(path, kit)
        result = self.check(profile="asset_kit.v2")
        self.copied(result)
        for tier, rule in (("default", "texture budget exceeded tin_cup LOD0 limit 2048"),
                           ("bad", "invalid detail_tier tin_cup")):
            part["detail_tier"] = tier
            write(path, kit)
            self.check(rule)
        part["detail_tier"] = "hero"
        for value in (0.001, 0, -1, None, True):
            part["lods"][1]["max_deviation_m"] = value
            write(path, kit)
            self.check("invalid max_deviation_m tin_cup LOD1")
        part["lods"][1]["max_deviation_m"] = 0.01
        for token in (b"NaN", b"Infinity", b"-Infinity", b"1e999"):
            raw = canonical(kit).replace(b"0.005", token)
            path.write_bytes(raw)
            self.check("json.invalid")
            # The common delivery parser rejects these before dispatch to the native loader.
            if self.native:
                with self.assertRaisesRegex(Refusal, "^json.invalid$"):
                    native_load(self.native, "manifest", raw)

    def test_rig_texture(self):
        rig = example(self.root)
        rig["detail_role"] = "held"
        doc, data = carrier()
        doc["materials"] = [surface()]
        doc["meshes"][0]["primitives"][0]["material"] = 0
        path = self.root / "solid.glb"
        write_glb(path, *texture((doc, data), "baseColorTexture", [(150, 150, 150)] * 4096))
        rig["glbs"][path.name] = signature(path)
        write(self.root / "rig.json", rig)
        self.check("piece.texture")
        rig["detail_tier"] = "hero"
        write(self.root / "rig.json", rig)
        self.check()

    def test_rig_detail(self):
        rig = example(self.root)
        rig["pieces"][1]["lods"][0]["glb"] = "large.glb"
        for role, tier, cap in (("placed", "default", 12000), ("placed", "hero", 24000),
                                ("held", "default", 30000), ("held", "hero", 60000)):
            rig.update(detail_role=role, detail_tier=tier)
            for total in (cap, cap + 1):
                with self.subTest(role=role, tier=tier, total=total):
                    doc, data = make_document(skinned=True)
                    # Two instances of the rigid mesh and one morph draw also contribute.
                    count = total - 3
                    doc["bufferViews"][3].update(byteOffset=len(data), byteLength=6 * count)
                    doc["accessors"][3]["count"] = 3 * count
                    path = self.root / "large.glb"
                    write_glb(path, doc, data + struct.pack("<3H", 0, 1, 2) * count)
                    rig["glbs"][path.name] = signature(path)
                    write(self.root / "rig.json", rig)
                    report = self.check(None if total == cap else "piece.triangles")
                    if total == cap:
                        self.assertEqual(report["normalized"]["rig"]["triangles"], [cap, 4, 4, 4])
                    else:
                        self.assertEqual(report["findings"][0]["location"]["limit"], cap)

    def test_rig_detail_fields(self):
        rig = example(self.root)
        path = self.root / "rig.json"
        for key, value in (("detail_role", "scatter"), ("detail_tier", "high")):
            rig[key] = value
            write(path, rig)
            self.check("rig." + key)
            del rig[key]
        lods = rig["pieces"][0]["lods"]
        lods[0]["max_deviation_m"] = 0.1
        for value in (0, -1, 0.01, True, None, 0.1):
            lods[2]["max_deviation_m"] = value
            write(path, rig)
            result = self.check(None if value == 0.1 else "piece.max_deviation_m")
            if value == 0.1:
                pieces = result["normalized"]["manifest"]["pieces"]
                solid = next(piece for piece in pieces if piece["id"] == "solid")
                self.assertEqual(solid["lods"][2]["max_deviation_m"], value)

    def test_contact_clock(self):
        rig = example(self.root)
        clip = rig["clips"][0]
        marker = clip["markers"][0]
        # Exact ties, one odd quotient and one even. Hold the last
        # sample for 30 simulation ticks without a second engagement.
        for frame_index, sample in ((9, 1688), (11, 2062)):
            clip.update(
                rate=[256, 1], q=[0] * (frame_index - 8) + [i / 8 for i in range(9)] + [1] * 256, loop=False
            )
            clip["frames"] = len(clip["q"])
            clip["sha256"] = digest(
                canonical({k: v for k, v in clip.items() if k not in ("markers", "sha256")})
            )
            marker.update(frame=frame_index, sample=sample)
            write(self.root / "rig.json", rig)
            events = self.check()["normalized"]["rig"]["markers"]
            self.assertEqual([event[2] for event in events], [sample])
        clip["markers"].append(dict(marker, marker_id="tail", frame=12, sample=2250))
        write(self.root / "rig.json", rig)
        self.check("marker.contact")

    def test_release(self):
        stage = self.tmp / "stage"
        stage.mkdir()
        release(self.root, stage)
        # Reviewed independently of either admission result. Pin the fixture
        # bytes, including the set index, exporter and receipt.
        pins = self.tmp / "pins.json"
        review = dict(
            schema="luminumbra.kit_pins.v1",
            exporter_build="a" * 64,
            licence_reviewed=True,
            manifest_sha256="d306d53e2d83aec67d964603f7171be6784bb1dbe5e1390c5480e6b3514358df",
            receipt_sha256="fe8f3f13c74892231202f0a303ea0e15dce6f8e71c14e624a09cb0dc7943e379",
            set_sha256="16b02dfe668148a077a5dec0509fb045e313fa9c8cfd3004150795caa7a75055",
        )
        write(pins, review)
        self.assertFalse(self.check()["reviewed"])
        approved = self.check(pins=pins)
        self.assertTrue(approved["reviewed"])
        self.copied(approved, "--mode", "release", "--pins", str(pins))
        for key, value, rule in (
            ("licence_reviewed", False, "release.licence"),
            ("exporter_build", "b" * 64, "release.exporter"),
            ("manifest_sha256", "1" * 64, "release.manifest"),
            ("receipt_sha256", "2" * 64, "release.receipt"),
            ("set_sha256", None, "release.set"),
        ):
            write(pins, {**review, key: value})
            self.check(rule, pins=pins)
        write(pins, review)
        shard = self.root / "b.zip"
        shard.write_bytes(shard.read_bytes()[:-1] + b"!")
        bad = self.check("set.digest", pins=pins)
        self.copied(bad, "--mode", "release", "--pins", str(pins))
        shard.unlink()
        self.check("set.shard", pins=pins)
        write(pins, dict(review, set_sha256=None))
        receipt = json.loads((stage / "receipt.json").read_bytes())
        write(stage / "receipt.json", dict(receipt, exporter_build="b" * 64))
        self.check("release.exporter", pins=pins, source=stage)
        (stage / "receipt.json").unlink()
        self.check("release.receipt", pins=pins, source=stage)

    def test_dressing(self):
        rig = example(self.root)
        for key in ("joints", "sockets", "paths", "clips", "contacts"):
            rig[key] = []
        rig["pieces"] = rig["pieces"][:1]
        rig["roles"] = rig["roles"][:1]
        rig["roles"][0]["mass_g"] = rig["mass_g"]
        rig["proxies"] = rig["proxies"][:1]
        for path in ("skin.glb", "bite.glb"):
            del rig["glbs"][path]
            (self.root / path).unlink()
        write(self.root / "rig.json", rig)
        result = self.check()
        self.assertEqual(result["normalized"]["rig"]["markers"], [])

    def test_animation(self):
        path = self.root / "rigged.glb"
        for rule, name, target, channel in (
            ("animation.path", "run", 0, "weights"),
            ("animation.target", "run", 2, "rotation"),
            ("animation.name", "", 0, "translation"),
        ):
            with self.subTest(rule=rule):
                doc, binary = make_document(skinned=True)
                doc["animations"] = [dict(name=name, channels=[dict(target=dict(path=channel, node=target))])]
                write_glb(path, doc, binary)
                self.check(rule, source=path)

    def copied(self, result, *options):
        for name in ("one", "two"):
            with tempfile.TemporaryDirectory(prefix=name, dir=self.tmp) as folder:
                cwd = Path(folder)
                sdk = cwd / "checker.pyz"
                subprocess.run(
                    [sys.executable, "-I", "-B", str(HERE / "kit_check.py"), "--bundle", str(sdk)],
                    check=True,
                    cwd=cwd,
                )
                self.assertEqual(signature(sdk), result["checker"]["bundle_sha256"])
                command = [
                    sys.executable,
                    "-I",
                    "-B",
                    sdk.name,
                    "--input",
                    str(self.root),
                    "--offline",
                    "--report",
                    "report.json",
                    *options,
                ]
                status = subprocess.run(command, cwd=cwd, check=False)
                self.assertEqual(status.returncode, int(bool(result["findings"])))
                self.assertEqual((cwd / "report.json").read_bytes(), canonical(result) + b"\n")

    def test_relocatable(self):
        atlas(self.root)
        result = self.check()
        self.assertFalse(result["reviewed"])
        self.copied(result)
        absent = subprocess.run(
            [sys.executable, "-I", "-B", str(HERE / "kit_check.py"), "--input", str(self.tmp / "absent")],
            capture_output=True,
            check=False,
        )
        self.assertEqual(absent.returncode, 2)
        self.assertEqual(json.loads(absent.stdout)["findings"][0]["rule_id"], "tool.io")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--native", type=Path)
    opts, other = parser.parse_known_args()
    OfflineKitParity.native = opts.native.resolve() if opts.native else None
    unittest.main(argv=[sys.argv[0], *other], verbosity=2)
