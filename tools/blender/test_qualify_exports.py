"""Producer handoff checks, plus native compiler readback when run by CTest."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from fixtures.make_fixtures import write_glb
from test_check_export_parity import VERSIONS, make_run, output, save
from validate_glb import parse_glb
import qualify_exports

PROCESSOR = None
CANDIDATE = "5.2.5/prop"


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


class QualificationTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        for version in VERSIONS:
            for asset in ("prop", "plant", "rig"):
                for run in ("run1", "run2"):
                    directory = self.root / version / asset / run
                    make_run(directory, version, asset)
                    self.change(directory, units="meters", up_axis="+Y")
        self.run = self.root / CANDIDATE / "run2"
        self.manifest = self.root / "MANIFEST.json"
        self.sync_manifest()

    def change(self, directory, **fields):
        path = directory / "receipt.json"
        save(path, {**load(path), **fields})

    def sync_manifest(self):
        runs = {}
        for path in self.root.glob("*/*/*/receipt.json"):
            r = load(path)
            runs[path.parent.relative_to(self.root).as_posix()] = {
                "build_hash": r["blender"]["build_hash"],
                "inputs": {row["path"]: row["sha256"] for row in r["inputs"]},
                "outputs": {row["path"]: row["sha256"] for row in r["outputs"]},
                "launcher_exit_code": r["launcher"]["exit_code"],
                "validate_glb_exit_code": r["validate_glb"]["exit_code"],
            }
        save(self.manifest, {"schema": "luminumbra.export_manifest.v1", "runs": runs})

    def edit_prop(self, directory, offset=(0, 0, 0), *, extra=False, rotate=False):
        path = directory / "lod0.glb"
        doc, binary = parse_glb(path)
        receipt = load(directory / "receipt.json")
        parent, socket = doc["nodes"]
        position = [offset[0], 0.75 + offset[1], offset[2]]
        socket["translation"] = position
        if rotate:
            # A 180 degree turn around Z, nonunit scale and a translated origin.
            transform = dict(translation=[2, 3, 4], rotation=[0, 0, 1, 0], scale=[2, 2, 2])
            parent.update(transform)
            receipt["nodes"][0].update(transform)
            position = [2, 1.5, 4]
            receipt["nodes"][1].update(transform)
            receipt["sockets"][0]["rotation"] = transform["rotation"]
        receipt["nodes"][1]["translation"] = position
        receipt["sockets"][0]["translation"] = position
        if extra:
            parent["children"].append(2)
            doc["nodes"].append({"name": "socket_new", "translation": position})
            for field in ("nodes", "sockets"):
                receipt[field].append(dict(receipt[field][-1], name="socket_new"))
        write_glb(path, doc, binary)
        receipt["outputs"][0] = output(path)
        save(directory / "receipt.json", receipt)

    def check(self, *expected):
        # The Python CI lane has no build. Only replace the native step here.
        with patch.object(qualify_exports, "compile_lod0", return_value={"triangles": 1}):
            report = qualify_exports.check(self.root, Path("unused"))
        errors = "\n".join(report["errors"])
        self.assertEqual(report["passed"], not expected, errors)
        for fragment in expected:
            self.assertIn(fragment, errors)
        return report

    def test_repeats_report_byte_or_semantic(self):
        report = self.check()
        self.assertEqual(len(report["runs"]), 12)
        self.assertEqual(report["glbs_checked"], 16)
        self.assertEqual(list(report["repeatability"].values()), ["byte-identical"] * 6)
        self.edit_prop(self.run, (0.0000009, 0, 0))
        self.sync_manifest()
        self.assertEqual(self.check()["repeatability"][CANDIDATE], "semantic")
        self.edit_prop(self.run, (0.000002, 0, 0))
        self.sync_manifest()
        self.check("repeatability", "translation")

    def test_same_bytes_do_not_excuse_false_receipt(self):
        r = load(self.run / "receipt.json")
        r["outputs"][0].update(sha256="0" * 64, bytes=7)
        save(self.run / "receipt.json", r)
        self.sync_manifest()
        report = self.check("lod0.glb", "sha256", "bytes")
        self.assertEqual(report["repeatability"][CANDIDATE], "byte-identical")

    def test_metadata_only_difference(self):
        path = self.run / "lod0.glb"
        doc, binary = parse_glb(path)
        doc["asset"]["generator"] = "another generator string"
        write_glb(path, doc, binary)
        self.change(self.run, outputs=[output(path)])
        self.sync_manifest()
        self.assertEqual(self.check()["repeatability"][CANDIDATE], "semantic")

    def test_gap_does_not_hide_bad_output(self):
        directory = self.root / "5.2.5/plant/run1"
        receipt = load(directory / "receipt.json")
        receipt["lods"][1]["level"] = 2
        receipt["outputs"][1]["sha256"] = "0" * 64
        save(directory / "receipt.json", receipt)
        self.sync_manifest()
        self.check("consecutive", "lod1.glb", "sha256")

    def test_multiple_instances_count_in_the_compiled_scene(self):
        for directory in self.root.glob("*/prop/run*"):
            path = directory / "lod0.glb"
            doc, binary = parse_glb(path)
            doc["nodes"][0]["children"].append(2)
            doc["nodes"].append({"name": "other", "mesh": 0, "translation": [1, 2, 3]})
            write_glb(path, doc, binary)
            r = load(directory / "receipt.json")
            r["nodes"].append(dict(r["nodes"][0], name="other", translation=[1, 2, 3]))
            self.change(directory, outputs=[output(path)], nodes=r["nodes"],
                        lods=[{"level": 0, "triangles": 2}])
        self.sync_manifest()
        self.check()

    def test_centimetre_socket_shift(self):
        for directory in self.run.parent.iterdir():
            self.edit_prop(directory, (0.01, 0, 0))
        self.sync_manifest()
        self.check("parity", "socket_tip", "translation")

    def test_millimetre_is_a_distance(self):
        for displacement in ((0.001, 0, 0), (0, 0.001, 0)):
            for directory in self.run.parent.iterdir():
                self.edit_prop(directory, displacement)
            self.sync_manifest()
            self.check()
        for directory in self.run.parent.iterdir():
            self.edit_prop(directory, (0.0008, 0.0008, 0))
        self.sync_manifest()
        self.check("parity", "socket_tip")

    def test_transform_boundary_with_nonzero_origin(self):
        self.edit_prop(self.run, (0, 0.000001, 0))
        self.sync_manifest()
        self.assertEqual(self.check()["repeatability"][CANDIDATE], "semantic")

    def test_candidate_only_socket(self):
        for directory in self.run.parent.iterdir():
            self.edit_prop(directory, extra=True)
        self.sync_manifest()
        self.check("parity", "socket_new")

    def test_missing_run(self):
        shutil.rmtree(self.run)
        self.check(f"{CANDIDATE}/run2", "missing")

    def test_unlisted_file_and_directory(self):
        (self.run / "notes.txt").write_bytes(b"unlisted")
        (self.root / "5.2.4/rig/run3").mkdir()
        self.check("unlisted", "notes.txt", "run3")

    def test_manifest_coverage_and_schema(self):
        m = load(self.manifest)
        row = m["runs"][f"{CANDIDATE}/run1"]
        row.update(inputs={}, outputs={"lod0.glb": "b" * 64}, build_hash="wrong",
                   validate_glb_exit_code=1, launcher_exit_code=2)
        del m["runs"]["5.2.4/plant/run2"]
        save(self.manifest, m)
        self.check("MANIFEST.json", "inputs", "outputs", "build_hash", "validate_glb_exit_code",
                   "launcher_exit_code", "5.2.4/plant/run2")
        self.sync_manifest()
        m = load(self.manifest)
        m["runs"][f"{CANDIDATE}/run1"]["launcher_exit_code"] = False
        save(self.manifest, m)
        self.check("MANIFEST.json", "launcher_exit_code")
        self.manifest.write_bytes(b'{"runs":{}, "runs":{}}')
        self.check("MANIFEST.json", "Duplicate")

    def test_receipt_schema_and_profile(self):
        self.change(self.run, extra=True)
        self.change(self.run.parent / "run1", units="cm", asset="plant", up_axis="Z")
        self.check("receipt.json", "extra", "units", "asset", "up_axis")

    def test_failed_validator_even_with_matching_hash(self):
        directory = self.root / "5.2.5/plant/run2"
        path = directory / "lod1.glb"
        doc, binary = parse_glb(path)
        del doc["meshes"][0]["primitives"][0]["attributes"]["NORMAL"]
        write_glb(path, doc, binary)
        r = load(directory / "receipt.json")
        r["outputs"][1] = output(path)
        save(directory / "receipt.json", r)
        self.sync_manifest()
        self.check("lod1.glb", "attribute.normal", "validate_glb.exit_code")

    def test_failed_producer_and_changed_semantics(self):
        self.change(self.run, validate_glb={"exit_code": 1, "output": "failure"})
        for directory in (self.root / "5.2.5/rig").iterdir():
            r = load(directory / "receipt.json")
            r["skin"]["weights_sha256"] = "0" * 64
            r["clips"][0]["channels_sha256"] = "1" * 64
            r["lods"][0]["triangles"] += 1
            r["sound_ids"] = ["changed"]
            r["launcher"]["exit_code"] = 1
            save(directory / "receipt.json", r)
        self.sync_manifest()
        self.check("validate_glb.exit_code", "launcher.exit_code", "parity", "weights_sha256",
                   "channels_sha256", "triangles", "sound_ids")

    def test_world_placement(self):
        for directory in self.root.glob("*/prop/run*"):
            self.edit_prop(directory, rotate=True)
        self.sync_manifest()
        self.check()
        r = load(self.run / "receipt.json")
        r["sockets"][0]["translation"] = [0, 0.75, 0]
        save(self.run / "receipt.json", r)
        self.check("socket_tip", "translation")

    def test_refuse_corrupt_compiler_results(self):
        # Return structurally valid LMSH bytes that disagree with a clean source.
        def lmsh(vertices, indices):
            return (struct.pack("<4sII4f", b"LMSH", len(vertices), len(indices), 0, 0, 0, 2)
                    + b"".join(struct.pack("<8f", x, y, z, 0, 0, 1, u, v) for x, y, z, u, v in vertices)
                    + struct.pack(f"<{len(indices)}I", *indices))

        triangle = [(0, 0, 0, 0, 0), (1, 0, 0, 1, 0), (0, 1, 0, 0, 1)]
        mesh = lmsh(triangle, [0, 1, 2])
        basis = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)]
        points = [(x, y + offset, z, node, axis)
                  for node, offset in enumerate((0, 0.76))
                  for axis, (x, y, z) in enumerate(basis)]
        probe = lmsh(points, [0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7])
        path = self.run / "lod0.glb"
        doc, binary = parse_glb(path)
        validator = qualify_exports.Validator(path, doc, binary)
        validator.validate()
        r = load(self.run / "receipt.json")
        scene = qualify_exports.check_placements(doc, r)
        for results, expected in [
            ([b"LMSH"], "truncated"),
            ([lmsh(triangle, [0, 1, 2] * 2)], "triangle count"),
            ([lmsh(triangle, [0, 0, 2])], "vertex placement"),
            ([mesh, probe], "compiled placement differs for socket_tip"),
        ]:
            with self.subTest(expected=expected), patch("export_compiled.compile_mesh", side_effect=results):
                with self.assertRaisesRegex(ValueError, expected):
                    qualify_exports.compile_lod0(self.root, Path("unused"), path.read_bytes(),
                                                 validator, r, *scene)

    def test_missing_processor_fails_closed(self):
        report = qualify_exports.check(self.root, self.root / "absent-processor")
        self.assertFalse(report["passed"])
        self.assertIn("absent-processor", "\n".join(report["errors"]))

    def test_native_cli(self):
        if PROCESSOR is None:
            self.skipTest("CTest supplies the built asset_processor")
        for directory in self.root.glob("*/prop/run*"):
            self.edit_prop(directory, rotate=True)
        self.sync_manifest()
        before = set(self.root.rglob("*"))
        command = [sys.executable, "-B", str(HERE / "qualify_exports.py"), str(self.root),
                   "--processor", str(PROCESSOR)]
        result = subprocess.run(command, capture_output=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        report = load(self.root / "VERDICT.json")
        self.assertTrue(report["passed"])
        self.assertEqual(len(report["runs"]), 12)
        for key, run in report["runs"].items():
            compiled = run["compiled"]
            self.assertEqual(compiled["triangles"], 2 if "/plant/" in key else 1)
            self.assertEqual(compiled["format"], "LMS2" if "/rig/" in key else "LMSH")
            self.assertEqual(compiled["sockets"], 1)
        self.assertEqual(set(self.root.rglob("*")) - before,
                         {self.root / "VERDICT.json", self.root / "STATUS.md"})
        (self.run / "extra").touch()
        self.assertEqual(subprocess.run(command, capture_output=True, check=False).returncode, 1)
        self.assertFalse(load(self.root / "VERDICT.json")["passed"])
        self.assertIn("extra", (self.root / "STATUS.md").read_text(encoding="utf-8"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--processor", type=Path)
    options, remaining = parser.parse_known_args()
    PROCESSOR = options.processor
    unittest.main(argv=[sys.argv[0], *remaining])
