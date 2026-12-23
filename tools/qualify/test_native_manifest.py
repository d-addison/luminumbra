#!/usr/bin/env python3
"""Evidence bundle tests: manifest, image pairing, verdicts and sign-off."""

from __future__ import annotations

import copy
import hashlib
import json
import os
import shutil
import stat
import struct
import sys
import tempfile
import types
import unittest
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_images as images  # noqa: E402
import native_manifest as manifest_module  # noqa: E402
import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402
from native_manifest import BundleError  # noqa: E402
from native_plan import Job, OutputSpec, Recipe  # noqa: E402

FAMILY = "imgs"
LANE = "lane-a"
CANDIDATE = "d" * 40
REFERENCE = f"{LANE}/{FAMILY}/reference"
CAPTURE = f"{LANE}/{FAMILY}/capture"
WIDTH, HEIGHT = 16, 12


def ppm(seed: int, width: int = WIDTH, height: int = HEIGHT) -> bytes:
    return (f"P6\n{width} {height}\n255\n").encode("ascii") + bytes(
        (seed * 31 + index) % 256 for index in range(width * height * 3))


def key(station: str) -> dict:
    return {"issue": 2227, "seed": 7, "scene": "scene-" + station, "station": station, "pose": "p0",
            "fov": 70, "time": "noon", "weather": "clear", "width": WIDTH, "height": HEIGHT,
            "quality": "high", "platform": "linux"}


def pair_spec(station: str, scene: str | None = None) -> dict:
    pair_key = key(station)
    if scene is not None:
        pair_key["scene"] = scene
    side = lambda slot, job, name, build: {  # noqa: E731
        "job": job, "artifact": name, "build": build,
        "capture": {"side": slot, "station": station, "pose": "p0", "fov": 70}}
    return {"key": pair_key, "expected_component": "terrain shading",
            "before": side("before", REFERENCE, f"before_{station}.ppm", "base-build"),
            "after": side("after", CAPTURE, f"after_{station}.ppm", "candidate-build")}


def _observe(job: Job, files: dict) -> dict:
    evidence = {"pairs": list(job.attributes.get("pairs", []))} if job.attributes.get("pairs") else None
    return np_.observations_document(job.id, [np_.observation("images", len(files), "files")], evidence)


def _reduce(plan, observations) -> dict:
    return {"jobs": {job_id: "pass" for job_id in observations}}


def install_family(stations=("a", "b"), scene_a: str | None = None) -> None:
    pairs = [pair_spec(stations[0], scene_a)] + [pair_spec(s) for s in stations[1:]]
    reference = Job(id=REFERENCE, family=FAMILY, issues=(2227,), kind="import", role="python",
                    argv=("{executable}", "-c", "pass"),
                    outputs=tuple(OutputSpec("image", f"before_{s}.ppm") for s in stations),
                    timeout_seconds=60, timeout_source="test fixture", seed_note="not applicable")
    capture = Job(id=CAPTURE, family=FAMILY, issues=(2227,), kind="native", role="client",
                  argv=("{executable}", "--hidden-window", "--no-audio"),
                  outputs=tuple(OutputSpec("image", f"after_{s}.ppm") for s in stations),
                  timeout_seconds=60, timeout_source="test fixture", seed=7, depends=(REFERENCE,),
                  attributes={"pairs": pairs})
    module = types.ModuleType("imgs_family")
    module.FAMILY = FAMILY
    module.recipes = lambda inputs: [Recipe(id=FAMILY, family=FAMILY, issues=(2227,),
                                            jobs=(reference, capture))]
    module.observe, module.reduce, module.dry_fixtures = _observe, _reduce, dict
    np_.register_family(FAMILY, module)


class Painter:
    """Executor double that writes deterministic images for each job."""

    def __init__(self, stations=("a", "b"), root: Path | None = None):
        self.stations, self.root = stations, root

    def __call__(self, request):
        request.stdout_path.write_bytes(b"")
        request.stderr_path.write_bytes(b"")
        prefix = "before" if request.role == "python" else "after"
        for index, station in enumerate(self.stations):
            (request.job_dir / f"{prefix}_{station}.ppm").write_bytes(
                ppm(index + (0 if prefix == "before" else 50)))
        return proc.ExecResult(exit_code=0)


class Fixture:
    def __init__(self, test: unittest.TestCase, mode: str = "native"):
        self.tmp = Path(tempfile.mkdtemp(prefix="native bundle "))
        test.addCleanup(shutil.rmtree, self.tmp, True)
        install_family()
        test.addCleanup(np_._FAMILY_CACHE.pop, FAMILY, None)
        self.exe = self.tmp / "luminumbra_client_app"
        self.exe.write_bytes(b"client\n")
        self.digest = hashlib.sha256(b"client\n").hexdigest()
        inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
                  "lanes": {LANE: {"platform": "linux", "roles": {
                      "client": {"requirement": "required", "sha256": self.digest},
                      "python": {"requirement": "required"}}}},
                  "reviewers": {"owner-1": "owner"}, "families": {FAMILY: {}}}
        self.plan = np_.build_plan(inputs, mode=mode, families=(FAMILY,), required_families=(FAMILY,))
        self.root = self.tmp / "batch"
        self.bindings = proc.Bindings({
            "schema": proc.BINDINGS_SCHEMA,
            "executables": {f"{LANE}/client": str(self.exe), f"{LANE}/python": sys.executable}})
        proc.run_lane(self.plan, LANE, "s01", self.root, self.bindings, Painter())
        self.out = self.tmp / "bundle"

    def collect(self, **kwargs) -> dict:
        return manifest_module.collect_bundle(self.plan, {LANE: self.root}, self.out, **kwargs)


def reseal(root: Path) -> None:
    """Recompute every listed digest the way a forger who edits the manifest would."""
    path = root / "manifest.json"
    document = json.loads(path.read_text(encoding="utf-8"))
    for item in document["artifacts"]:
        target = root / item["path"]
        item["length"], item["sha256"] = target.stat().st_size, np_.file_sha256(target)
    pairs = root / "pairs.json"
    document["pairs_sha256"] = np_.file_sha256(pairs)
    for job_id, entry in document["jobs"].items():
        receipt = manifest_module.job_directory(root, job_id) / "receipt.json"
        if receipt.exists():
            entry["receipt_sha256"] = np_.file_sha256(receipt)
    path.write_bytes(np_.canonical_bytes(document))


class BundleTests(unittest.TestCase):
    def setUp(self):
        self.fixture = Fixture(self)
        self.manifest = self.fixture.collect()
        self.out = self.fixture.out

    def copy_bundle(self, name: str) -> Path:
        target = self.fixture.tmp / name
        shutil.copytree(self.out, target)
        return target

    def reason(self, root: Path) -> str:
        with self.assertRaises(BundleError) as caught:
            manifest_module.verify_bundle(root)
        return caught.exception.reason

    def test_bundle_cannot_borrow_an_image_or_pass(self):
        verified = manifest_module.verify_bundle(self.out)
        self.assertEqual(verified.digest, np_.file_sha256(self.out / "manifest.json"))
        pair_ids = sorted(pair["id"] for pair in json.loads((self.out / "pairs.json").read_text("utf-8"))["pairs"])
        first, second = (f"images/after/{identifier}.ppm" for identifier in pair_ids)

        # 1. Swap two valid images: caught by the sealed digests, and, if the manifest is
        # forged to match, by the pair records and receipts that pin each image.
        swapped = self.copy_bundle("swapped")
        a, b = (swapped / first).read_bytes(), (swapped / second).read_bytes()
        (swapped / first).write_bytes(b)
        (swapped / second).write_bytes(a)
        self.assertEqual(self.reason(swapped), "artifact-digest-mismatch")
        reseal(swapped)
        self.assertEqual(self.reason(swapped), "pair-record-mismatch")

        # 2. Flip one byte after seal, in a sealed lane artifact.
        flipped = self.copy_bundle("flipped")
        target = manifest_module.job_directory(flipped, CAPTURE) / "after_a.ppm"
        data = bytearray(target.read_bytes())
        data[-1] ^= 0x01
        target.write_bytes(bytes(data))
        self.assertEqual(self.reason(flipped), "artifact-digest-mismatch")

        # 3. A link that leaves the bundle, and a manifest path that escapes it.
        outside = self.fixture.tmp / "outside.txt"
        outside.write_bytes(b"not part of the evidence\n")
        linked = self.copy_bundle("linked")
        try:
            os.symlink(outside, linked / "images" / "before" / "borrowed.ppm")
        except (OSError, NotImplementedError):
            linked = None  # symlinks need privileges on some hosts; the path escape below still runs
        if linked is not None:
            self.assertEqual(self.reason(linked), "link-outside-roots")
        escaped = self.copy_bundle("escaped")
        document = json.loads((escaped / "manifest.json").read_text("utf-8"))
        document["artifacts"][0]["path"] = "../outside.txt"
        (escaped / "manifest.json").write_bytes(np_.canonical_bytes(document))
        with self.assertRaises(np_.NativeBatchError):
            manifest_module.verify_bundle(escaped)

        # 4. A diagnostic receipt cannot stand in for a required native job.
        forged = self.copy_bundle("forged")
        receipt_path = manifest_module.job_directory(forged, CAPTURE) / "receipt.json"
        receipt = json.loads(receipt_path.read_text("utf-8"))
        receipt["class"] = "diagnostic"
        receipt_path.write_bytes(np_.canonical_bytes(receipt))
        reseal(forged)
        self.assertEqual(self.reason(forged), "receipt-class-mismatch")

        # The intact bundle still verifies, moved or not, and keeps its digest.
        moved = self.fixture.tmp / "elsewhere" / "relocated bundle"
        moved.parent.mkdir()
        shutil.move(str(self.copy_bundle("to-move")), moved)
        self.assertEqual(manifest_module.verify_bundle(moved).digest, verified.digest)
        self.assertEqual(manifest_module.verify_bundle(self.out).digest, verified.digest)

    def test_correct_pair_stays_pending_until_reviewed(self):
        result = self.manifest["issues"]["2227"]
        self.assertEqual(result["state"], "pending_review")
        self.assertFalse(result["passed"])
        self.assertEqual(len(result["pending_pairs"]), 2)
        self.assertEqual(self.manifest["verdict"]["exit_code"], manifest_module.EXIT_INCOMPLETE)

    def test_decisions_need_a_reason_and_complete_review_reaches_pass(self):
        identifiers = [p["id"] for p in json.loads((self.out / "pairs.json").read_text("utf-8"))["pairs"]]
        with self.assertRaises(np_.NativeBatchError):
            Fixture(self).collect(decisions={identifiers[0]: {"decision": "approved", "reason": ""}})
        approved = {i: {"decision": "approved", "reason": "terrain shading differs as planned",
                        "reviewer": "owner-1"} for i in identifiers}
        again = Fixture(self)
        manifest = again.collect(decisions=approved)
        self.assertEqual(manifest["issues"]["2227"]["state"], "pass")
        self.assertFalse(manifest["issues"]["2227"]["passed"])  # machine check only
        self.assertEqual(manifest["verdict"]["exit_code"], manifest_module.EXIT_OK)
        verified = manifest_module.verify_bundle(again.out)
        approval = {"schema": manifest_module.APPROVAL_SCHEMA, "bundle_sha256": verified.digest,
                    "review_sha256": manifest_module.review_digest(again.out), "candidate": CANDIDATE,
                    "issues": [2227], "reviewer": {"id": "owner-1", "role": "owner"},
                    "decision": "approve", "reason": "reviewed"}
        signoff, code = manifest_module.sign_bundle(again.out, approval, again.tmp / "signed")
        self.assertEqual(code, manifest_module.EXIT_OK)
        self.assertTrue(signoff["issues"]["2227"]["passed"])
        manifest_module.verify_bundle(again.tmp / "signed")
        # An untrusted reviewer, or an approval for another digest, never passes.
        untrusted = dict(approval, reviewer={"id": "someone", "role": "owner"})
        _, code = manifest_module.sign_bundle(again.out, untrusted, again.tmp / "untrusted")
        self.assertEqual(code, manifest_module.EXIT_INCOMPLETE)
        with self.assertRaises(BundleError):
            manifest_module.sign_bundle(again.out, dict(approval, bundle_sha256="0" * 64),
                                        again.tmp / "other")

    def test_rejected_pair_is_a_hard_failure(self):
        identifiers = [p["id"] for p in json.loads((self.out / "pairs.json").read_text("utf-8"))["pairs"]]
        other = Fixture(self)
        manifest = other.collect(decisions={identifiers[0]: {"decision": "rejected", "reason": "wrong shading"}})
        self.assertEqual(manifest["issues"]["2227"]["state"], "fail")
        self.assertEqual(manifest["verdict"]["exit_code"], manifest_module.EXIT_INVALID)

    def test_missing_job_evidence_is_blocked_not_zero(self):
        other = Fixture(self)
        target = proc.job_dir(other.root, CAPTURE)
        for entry in (target, *target.rglob("*")):
            os.chmod(entry, stat.S_IWRITE | stat.S_IREAD | (stat.S_IEXEC if entry.is_dir() else 0))
        shutil.rmtree(target)
        manifest = other.collect()
        self.assertEqual(manifest["jobs"][CAPTURE]["state"], "blocked")
        self.assertEqual(manifest["issues"]["2227"]["state"], "blocked")
        self.assertIn(CAPTURE, manifest["missing"])
        manifest_module.verify_bundle(other.out)

    def test_publication_is_atomic_and_refuses_stale_output(self):
        with self.assertRaises(BundleError) as caught:
            self.fixture.collect()
        self.assertEqual(caught.exception.reason, "stale-output")
        other = Fixture(self)
        with self.assertRaises(BundleError):
            other.collect(decisions={"pnotapair": {"decision": "approved", "reason": "x"}})
        self.assertFalse(other.out.exists())

    def test_dry_bundle_cannot_emit_a_native_pass(self):
        fixtures = np_.load_family("file_verify").dry_fixtures()
        inputs = dict(fixtures["inputs"], schema=np_.INPUTS_SCHEMA, candidate=np_.ZERO_SHA,
                      reviewers={"owner-1": "owner"})
        plan = np_.build_plan(inputs, mode="dry", families=("file_verify",), required_families=())
        tmp = Path(tempfile.mkdtemp(prefix="native dry "))
        self.addCleanup(shutil.rmtree, tmp, True)
        sample = tmp / "sample.bin"
        sample.write_bytes(b"native evidence fixture\n")
        bindings = proc.Bindings({"schema": proc.BINDINGS_SCHEMA, "files": {"fixtures/sample.bin": str(sample)}})
        statuses = proc.run_lane(plan, "dry-linux", "s01", tmp / "root", bindings)
        self.assertEqual(list(statuses.values()), ["completed"])
        out = tmp / "bundle"
        manifest = manifest_module.collect_bundle(plan, {"dry-linux": tmp / "root"}, out)
        result = manifest["issues"]["2227"]
        self.assertEqual(result["state"], "blocked")
        self.assertFalse(result["passed"])
        self.assertEqual(manifest["verdict"]["exit_code"], manifest_module.EXIT_INCOMPLETE)
        verified = manifest_module.verify_bundle(out)
        approval = {"schema": manifest_module.APPROVAL_SCHEMA, "bundle_sha256": verified.digest,
                    "review_sha256": manifest_module.review_digest(out), "candidate": np_.ZERO_SHA,
                    "issues": [2227], "reviewer": {"id": "owner-1", "role": "owner"}, "decision": "approve"}
        signoff, code = manifest_module.sign_bundle(out, approval, tmp / "signed")
        self.assertEqual(code, manifest_module.EXIT_INCOMPLETE)
        self.assertFalse(signoff["issues"]["2227"]["passed"])

    def test_review_index_escapes_everything_and_thumbnails_are_png(self):
        other = Fixture.__new__(Fixture)  # build with a hostile scene name
        self.addCleanup(np_._FAMILY_CACHE.pop, FAMILY, None)
        install_family(scene_a="<script>alert(1)</script>&\"x\"")
        other.tmp = Path(tempfile.mkdtemp(prefix="native hostile "))
        self.addCleanup(shutil.rmtree, other.tmp, True)
        inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
                  "lanes": {LANE: {"platform": "linux", "roles": {
                      "client": {"requirement": "required", "sha256": self.fixture.digest},
                      "python": {"requirement": "required"}}}}, "families": {FAMILY: {}}}
        plan = np_.build_plan(inputs, families=(FAMILY,), required_families=(FAMILY,))
        exe = other.tmp / "luminumbra_client_app"
        exe.write_bytes(b"client\n")
        bindings = proc.Bindings({"schema": proc.BINDINGS_SCHEMA, "executables": {
            f"{LANE}/client": str(exe), f"{LANE}/python": sys.executable}})
        proc.run_lane(plan, LANE, "s01", other.tmp / "batch", bindings, Painter())
        manifest_module.collect_bundle(plan, {LANE: other.tmp / "batch"}, other.tmp / "bundle")
        index = (other.tmp / "bundle" / "review" / "index.html").read_text("utf-8")
        self.assertNotIn("<script>", index)
        self.assertIn("&lt;script&gt;", index)
        thumb = next((other.tmp / "bundle" / "review" / "thumbs").iterdir())
        self.assertEqual(images.png_size(thumb.read_bytes()), (WIDTH, HEIGHT))

    def test_bundle_carries_no_host_paths(self):
        needle = str(self.fixture.tmp).encode("utf-8")
        for name in manifest_module.scan_tree(self.out):
            if name.endswith((".json", ".html")):
                self.assertNotIn(needle, (self.out / name).read_bytes(), name)


class ImagePairTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="native pair "))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        for slot, seed in (("before", 1), ("after", 2)):
            (self.tmp / "images" / slot).mkdir(parents=True)
            (self.tmp / "images" / slot / "x.ppm").write_bytes(ppm(seed))

    def spec(self) -> dict:
        spec = pair_spec("a")
        for slot in images.SLOTS:
            spec[slot]["path"] = f"images/{slot}/x.ppm"
            del spec[slot]["artifact"]
        return spec

    def pair(self, spec=None):
        return images.pair_images(spec or self.spec(), lambda relative: self.tmp / relative)

    def refused(self, spec=None) -> str:
        with self.assertRaises(images.ImageError) as caught:
            self.pair(spec)
        return caught.exception.reason

    def test_correct_pair_is_pending(self):
        record = self.pair()
        self.assertEqual(record["decision"]["decision"], "pending")
        self.assertEqual(images.pair_state(record), "pending_review")
        self.assertFalse(record["identical"])

    def test_wrong_dimensions(self):
        (self.tmp / "images" / "after" / "x.ppm").write_bytes(ppm(2, 8, 8))
        self.assertEqual(self.refused(), "wrong-dimensions")

    def test_truncated_and_padded_p6(self):
        (self.tmp / "images" / "after" / "x.ppm").write_bytes(ppm(2)[:-5])
        self.assertEqual(self.refused(), "truncated-p6")
        (self.tmp / "images" / "after" / "x.ppm").write_bytes(ppm(2) + b"\0")
        self.assertEqual(self.refused(), "trailing-p6-bytes")

    def test_not_p6(self):
        (self.tmp / "images" / "after" / "x.ppm").write_bytes(b"P3\n16 12\n255\n")
        self.assertEqual(self.refused(), "bad-p6-header")
        (self.tmp / "images" / "after" / "x.ppm").write_bytes(b"P6\n16 12\n65535\n" + bytes(16 * 12 * 6))
        self.assertEqual(self.refused(), "bad-p6-header")

    def test_swapped_frames(self):
        spec = self.spec()
        spec["before"]["path"], spec["after"]["path"] = spec["after"]["path"], spec["before"]["path"]
        self.assertEqual(self.refused(spec), "swapped-frames")
        spec = self.spec()
        spec["before"]["capture"]["side"] = "after"
        self.assertEqual(self.refused(spec), "swapped-frames")

    def test_mismatched_camera(self):
        spec = self.spec()
        spec["after"]["capture"]["fov"] = 90
        self.assertEqual(self.refused(spec), "mismatched-camera")
        spec = self.spec()
        spec["before"]["capture"]["pose"] = "p9"
        self.assertEqual(self.refused(spec), "mismatched-camera")

    def test_same_build_and_wrong_station(self):
        spec = self.spec()
        spec["after"]["build"] = spec["before"]["build"]
        self.assertEqual(self.refused(spec), "same-build")
        spec = self.spec()
        spec["after"]["capture"]["station"] = "b"
        self.assertEqual(self.refused(spec), "pair-key-mismatch")

    def test_header_comments_and_png_round_trip(self):
        width, height, offset = images.parse_p6_header(b"P6\n# note\n3 2\n255\n")
        self.assertEqual((width, height), (3, 2))
        small = images.png_bytes(4, 2, bytes(range(24)))
        self.assertEqual(images.png_size(small), (4, 2))
        raw = zlib.decompress(small[small.index(b"IDAT") + 4:small.index(b"IEND") - 8])
        self.assertEqual(raw[0], 0)
        self.assertEqual(raw[1:13], bytes(range(12)))
        damaged = bytearray(small)
        damaged[-20] ^= 0xFF
        with self.assertRaises(images.ImageError):
            images.png_size(bytes(damaged))
        self.assertEqual(struct.unpack(">I", small[8:12])[0], 13)

    def test_thumbnails_are_bounded(self):
        big = self.tmp / "big.ppm"
        big.write_bytes(ppm(3, 1000, 600))
        data = images.thumbnail_png(big, 100)
        width, height = images.png_size(data)
        self.assertLessEqual(max(width, height), 100)


if __name__ == "__main__":
    unittest.main()
