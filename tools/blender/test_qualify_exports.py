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
from test_check_export_parity import make_run, output, save, sha
from validate_glb import parse_glb
import qualify_exports

PROCESSOR = None
CANDIDATE = "5.2.5/prop"
SETTINGS = "in/gltf_settings.json"
COMMIT = "693f7e611f718e0117e28b5469f4474ea2766ce3"
PRODUCER_STATUS = "# Producer qualification\n\n- 5.2.5/prop/run1 OK\n"
REAL_TOP_LEVEL = {"builds", "inputs", "launcher", "operator_decision", "outputs", "runs"}


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


class QualificationTests(unittest.TestCase):
    """A fixture shaped like the real delivery: one Blender version, six runs."""

    versions = ("5.2.5",)

    @classmethod
    def setUpClass(cls):
        cls._template_temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls._template_temp.cleanup)
        template_root = Path(cls._template_temp.name).resolve()
        for version in cls.versions:
            for asset in ("prop", "plant", "rig"):
                for run in ("run1", "run2"):
                    directory = template_root / version / asset / run
                    make_run(directory, version, asset)
                    # The producer hashes its settings file and records the engine commit
                    # of the validator it ran.
                    receipt = load(directory / "receipt.json")
                    settings = sha(b"gltf settings")
                    receipt["inputs"][0]["engine_commit"] = COMMIT
                    receipt["inputs"].append({"path": SETTINGS, "sha256": settings})
                    receipt["exporter"]["settings_sha256"] = settings
                    receipt.update(units="meters", up_axis="+Y")
                    save(directory / "receipt.json", receipt)
                    save(directory / "blender.json", {"asset": asset, "asset_id": receipt["asset_id"],
                                                      "blender": receipt["blender"]})
                    (directory / "export.log").write_text("INFO: export finished\n", encoding="utf-8")
        (template_root / "STATUS.md").write_text(PRODUCER_STATUS, encoding="utf-8")
        (template_root / "COVER.md").write_text("Delivery notes.\n", encoding="utf-8")
        cls._work_temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls._work_temp.cleanup)
        cls._work_root = Path(cls._work_temp.name).resolve() / "delivery"
        shutil.copytree(template_root, cls._work_root)
        cls._baseline_files = {
            path.relative_to(template_root): path.read_bytes()
            for path in sorted(template_root.rglob("*"))
            if path.is_file()
        }
        cls._baseline_dirs = sorted(
            {path.relative_to(template_root) for path in template_root.rglob("*") if path.is_dir()}
        )
        cls._template_manifest = None

    def setUp(self):
        self.root = self._work_root
        self.run = self.root / CANDIDATE / "run2"
        self.manifest = self.root / "MANIFEST.json"
        if type(self)._template_manifest is None:
            self.sync_manifest()
            type(self)._template_manifest = self.manifest.read_bytes()
            type(self)._baseline_files[Path("MANIFEST.json")] = type(self)._template_manifest
        else:
            if not self.manifest.exists() or self.manifest.read_bytes() != type(self)._template_manifest:
                self.manifest.write_bytes(type(self)._template_manifest)

    def tearDown(self):
        baseline_files = type(self)._baseline_files
        baseline_dirs = set(type(self)._baseline_dirs)
        if not self.root.exists() or self.root.is_symlink():
            if self.root.is_symlink() or self.root.is_file():
                self.root.unlink()
            self.root.mkdir(parents=True, exist_ok=True)
        for path in sorted(self.root.rglob("*"), key=lambda p: len(p.parts), reverse=True):
            rel = path.relative_to(self.root)
            if path.is_symlink():
                path.unlink()
            elif path.is_dir():
                if rel not in baseline_dirs:
                    shutil.rmtree(path)
            elif rel not in baseline_files:
                path.unlink()
        for rel_dir in type(self)._baseline_dirs:
            (self.root / rel_dir).mkdir(parents=True, exist_ok=True)
        for rel_file, data in baseline_files.items():
            target = self.root / rel_file
            if not target.exists() or target.stat().st_size != len(data) or target.read_bytes() != data:
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)

    def change(self, directory, **fields):
        path = directory / "receipt.json"
        save(path, {**load(path), **fields})

    def sync_manifest(self):
        """Write MANIFEST.json in the real layout from what is on disk."""
        receipts = {path.parent.relative_to(self.root).as_posix(): load(path)
                    for path in sorted(self.root.glob("*/*/*/receipt.json"))}
        skipped = {"MANIFEST.json", "COVER.md", *qualify_exports.CHECKER_REPORTS}
        outputs = []
        for path in sorted(self.root.rglob("*")):
            name = path.relative_to(self.root).as_posix()
            if path.is_file() and name not in skipped:
                data = path.read_bytes()
                outputs.append({"path": name, "sha256": sha(data), "bytes": len(data)})
        inputs, runs, builds = {}, [], {}
        for key, r in receipts.items():
            inputs.update({row["path"]: row for row in r["inputs"]})
            builds[r["blender"]["version"]] = r["blender"]
            results = {}
            for row in r["outputs"]:
                line = json.dumps({"findings": [], "path": row["path"], "profile": "static", "valid": True})
                results[row["path"]] = {"exit_code": r["validate_glb"]["exit_code"], "output": line + "\n"}
            runs.append({"path": key, "blender": r["blender"], "launcher": r["launcher"],
                         "export_exit_code": 0, "validate_glb": results})
        launcher = next(iter(receipts.values()))["launcher"]
        save(self.manifest, {"builds": builds, "inputs": [inputs[k] for k in sorted(inputs)],
                             "launcher": launcher, "outputs": outputs, "runs": runs,
                             "operator_decision": "Blender 5.2.4 is not qualified."})

    def edit_manifest(self, edit):
        m = load(self.manifest)
        edit(m)
        save(self.manifest, m)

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
            report = qualify_exports.check(self.root, Path("unused"), self.versions)
        errors = "\n".join(report["errors"])
        self.assertEqual(report["passed"], not expected, errors)
        for fragment in expected:
            self.assertIn(fragment, errors)
        return report

    def rename_socket(self, directory, name):
        path = directory / "lod0.glb"
        doc, binary = parse_glb(path)
        receipt = load(directory / "receipt.json")
        doc["nodes"][1]["name"] = name
        receipt["nodes"][1]["name"] = receipt["sockets"][0]["name"] = name
        write_glb(path, doc, binary)
        receipt["outputs"][0] = output(path)
        save(directory / "receipt.json", receipt)

    def test_real_delivery_shape_passes(self):
        self.assertEqual(set(load(self.manifest)), REAL_TOP_LEVEL)
        report = self.check()
        self.assertEqual(len(report["runs"]), 6 * len(self.versions))
        self.assertEqual(report["versions"], list(self.versions))
        text = qualify_exports.summary(report)
        self.assertIn("PASS", text)
        self.assertIn(f"{6 * len(self.versions)}/{6 * len(self.versions)} runs", text)

    def test_qualified_versions_are_one_constant(self):
        self.assertEqual(qualify_exports.QUALIFIED_VERSIONS, ("5.2.5",))
        self.assertEqual(set(qualify_exports.PINNED_PROFILES), {"5.2.5"})

    def test_repeats_report_byte_or_semantic(self):
        report = self.check()
        self.assertEqual(report["glbs_checked"], 10 * len(self.versions))
        self.assertEqual(list(report["repeatability"].values()), ["byte-identical"] * 3 * len(self.versions))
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

    def test_transform_boundary_with_nonzero_origin(self):
        self.edit_prop(self.run, (0, 0.000001, 0))
        self.sync_manifest()
        self.assertEqual(self.check()["repeatability"][CANDIDATE], "semantic")

    def test_missing_run(self):
        shutil.rmtree(self.run)
        self.check(f"{CANDIDATE}/run2", "missing")

    def test_unlisted_file_and_directory(self):
        (self.run / "notes.txt").write_bytes(b"unlisted")
        (self.root / self.versions[0] / "rig/run3").mkdir()
        (self.root / "other.md").write_bytes(b"unlisted")
        self.check("unlisted", "notes.txt", "run3", "other.md")

    def test_run_files_are_required(self):
        (self.run / "export.log").unlink()
        (self.run / "blender.json").unlink()
        self.check("missing export.log", "missing blender.json")

    def test_documentation_rule(self):
        # STATUS.md is listed, so its bytes are verified. COVER.md is an unverified note.
        self.check()
        (self.root / "STATUS.md").write_text("changed", encoding="utf-8")
        self.check("STATUS.md", "sha256")
        (self.root / "COVER.md").write_text("any text at all", encoding="utf-8")
        (self.root / "STATUS.md").write_text(PRODUCER_STATUS, encoding="utf-8")
        self.check()
        (self.root / "STATUS.md").unlink()
        self.check("missing STATUS.md")
        self.sync_manifest()
        self.check()
        (self.root / "STATUS.md").write_text("new", encoding="utf-8")
        self.check("unlisted STATUS.md")

    def test_manifest_lists_exact_bytes(self):
        def tamper(m):
            for row in m["outputs"]:
                if row["path"] == f"{CANDIDATE}/run1/lod0.glb":
                    row.update(sha256="b" * 64, bytes=3)
        self.edit_manifest(tamper)
        self.check("MANIFEST.json outputs", "lod0.glb", "sha256", "bytes")
        self.sync_manifest()
        self.edit_manifest(lambda m: m["outputs"].pop(0))
        self.check("is not listed")
        self.sync_manifest()
        self.edit_manifest(lambda m: m["outputs"].append({"path": "ghost.bin", "sha256": "c" * 64, "bytes": 1}))
        self.check("missing ghost.bin")
        self.sync_manifest()
        self.edit_manifest(lambda m: m["outputs"].append({"path": "5.2.5/ghost.bin", "sha256": "c" * 64, "bytes": 1}))
        self.check("unexpected 5.2.5/ghost.bin")
        self.sync_manifest()
        self.edit_manifest(lambda m: m["outputs"].append(m["outputs"][0]))
        self.check("duplicate")
        self.sync_manifest()
        self.edit_manifest(lambda m: m["outputs"].append({"path": "../escape", "sha256": "c" * 64, "bytes": 1}))
        self.check("relative path")

    def test_manifest_schema_is_strict(self):
        for edit, fragment in [
            (lambda m: m.update(extra=1), "extra"),
            (lambda m: m.pop("builds"), "MANIFEST.json"),
            (lambda m: m["runs"][0].update(extra=1), "extra"),
            (lambda m: m["inputs"][0].update(extra=1), "extra"),
            (lambda m: m["inputs"][0].update(engine_commit="abc"), "engine_commit"),
            (lambda m: m["outputs"][0].update(bytes=True), "MANIFEST.json"),
            (lambda m: m["launcher"].update(exit_code="0"), "exit_code"),
        ]:
            with self.subTest(fragment=fragment):
                self.sync_manifest()
                self.edit_manifest(edit)
                self.check("MANIFEST.json", fragment)
        self.manifest.write_bytes(b'{"runs":[], "runs":[]}')
        self.check("MANIFEST.json", "Duplicate")
        self.manifest.write_bytes(b'{"schema": "luminumbra.export_manifest.v1", "runs": {}}')
        self.check("MANIFEST.json")

    def test_manifest_must_match_the_receipts(self):
        key = f"{self.versions[0]}/prop/run1"
        for edit, fragment in [
            (lambda m: m["runs"][0].update(export_exit_code=1), "export_exit_code"),
            (lambda m: m["runs"][0]["blender"].update(build_hash="wrong"), "build_hash"),
            (lambda m: m["runs"][0]["launcher"].update(sha256="d" * 64), "launcher"),
            (lambda m: m["launcher"].update(exit_code=2), "launcher.exit_code"),
            (lambda m: m["runs"][0]["validate_glb"].pop("lod0.glb"), "validate_glb files"),
            (lambda m: m["runs"][0]["validate_glb"]["lod0.glb"].update(exit_code=1), "validate_glb.lod0.glb.exit_code"),
            (lambda m: m["runs"][0]["validate_glb"]["lod0.glb"].update(output="not json"), "without a clean"),
            (lambda m: m["builds"].update({"5.2.9": dict(m["builds"][self.versions[0]], version="5.2.9")}), "not qualified"),
            (lambda m: m["builds"][self.versions[0]].update(build_date="1999-01-01"), "build_date"),
            (lambda m: m["runs"].pop(0), "missing"),
            (lambda m: m["runs"].append(m["runs"][0]), "duplicate"),
            (lambda m: m["inputs"].pop(0), "input"),
            (lambda m: m["inputs"][0].update(sha256="e" * 64), "differs from the receipt"),
        ]:
            with self.subTest(fragment=fragment):
                self.sync_manifest()
                self.edit_manifest(edit)
                self.check("MANIFEST.json", fragment)
        self.assertTrue(key)

    def test_receipt_schema_and_profile(self):
        self.change(self.run, extra=True)
        self.change(self.run.parent / "run1", units="cm", asset="plant", up_axis="Z")
        self.check("receipt.json", "extra", "units", "asset", "up_axis")

    def test_engine_commit_is_the_only_new_input_field(self):
        r = load(self.run / "receipt.json")
        r["inputs"][0]["engine_commit"] = "ABC"
        save(self.run / "receipt.json", r)
        self.sync_manifest()
        self.check("receipt.json", "engine_commit")
        r["inputs"][0]["engine_commit"] = COMMIT
        r["inputs"][0]["vendor"] = "x"
        save(self.run / "receipt.json", r)
        self.sync_manifest()
        self.check("receipt.json", "vendor")

    def test_settings_hash_binds_to_a_listed_input(self):
        r = load(self.run / "receipt.json")
        r["exporter"]["settings_sha256"] = "f" * 64
        save(self.run / "receipt.json", r)
        self.sync_manifest()
        self.check("exporter.settings_sha256")

    def test_blender_json_must_describe_the_run(self):
        save(self.run / "blender.json", {"asset": "plant", "asset_id": "x", "blender": {}})
        self.sync_manifest()
        self.check("blender.json.asset", "blender.json.blender")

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
            r["skin"]["weights_sha256"][0] = "0" * 64
            r["clips"][0]["channels_sha256"] = "1" * 64
            r["lods"][0]["triangles"] += 1
            r["sound_ids"] = ["changed"]
            r["launcher"]["exit_code"] = 1
            save(directory / "receipt.json", r)
        self.sync_manifest()
        self.check("validate_glb.exit_code", "launcher.exit_code", "weights_sha256",
                   "channels_sha256", "triangles")

    def rig_runs(self):
        return [self.root / version / "rig" / run for version in self.versions for run in ("run1", "run2")]

    def edit_weights(self, edit):
        """Rewrite the delivered weights digests, always starting from the delivered ones."""
        good = self.__dict__.setdefault("good_weights", load(self.rig_runs()[0] / "receipt.json")["skin"]["weights_sha256"])
        for directory in self.rig_runs():
            r = load(directory / "receipt.json")
            r["skin"]["weights_sha256"] = edit(list(good))
            save(directory / "receipt.json", r)
        self.sync_manifest()

    def test_weights_digest_is_one_per_lod_in_lod_order(self):
        # The fixture rig has two LODs with different primitives, hence different weights.
        weights = load(self.rig_runs()[0] / "receipt.json")["skin"]["weights_sha256"]
        self.assertEqual(len(weights), 2)
        self.assertNotEqual(*weights)
        self.check()

    def test_scalar_weights_digest_is_refused(self):
        self.edit_weights(lambda w: w[0])
        self.check("skin.weights_sha256: expected one digest per LOD output")

    def test_weights_digest_count_must_equal_the_output_count(self):
        self.edit_weights(lambda w: w[:1])
        self.check("expected one digest per output")
        self.edit_weights(lambda w: [*w, w[0]])
        self.check("expected one digest per output")
        self.edit_weights(lambda w: [])
        self.check("skin: ")

    def test_weights_digests_in_the_wrong_lod_order_are_refused(self):
        self.edit_weights(lambda w: w[::-1])
        self.check("lod0.glb: skin.weights_sha256", "lod1.glb: skin.weights_sha256")

    def test_one_swapped_or_wrong_lod_digest_is_refused(self):
        self.edit_weights(lambda w: [w[0], w[0]])
        self.check("lod1.glb: skin.weights_sha256")
        self.assertNotIn("lod0.glb: skin.weights_sha256", "\n".join(self.check_errors()))
        self.edit_weights(lambda w: ["0" * 64, w[1]])
        self.check("lod0.glb: skin.weights_sha256")

    def test_joint_count_and_influences_stay_shared_across_lods(self):
        for directory in self.rig_runs():
            r = load(directory / "receipt.json")
            r["skin"]["joints"] += 1
            save(directory / "receipt.json", r)
        self.sync_manifest()
        errors = self.check_errors()
        self.assertIn("lod0.glb: skin.joints", errors)
        self.assertIn("lod1.glb: skin.joints", errors)

    def test_clip_digest_is_shared_by_every_lod(self):
        for directory in self.rig_runs():
            r = load(directory / "receipt.json")
            r["clips"][0]["channels_sha256"] = "1" * 64
            save(directory / "receipt.json", r)
        self.sync_manifest()
        self.check("lod0.glb: clips[0].channels_sha256", "lod1.glb: clips[0].channels_sha256")

    def check_errors(self):
        with patch.object(qualify_exports, "compile_lod0", return_value={"triangles": 1}):
            return "\n".join(qualify_exports.check(self.root, Path("unused"), self.versions)["errors"])

    def test_print_digests_matches_a_valid_receipt_and_is_read_only(self):
        directory = self.rig_runs()[0]
        receipt = load(directory / "receipt.json")
        glbs = [directory / f"lod{i}.glb" for i in range(2)]
        before = {path: path.read_bytes() for path in self.root.rglob("*") if path.is_file()}
        result = subprocess.run([sys.executable, "-B", str(HERE / "qualify_exports.py"),
                                 "--print-digests", *map(str, glbs)], capture_output=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        printed = json.loads(result.stdout)
        self.assertEqual(printed["receipt"]["skin.weights_sha256"], receipt["skin"]["weights_sha256"])
        self.assertEqual(printed["receipt"]["clips.channels_sha256"],
                         {c["name"]: c["channels_sha256"] for c in receipt["clips"]})
        self.assertTrue(all(printed["shared"].values()))
        self.assertEqual({path: path.read_bytes() for path in self.root.rglob("*") if path.is_file()}, before)
        # Entries are keyed by the path given, and a prop has no skin.
        self.assertEqual(set(printed["glbs"]), {str(path) for path in glbs})
        prop = self.root / self.versions[0] / "prop" / "run1" / "lod0.glb"
        result = subprocess.run([sys.executable, "-B", str(HERE / "qualify_exports.py"),
                                 "--print-digests", str(prop)], capture_output=True, check=False)
        self.assertIsNone(json.loads(result.stdout)["receipt"]["skin.weights_sha256"])
        result = subprocess.run([sys.executable, "-B", str(HERE / "qualify_exports.py"),
                                 "--print-digests", str(self.root / "MANIFEST.json")],
                                capture_output=True, check=False)
        self.assertEqual(result.returncode, 2)

    def test_world_placement(self):
        for directory in self.root.glob("*/prop/run*"):
            self.edit_prop(directory, rotate=True)
        self.sync_manifest()
        self.check()
        r = load(self.run / "receipt.json")
        r["sockets"][0]["translation"] = [0, 0.75, 0]
        save(self.run / "receipt.json", r)
        self.check("socket_tip", "translation")

    def test_socket_names_may_use_a_path_separator(self):
        for directory in self.root.glob("*/prop/run*"):
            self.rename_socket(directory, "socket/demo/tip")
        self.sync_manifest()
        self.check()
        for directory in self.root.glob("*/prop/run*"):
            self.rename_socket(directory, "socket-demo")
        self.sync_manifest()
        self.check("sockets: name difference")

    def test_receipt_claims_allow_float_noise_but_not_a_millimetre(self):
        for offset, expected in ((3e-5, ()), (1e-3, ("world translation",))):
            with self.subTest(offset=offset):
                for directory in self.root.glob("*/prop/run*"):
                    r = load(directory / "receipt.json")
                    # The socket sits under an identity parent, so its claim is its world position.
                    r["nodes"][1]["translation"] = r["sockets"][0]["translation"] = [0, 0.75 + offset, 0]
                    save(directory / "receipt.json", r)
                self.sync_manifest()
                self.check(*expected)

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
        report = qualify_exports.check(self.root, self.root / "absent-processor", self.versions)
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
        if self.versions != qualify_exports.QUALIFIED_VERSIONS:
            command += ["--versions", *self.versions]
        result = subprocess.run(command, capture_output=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        report = load(self.root / "VERDICT.json")
        self.assertTrue(report["passed"])
        self.assertEqual(len(report["runs"]), 6 * len(self.versions))
        for key, run in report["runs"].items():
            compiled = run["compiled"]
            self.assertEqual(compiled["triangles"], 1 if "/prop/" in key else 2)
            self.assertEqual(compiled["format"], "LMS2" if "/rig/" in key else "LMSH")
            self.assertEqual(compiled["sockets"], 1)
        self.assertEqual(set(self.root.rglob("*")) - before,
                         {self.root / "VERDICT.json", self.root / "QUALIFICATION.md"})
        # The producer's listed STATUS.md survives the checker's own reports and a rerun.
        self.assertEqual((self.root / "STATUS.md").read_text(encoding="utf-8"), PRODUCER_STATUS)
        self.assertEqual(subprocess.run(command, capture_output=True, check=False).returncode, 0)
        (self.run / "extra").touch()
        self.assertEqual(subprocess.run(command, capture_output=True, check=False).returncode, 1)
        self.assertFalse(load(self.root / "VERDICT.json")["passed"])
        self.assertIn("extra", (self.root / "QUALIFICATION.md").read_text(encoding="utf-8"))

    def test_parity_is_not_applicable_with_one_version(self):
        report = self.check()
        if len(self.versions) == 1:
            self.assertTrue(report["parity"].startswith("not applicable"))
            self.assertIn("not applicable", qualify_exports.summary(report))
        else:
            self.assertEqual(set(report["parity"].values()), {"semantic"})


    def test_default_pins_apply_to_the_qualified_build(self):
        self.change(self.run, blender={"version": "5.2.5", "build_hash": "aaaaaaaaaaaa", "build_date": "2026-12-01"})
        self.check("profile.build_hash")


class TwoVersionTests(QualificationTests):
    """Parity applies as soon as a second version is qualified."""

    versions = ("5.2.4", "5.2.5")

    def test_qualified_versions_are_one_constant(self):
        pass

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

    def test_candidate_only_socket(self):
        for directory in self.run.parent.iterdir():
            self.edit_prop(directory, extra=True)
        self.sync_manifest()
        self.check("parity", "socket_new")

    def test_changed_semantics_fail_parity(self):
        for directory in (self.root / "5.2.5/rig").iterdir():
            r = load(directory / "receipt.json")
            r["sound_ids"] = ["changed"]
            save(directory / "receipt.json", r)
        self.sync_manifest()
        self.check("parity", "sound_ids")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--processor", type=Path)
    parser.add_argument("--shard", default="")
    options, remaining = parser.parse_known_args()
    PROCESSOR = options.processor
    if options.shard:
        index_s, total_s = options.shard.split("/", 1)
        shard_index, shard_total = int(index_s), int(total_s)
        if shard_index < 1 or shard_index > shard_total:
            raise SystemExit(f"invalid --shard {options.shard!r}")
        loader = unittest.defaultTestLoader
        names = remaining or ["QualificationTests", "TwoVersionTests"]
        loaded = loader.loadTestsFromNames(names, module=sys.modules[__name__])
        flat = []

        def collect(suite):
            for item in suite:
                if isinstance(item, unittest.TestSuite):
                    collect(item)
                else:
                    flat.append(item)

        collect(loaded)
        flat.sort(key=lambda t: t.id())
        selected = unittest.TestSuite(
            t for i, t in enumerate(flat) if i % shard_total == shard_index - 1
        )
        result = unittest.TextTestRunner(verbosity=2).run(selected)
        raise SystemExit(0 if result.wasSuccessful() else 1)
    unittest.main(argv=[sys.argv[0], *remaining])
