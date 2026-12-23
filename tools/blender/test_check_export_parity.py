"""Exercise the complete producer handoff without Blender or checked-in binaries."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from fixtures.make_fixtures import make_document, write_glb
from validate_glb import parse_glb

VERSIONS = ("5.2.4", "5.2.5")
BUILDS = ("cd5dc428cce1", "5f2fd03c4701")
EXPORTERS = ("blender.gltf.5.2.41", "blender.gltf.5.2.42")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def digest(value):
    return sha(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())


def save(path, receipt):
    path.write_text(json.dumps(receipt), encoding="utf-8")


def output(path):
    data = path.read_bytes()
    return {"path": path.name, "sha256": sha(data), "bytes": len(data)}


def make_run(directory, version, asset, *, displacement=0.0, generator=None):
    directory.mkdir(parents=True, exist_ok=True)
    rig = asset == "rig"
    doc, binary = make_document(skinned=rig)
    doc["asset"]["generator"] = generator or version
    doc["materials"] = [{"name": "leaf"}]
    doc["meshes"][0]["primitives"][0]["material"] = 0
    mesh = doc["nodes"][-1]
    mesh["children"] = [len(doc["nodes"])]
    translation = [displacement, 0.75, 0]
    doc["nodes"].append({"name": "socket_tip", "translation": translation})
    identity = [0, 0, 0, 1]
    nodes = [{"name": node["name"], "translation": node.get("translation", [0, 0, 0]),
              "rotation": identity, "scale": [1, 1, 1]} for node in doc["nodes"]]
    skin = clips = None
    if rig:
        # Two baked samples. Construct expected values independently of the checker.
        times, keys = [0.0, 0.5], [[0.0, 1.0, 0.0], [0.0, 1.25, 0.0]]
        first = len(doc["accessors"])
        for kind, values in (("SCALAR", times), ("VEC3", keys[0] + keys[1])):
            block = struct.pack(f"<{len(values)}f", *values)
            doc["accessors"].append({"bufferView": len(doc["bufferViews"]), "type": kind,
                                     "componentType": 5126, "count": 2})
            doc["bufferViews"].append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(block)})
            binary += block
        doc["animations"] = [{"name": "idle", "samplers": [{"input": first, "output": first + 1}],
                              "channels": [{"sampler": 0, "target": {"node": 1, "path": "translation"}}]}]
        weights = [[[0, 0, 0, 0], [1.0, 0.0, 0.0, 0.0]]] * 3
        skin = {"joints": 2, "max_influences": 1, "weights_sha256": []}
        clips = [{"name": "idle", "fps": 2, "frames": 2,
                  "channels_sha256": digest([["tip", "translation", "LINEAR", times, keys]])}]
    outputs, lods = [], []
    # The rig has two LODs with different primitive counts, so their weights digests differ.
    for level in range(1 if asset == "prop" else 2):
        path = directory / f"lod{level}.glb"
        primitives = doc["meshes"][0]["primitives"]
        triangles = 2 if asset != "prop" and level == 0 else 1
        doc["meshes"][0]["primitives"] = [primitives[0]] * triangles
        write_glb(path, doc, binary)
        outputs.append(output(path))
        if rig:
            skin["weights_sha256"].append(digest([weights] * triangles))
        lods.append({"level": level, "triangles": triangles})
    i = VERSIONS.index(version)
    settings = {"export_yup": True, "export_skins": rig}
    receipt = {
        "schema": "luminumbra.export_receipt.v1", "asset": asset, "asset_id": f"demo_{asset}",
        "blender": {"version": version, "build_hash": BUILDS[i], "build_date": "2026-12-01"},
        "exporter": {"id": EXPORTERS[i], "settings_sha256": digest(settings), "settings": settings},
        "launcher": {"name": "fixture", "version": "1", "sha256": "4" * 64, "exit_code": 0},
        "inputs": [{"path": f"{asset}.blend", "sha256": sha(asset.encode())}], "outputs": outputs,
        "units": "m", "up_axis": "Y", "forward_axis": "-Z", "nodes": nodes,
        "sockets": [{"name": "socket_tip", "parent": mesh["name"],
                     "translation": translation, "rotation": identity}],
        "materials": ["leaf"], "sound_ids": [f"{asset}_sound"], "lods": lods,
        "skin": skin, "clips": clips,
        "validate_glb": {"exit_code": 0, "output": "ok"},
    }
    save(directory / "receipt.json", receipt)


class ExportParityTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.report = self.root / "report.json"
        save(self.root / "MANIFEST.json", {"assets": ["prop", "plant", "rig"]})
        for version in VERSIONS:
            for asset in ("prop", "plant", "rig"):
                for run in ("run1", "run2"):
                    make_run(self.root / version / asset / run, version, asset)
        self.run2 = self.root / "5.2.5/rig/run2"

    def check(self, *errors):
        result = subprocess.run(
            [sys.executable, "-B", str(HERE / "check_export_parity.py"), str(self.root),
             "--report", str(self.report), "--candidate-build-hash", BUILDS[1],
             "--candidate-exporter-id", EXPORTERS[1]],
            text=True, encoding="utf-8", capture_output=True, check=False)
        self.assertEqual(result.returncode, 1 if errors else 0, result.stderr)
        report = json.loads(self.report.read_text(encoding="utf-8"))
        self.assertEqual(report["passed"], not errors)
        for error in errors:
            self.assertIn(error, result.stderr)
            self.assertIn(error, "\n".join(report["errors"]))
        return report

    def change(self, field, value, directory=None):
        path = (directory or self.run2) / "receipt.json"
        receipt = json.loads(path.read_text(encoding="utf-8"))
        row = receipt
        for key in field[:-1]:
            row = row[key]
        row[field[-1]] = value
        save(path, receipt)

    def test_matching_profiles(self):
        result = self.check()
        self.assertEqual(len(result["runs"]), 12)
        self.assertEqual(result["glbs_checked"], 20)
        self.assertEqual(result["runs"]["5.2.4/rig/run1"]["blender"]["build_hash"], BUILDS[0])

    def test_exporter_and_build(self):
        self.change(("exporter", "id"), "wrong")
        self.change(("blender", "build_hash"), "bbbbbbbbbbbb")
        self.check("5.2.5/rig/run2", "exporter.id", "blender.build_hash")

    def test_wrong_output_hash(self):
        self.change(("outputs", 0, "sha256"), "0" * 64)
        self.check("lod0.glb", "outputs[0].sha256")

    def test_shifted_socket_across_profiles(self):
        # Both runs and both receipts agree with their bytes. Only parity can catch this.
        for name in ("run1", "run2"):
            make_run(self.run2.parent / name, "5.2.5", "rig", displacement=0.01)
        self.check("parity", "sockets[0].translation[0]")

    def test_missing_pair(self):
        for path in self.run2.iterdir():
            path.unlink()
        self.run2.rmdir()
        self.check("5.2.5/rig/run2", "missing")

    def test_repeated_wrong_profile(self):
        for version in VERSIONS:
            for path in (self.root / version).glob("*/run*"):
                self.change(("exporter", "id"), "consistent-but-wrong", path)
        self.check("5.2.4/prop/run1", "5.2.5/plant/run1", "exporter.id")

    def test_socket_tolerance_for_parity_only(self):
        for name in ("run1", "run2"):
            make_run(self.run2.parent / name, "5.2.5", "rig", displacement=0.000001)
        self.check()
        make_run(self.run2, "5.2.5", "rig")
        self.check("repeatability", "sockets[0].translation[0]", "outputs[0].sha256")

    def test_repeatability_includes_file_bytes(self):
        make_run(self.run2, "5.2.5", "rig", generator="different metadata")
        self.check("repeatability", "outputs[0].sha256")

    def test_each_lod_must_pass_profile(self):
        directory = self.root / "5.2.4/plant/run2"
        path = directory / "lod1.glb"
        doc, binary = parse_glb(path)
        del doc["meshes"][0]["primitives"][0]["attributes"]["NORMAL"]
        write_glb(path, doc, binary)
        self.change(("outputs", 1), output(path), directory)
        self.check("lod1.glb", "attribute.normal")

    def test_false_readback(self):
        for field, value in [
            (("outputs", 0, "bytes"), 7),
            (("nodes", 0, "scale", 1), 2),
            (("sockets", 0, "parent"), "tip"),
            (("materials", 0), "wood"),
            (("lods", 0, "triangles"), 10),
            (("skin", "weights_sha256", 0), "a" * 64),
            (("skin", "max_influences"), 4),
            (("skin", "joints"), 3),
            (("clips", 0, "channels_sha256"), "b" * 64),
            (("clips", 0, "frames"), 3),
            (("clips", 0, "fps"), 30),
        ]:
            self.change(field, value)
        self.check("readback", "outputs[0].bytes", "nodes[0].scale[1]", "sockets[0].parent",
                   "materials[0]", "lods[0].triangles", "skin.weights_sha256",
                   "skin.max_influences", "skin.joints", "clips[0].channels_sha256",
                   "clips[0].frames", "clips[0].fps")

    def test_changed_animation_and_weights_in_binary(self):
        path = self.run2 / "lod0.glb"
        doc, binary = parse_glb(path)
        binary = bytearray(binary)
        struct.pack_into("<f", binary, len(binary) - 8, 1.5)
        binary[doc["bufferViews"][4]["byteOffset"]] = 1
        write_glb(path, doc, binary)
        self.change(("outputs", 0), output(path))
        self.check("skin.weights_sha256", "clips[0].channels_sha256")

    def test_changed_joint_order_and_inverse_bind(self):
        for directory in self.run2.parent.iterdir():
            path = directory / "lod0.glb"
            doc, binary = parse_glb(path)
            doc["skins"][0]["joints"].reverse()
            binary = bytearray(binary)
            struct.pack_into("<f", binary, doc["bufferViews"][6]["byteOffset"] + 48, 0.125)
            write_glb(path, doc, binary)
            self.change(("outputs", 0), output(path), directory)
        self.check("parity", "skin.joints[0]", "skin.inverse_bind_sha256")

    def test_socket_displaced_by_parent(self):
        for directory in self.run2.parent.iterdir():
            path = directory / "lod0.glb"
            doc, binary = parse_glb(path)
            doc["nodes"][2]["translation"] = [0.01, 0, 0]
            write_glb(path, doc, binary)
            self.change(("outputs", 0), output(path), directory)
            self.change(("nodes", 2, "translation"), [0.01, 0, 0], directory)
        self.check("parity", "sockets[0].ancestors[0].translation[0]")

    def test_missing_and_extra_glbs(self):
        (self.run2 / "lod0.glb").rename(self.run2 / "lod2.glb")
        self.check("GLB inventory", "lod0.glb", "lod2.glb")

    def test_malformed_matrix(self):
        (self.root / "MANIFEST.json").write_bytes(b'{"same":1,"same":2}')
        (self.run2 / "receipt.json").write_bytes(b'{}')
        (self.root / "5.2.4/prop/run1/lod0.glb").write_bytes(b'broken')
        self.check("MANIFEST.json", "5.2.5/rig/run2/receipt.json", "GLB header")

    def test_nonfinite_glb_node_still_writes_refusal(self):
        path = self.run2 / "lod0.glb"
        doc, binary = parse_glb(path)
        doc["nodes"][1]["translation"][0] = float("nan")
        write_glb(path, doc, binary)
        self.change(("outputs", 0), output(path))
        self.check("lod0.glb", "Nonfinite")

    def test_refuses_report_over_input(self):
        receipt = self.run2 / "receipt.json"
        original = receipt.read_bytes()
        result = subprocess.run(
            [sys.executable, "-B", str(HERE / "check_export_parity.py"), str(self.root),
             "--report", str(receipt)], text=True, encoding="utf-8", capture_output=True, check=False)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("--report", result.stderr)
        self.assertEqual(receipt.read_bytes(), original)

    def test_inputs_sound_and_axes(self):
        for path in self.run2.parent.iterdir():
            self.change(("inputs", 0, "sha256"), "c" * 64, path)
            self.change(("sound_ids", 0), "wrong", path)
            self.change(("up_axis",), "Z", path)
            self.change(("forward_axis",), "-Y", path)
            self.change(("units",), "cm", path)
        self.check("parity", "inputs[0].sha256", "sound_ids[0]", "up_axis", "forward_axis", "units")

    def test_settings_and_failed_tools(self):
        self.change(("exporter", "settings", "export_yup"), False)
        self.change(("launcher", "exit_code"), 1)
        self.change(("validate_glb", "exit_code"), 1)
        self.check("exporter.settings_sha256", "launcher.exit_code", "validate_glb.exit_code")

    def test_loader(self):
        from export_receipt import load_receipt
        path = self.run2 / "receipt.json"
        original = path.read_text(encoding="utf-8")
        self.assertEqual(load_receipt(path), json.loads(original))
        for field, value in [
            (("extra",), "bad"), (("exporter", "extra"), "bad"), (("asset_id",), 1),
            (("schema",), "future"), (("outputs", 0, "bytes"), True),
            (("inputs", 0, "sha256"), "short"), (("launcher", "exit_code"), 0.0),
            (("nodes", 0, "translation"), [0, 1]), (("sockets", 0, "rotation", 2), False),
            (("clips", 0, "fps"), "24"), (("lods", 0, "level"), 0.0),
            (("skin", "joints"), False), (("materials", 0), None),
            (("exporter", "settings"), []), (("nodes", 0, "scale", 0), float("nan")),
        ]:
            with self.subTest(field=field):
                path.write_text(original, encoding="utf-8")
                self.change(field, value)
                with self.assertRaises(ValueError):
                    load_receipt(path)
        missing = json.loads(original)
        del missing["blender"]["build_date"]
        for bad in (json.dumps(missing), '{"asset":"rig",' + original[1:], original + "{}"):
            path.write_text(bad, encoding="utf-8")
            with self.assertRaises(ValueError):
                load_receipt(path)


if __name__ == "__main__":
    unittest.main()
