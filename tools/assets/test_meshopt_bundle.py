"""Offline release and import controls, including a stream independent of our encoder."""

import argparse
from dataclasses import replace
import hashlib
import json
import os
import runpy
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
import meshopt_bundle
from validate_glb import Validator, parse_glb_bytes, report_for_path
from test_part_admission import part, surface, texture, with_targets
from fixtures.make_fixtures import GlbBuilder, make_document, write_garden, write_glb

EXT = "EXT_meshopt_compression"
KHR = "KHR_mesh_quantization"
PROCESSOR = None
CHECKER = None


def compressed():
    doc, _ = make_document(skinned=False)
    builder = GlbBuilder()
    builder.accessor("h", [0, 0, 0, 0, 32767, 0, 0, 0, 0, 32767, 0, 0],
                     "VEC3", 5122, count=3, normalized=True)
    builder.accessor("b", [0, 0, 127, 0] * 3, "VEC3", 5120, count=3, normalized=True)
    builder.accessor("H", [0, 0, 65535, 0, 0, 65535], "VEC2", 5123, count=3, normalized=True)
    builder.views[0]["byteStride"] = 8
    builder.views[1]["byteStride"] = 4
    builder.accessors[0].update(min=[0, 0, 0], max=[32767, 32767, 0])
    # Sequence v1, baseline 0, deltas 0,+1,+1 and the four-byte tail.
    stream = bytes.fromhex("d1 00 04 04 00 00 00 00")
    payload = dict(buffer=0, byteOffset=len(builder.binary), byteLength=len(stream),
                   mode="INDICES", count=3, byteStride=2)
    builder.views.append(dict(buffer=1, byteLength=6, extensions={EXT: payload}))
    builder.accessors.append(dict(bufferView=3, componentType=5123, count=3, type="SCALAR"))
    doc.update(bufferViews=builder.views, accessors=builder.accessors,
               extensionsUsed=[EXT, KHR], extensionsRequired=[EXT, KHR])
    doc["buffers"].append(dict(byteLength=6, extensions={EXT: {"fallback": True}}))
    return doc, bytes(builder.binary) + stream


class MeshoptBundle(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Plain unittest discovery over tools/assets imports this module without
        # --processor; the dedicated MeshoptBundle CTest always passes it.
        if PROCESSOR is None:
            raise unittest.SkipTest("needs --processor (run by the MeshoptBundle CTest)")

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name)
        self.source = self.base / "part.glb"
        self.output = self.base / "part.lmesh"

    def check(self, fixture, reason=None, native_reason=None):
        write_glb(self.source, *fixture)
        self.output.unlink(missing_ok=True)
        env = dict(os.environ, LUMINUMBRA_ASSET_PROCESSOR=str(PROCESSOR))
        validator = subprocess.run([sys.executable, "-I", "-B", parts.ROOT / "tools/blender/validate_glb.py",
                                    "--profile", "kit", self.source], capture_output=True, env=env)
        native = subprocess.run([PROCESSOR, self.source, self.output, "--kit"], capture_output=True)
        report = json.loads(validator.stdout)
        expected = int(reason is not None)
        self.assertEqual((validator.returncode, native.returncode), (expected, expected),
                         (report["findings"], native.stderr))
        self.assertEqual(self.output.exists(), reason is None)
        if reason:
            self.assertIn(reason, str(report["findings"]))
            self.assertIn(native_reason or reason, native.stderr.decode())

    def test_independent_stream(self):
        self.check(make_document(skinned=False))
        original = self.output.read_bytes()
        self.check(compressed())
        self.assertEqual(self.output.read_bytes(), original)

    def test_independent_extensions(self):
        # Just quantization with ordinary uncompressed indices.
        doc, binary = compressed()
        doc["buffers"].pop()
        doc["extensionsUsed"] = doc["extensionsRequired"] = [KHR]
        doc["bufferViews"][3] = dict(buffer=0, byteOffset=len(binary) - 8, byteLength=6)
        self.check((doc, binary[:-8] + struct.pack("<3H", 0, 1, 2)))
        expected = self.output.read_bytes()
        # Just compression with float vertices and an embedded fallback.
        # A v1 triangle referencing three new vertices uses code F0 and table entry 00.
        doc, binary = make_document(skinned=False)
        doc["extensionsUsed"] = [EXT]
        stream = bytes.fromhex("e1 f0") + bytes(16)
        doc["bufferViews"][3]["extensions"] = {EXT: dict(
            buffer=0, byteOffset=len(binary) + 2, byteLength=len(stream),
            mode="TRIANGLES", count=3, byteStride=2, filter="NONE")}
        # Poison the fallback to prove that index validation sees the decoded bytes.
        self.check((doc, binary[:-6] + bytes([255]) * 8 + stream))
        self.assertEqual(self.output.read_bytes(), expected)

    def test_corrupt_and_unsupported(self):
        doc, binary = compressed()
        self.check((doc, binary[:-8] + b"!" + binary[-7:]), "meshopt.stream")
        doc["bufferViews"][3]["extensions"][EXT]["filter"] = "FUTURE"
        self.check((doc, binary), "meshopt.filter")

    def transcode(self, fixture):
        write_glb(self.source, *fixture)
        path = self.base / "encoded.glb"
        subprocess.run([PROCESSOR, self.source, path, "--encode-kit"], check=True)
        return path

    def test_lossless_fallback_and_rounding(self):
        doc, _ = make_document(skinned=False)
        builder = GlbBuilder()
        builder.accessor("f", [0, 0, 0, 4.5, 0, 0, 0, 1, 0], "VEC3", 5126, count=3)
        builder.accessor("f", [0, 0, 1] * 3, "VEC3", 5126, count=3)
        builder.accessor("f", [-3, 0, 1, 0, 0, 2.5], "VEC2", 5126, count=3)
        builder.accessor("H", [0, 1, 2], "SCALAR", 5123, count=3)
        tangent = builder.accessor("f", [-.5, .8660254, 0, -1] * 3, "VEC4", 5126, count=3)
        doc["meshes"][0]["primitives"][0]["attributes"]["TANGENT"] = tangent
        doc.update(bufferViews=builder.views, accessors=builder.accessors)
        path = self.transcode((doc, bytes(builder.binary)))
        before = Validator(self.source, *parse_glb_bytes(self.source.read_bytes()), "kit")
        after = Validator(path, *parse_glb_bytes(path.read_bytes(), kit=True, processor=PROCESSOR), "kit")
        for ref in (0, 2, 3):
            self.assertEqual(before.read_accessor(ref), after.read_accessor(ref))
        # The first component is an exact half-step and must round away from zero.
        first = after.read_accessor(tangent)[0]
        self.assertAlmostEqual(first[0], -16384 / 32767, places=7)
        self.assertLessEqual(abs(first[1] - .8660254), .0000153)
        self.assertEqual(tuple(first[2:]), (0, -1))

    def test_stream_contract(self):
        for key, value, reason in (
            ("byteOffset", -1, "bounds"), ("byteLength", 400, "bounds"),
            ("count", 0, "length"), ("count", 2**61, "bounds"),
            ("mode", "MESHLETS", "mode"), ("buffer", 1, "source"),
            ("filter", "OCTAHEDRAL", "filter"), ("byteLength", 7, "stream"),
        ):
            with self.subTest(field=key, value=value):
                doc, binary = compressed()
                doc["bufferViews"][3]["extensions"][EXT][key] = value
                self.check((doc, binary), "meshopt." + reason)
        doc, binary = compressed()
        doc["buffers"][1]["uri"] = "external.bin"
        self.check((doc, binary), "meshopt.fallback")
        doc, binary = compressed()
        doc["accessors"][1]["normalized"] = False
        self.check((doc, binary), "meshopt.quantization")
        doc, binary = compressed()
        doc["accessors"][3]["componentType"] = 5125
        self.check((doc, binary), "meshopt.indices")

    def test_decoded_index_and_finish_are_checked(self):
        doc, binary = compressed()
        # The stream decodes successfully to 0,1,3. There are only three vertices.
        self.check((doc, binary[:-5] + b"\x08" + binary[-4:]), "index.range", "Invalid glTF")
        original = texture(part(surface()), "metallicRoughnessTexture", [(0, 255, 0)])
        path = self.transcode(original)
        self.check(parse_glb_bytes(path.read_bytes(), kit=True, processor=PROCESSOR))
        self.assertEqual(report_for_path(path, "kit", processor=PROCESSOR)[1], 0)
        subprocess.run([PROCESSOR, path, self.output, "--kit"], check=True)
        dark = texture(part(surface()), "metallicRoughnessTexture", [(0, 10, 0)])
        path = self.transcode(dark)
        report, status = report_for_path(path, "kit", processor=PROCESSOR)
        self.assertEqual(status, 1)
        self.assertIn("material.roughness", str(report["findings"]))
        refused = subprocess.run([PROCESSOR, path, self.output, "--kit"], capture_output=True)
        self.assertEqual(refused.returncode, 1)
        self.assertIn(b"material.roughness", refused.stderr)

    def test_geometry_error_and_size(self):
        doc, _ = make_document(skinned=False)
        n = 32
        grid = [(x, y) for y in range(n) for x in range(n)]
        pos = [v for x, y in grid for v in (x / 19 - .8, y / 21 - .7, .123456)]
        uv = [v for x, y in grid for v in (x / 31, y / 31)]
        indices = []
        for y in range(n - 1):
            for x in range(n - 1):
                a = n * y + x
                indices.extend([a, a + 1, a + n, a + n, a + 1, a + n + 1])
        b = GlbBuilder()
        b.accessor("f", pos, "VEC3", 5126, count=len(grid))
        b.accessor("f", [.36, -.48, .8] * len(grid), "VEC3", 5126, count=len(grid))
        b.accessor("f", uv, "VEC2", 5126, count=len(grid))
        b.accessor("H", indices, "SCALAR", 5123, count=len(indices))
        doc.update(bufferViews=b.views, accessors=b.accessors)
        path = self.transcode((doc, bytes(b.binary)))
        self.assertLess(path.stat().st_size, self.source.stat().st_size)
        print(f"Grid GLB bytes {self.source.stat().st_size} -> {path.stat().st_size}")
        self.assertEqual(report_for_path(path, "ordinary")[1], 1)
        self.assertEqual(report_for_path(path, "kit", processor=PROCESSOR)[1], 0)
        before = Validator(self.source, *parse_glb_bytes(self.source.read_bytes()), "kit")
        after = Validator(path, *parse_glb_bytes(path.read_bytes(), kit=True, processor=PROCESSOR), "kit")
        for ref, limit in enumerate((.0000153, .0000153, .0000077)):
            errors = [abs(a - b) for u, v in zip(before.read_accessor(ref), after.read_accessor(ref), strict=True)
                      for a, b in zip(u, v, strict=True)]
            self.assertGreater(max(errors), 0)
            self.assertLessEqual(max(errors), limit)
        self.assertEqual(before.read_accessor(3), after.read_accessor(3))
        subprocess.run([PROCESSOR, path, self.output, "--kit"], check=True)
        info = parts.mesh_info(self.output.read_bytes())
        self.assertEqual(info["vertices"], len(grid))
        self.assertEqual(info["triangles"], len(indices) // 3)

    def test_morph_and_skinned(self):
        for fixture, profile, suffix in ((with_targets(1), "morph", ".lmorph"),
                                         (make_document(skinned=True), "kit", ".lmesh")):
            with self.subTest(profile=profile):
                path = self.transcode(fixture)
                report, status = report_for_path(path, profile, processor=PROCESSOR)
                self.assertEqual(status, 0, report)
                results = []
                for source in (self.source, path):
                    output = source.with_suffix(suffix)
                    subprocess.run([PROCESSOR, source, output, "--kit"], check=True)
                    results.append(output.read_bytes())
                self.assertEqual(results[0], results[1])

    def test_morph_budget_without_static_compilation(self):
        kit = parts.catalog()[parts.FIXTURE]
        manifest = json.loads((parts.ROOT / "test/fixtures/world_content/prop_kit.json").read_bytes())
        part = manifest["parts"][0]
        part["prop"].pop("fracture")
        del manifest["fracture_sidecars"]
        part["prop"]["morph"] = True
        part["lods"] = [dict(level=0, glb="part.glb")]
        doc, data = with_targets(1)
        doc["bufferViews"][3].update(byteOffset=len(data), byteLength=6 * 12001)
        doc["accessors"][3]["count"] = 3 * 12001
        write_glb(self.source, doc, data + struct.pack("<3H", 0, 1, 2) * 12001)
        manifest["glbs"] = {"part.glb": parts.file_digest(self.source)}
        path = self.base / parts.MANIFEST
        for role in ("placed", "held"):
            part["detail_role"] = role
            path.write_bytes(meshopt_bundle.canonical(manifest))
            candidate = replace(kit, members={p.name: meshopt_bundle.identity(p) for p in (path, self.source)},
                                morphs=frozenset({"part.glb"}), part_sound=None,
                                world_content_sha256=parts.file_digest(path))
            if role == "placed":
                with self.assertRaisesRegex(ValueError, "triangle budget exceeded tin_cup LOD0 limit 12000"):
                    parts.admit(candidate, self.base, None, PROCESSOR)
            else:
                parts.admit(candidate, self.base, None, PROCESSOR)

    def test_prop_bundle(self):
        # A v2 prop-only delivery has no biome projection. Its manifest pin
        # covers the material, placement, socket and collision records too.
        library = self.base / "library"
        manifests = library / "manifests"
        manifests.mkdir(parents=True)
        key = "salvage-v2"
        doc = json.loads((parts.ROOT / "test/fixtures/world_content/prop_kit.json").read_bytes())
        prop = doc["parts"][0]["prop"]
        del doc["glbs"][prop.pop("fracture")]
        del doc["fracture_sidecars"]
        prop["morph"] = True
        source = self.base / "source"
        source.mkdir()
        for name in doc["glbs"]:
            write_glb(source / name, *with_targets(1))
            doc["glbs"][name] = parts.file_digest(source / name)
        manifest = meshopt_bundle.canonical(doc)
        (source / parts.MANIFEST).write_bytes(manifest)
        (manifests / (key + ".json")).write_bytes(manifest)
        archive = self.base / "source.zip"
        parts.pack(source, archive)
        pin = {"members": {path.name: meshopt_bundle.identity(path) for path in source.iterdir()},
               "world_content_sha256": hashlib.sha256(manifest).hexdigest()}
        bundle = dict(meshopt_bundle.identity(archive), url=parts.release_url(key))
        (library / "pins.json").write_bytes(meshopt_bundle.canonical({key: pin}))
        (library / "bundles.json").write_bytes(meshopt_bundle.canonical({key: bundle}))
        kit = parts.catalog(library)[key]
        self.assertEqual(kit.morphs, set(doc["glbs"]))
        output = self.base / "encoded.zip"
        result = subprocess.run([sys.executable, "-I", "-B", parts.ROOT / "tools/assets/meshopt_bundle.py",
                                 key, output, "--library", library, "--cache", self.base / "cache",
                                 "--archive", archive, "--offline", "--processor", PROCESSOR],
                                check=True, stdout=subprocess.PIPE)
        report = json.loads(result.stdout)
        with zipfile.ZipFile(output) as bundle:
            encoded = json.loads(bundle.read(parts.MANIFEST))
        self.assertEqual(encoded["parts"], doc["parts"])
        self.assertNotEqual(encoded["glbs"], doc["glbs"])
        if CHECKER:
            candidate = replace(kit, archive=meshopt_bundle.identity(output), members=report["members"],
                                world_content_sha256=hashlib.sha256(meshopt_bundle.canonical(encoded)).hexdigest())
            tree = parts.fetch(candidate, self.base / "tree", self.base / "cache",
                               archive=output, offline=True, processor=PROCESSOR)
            parts.admit(candidate, tree, CHECKER, PROCESSOR)
            refused = subprocess.run([CHECKER, "--admit", tree, kit.world_content_sha256], capture_output=True)
            self.assertIn(b"asset kit digest mismatch", refused.stderr)

    def test_growth_order_stages_keep_their_reviewed_bytes(self):
        source = self.base / "garden"
        source.mkdir()
        manifest = write_garden(source, *make_document(skinned=False))
        members = {p.name: meshopt_bundle.identity(p) for p in source.iterdir()}
        kit = parts.Kit("garden-v1", {"size": 0}, members, parts.file_digest(manifest))
        output = self.base / "garden.zip"
        report = meshopt_bundle.encode(kit, source, output, PROCESSOR)
        with zipfile.ZipFile(output) as archive:
            glbs = json.loads(manifest.read_bytes())["glbs"]
            self.assertEqual(json.loads(archive.read(parts.MANIFEST))["glbs"], glbs)
            self.assertEqual(len(glbs), 5)
            for name in glbs:
                self.assertEqual(archive.read(name), (source / name).read_bytes())
                self.assertEqual(report["members"][name], members[name])

    def test_growth_order_rejects_compressed_indices(self):
        manifest = write_garden(self.base, *make_document(skinned=False))
        path = self.base / "adult.glb"
        doc, binary = parse_glb_bytes(path.read_bytes())
        # Valid sequence for 0, 1, 2 with the same triangle in the embedded fallback.
        stream = bytes.fromhex("d1 00 04 04 00 00 00 00")
        doc["extensionsUsed"] = [EXT]
        doc["bufferViews"][3]["extensions"] = {EXT: dict(
            buffer=0, byteOffset=len(binary), byteLength=len(stream),
            mode="INDICES", count=3, byteStride=2)}
        write_glb(path, doc, binary + stream)
        kit = json.loads(manifest.read_bytes())
        kit["glbs"][path.name] = parts.file_digest(path)
        manifest.write_bytes(meshopt_bundle.canonical(kit))
        report, status = report_for_path(path, "kit", processor=PROCESSOR, grows=True)
        self.assertEqual(status, 1)
        self.assertEqual(report["findings"][0]["rule_id"], "plant.order_compressed")
        result = subprocess.run([PROCESSOR, path, self.output, "--kit", "--plant-manifest",
                                 manifest], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("plant.order_compressed", result.stderr)
        self.assertFalse(self.output.exists())

    def test_fracture_members_retain_their_exact_reviewed_bytes(self):
        fixtures = parts.ROOT / "test/fixtures"
        source = self.base / "wall"
        runpy.run_path(str(fixtures / "world_content/make_glbs.py"))["main"](source)
        (source / "readback.glb").unlink()
        mesh, sidecar = runpy.run_path(str(fixtures / "fracture/make_fracture_fixture.py"))["generate"](source)
        (source / parts.MANIFEST).write_bytes((fixtures / "world_content/prop_kit.json").read_bytes())
        members = {p.name: meshopt_bundle.identity(p) for p in source.iterdir()}
        kit = replace(parts.catalog()[parts.FIXTURE], members=members)
        output = self.base / "wall.zip"
        report = meshopt_bundle.encode(kit, source, output, PROCESSOR)
        with zipfile.ZipFile(output) as archive:
            for path in (mesh, sidecar):
                self.assertEqual(archive.read(path.name), path.read_bytes())
                self.assertEqual(report["members"][path.name], members[path.name])
            self.assertNotEqual(archive.read("near.glb"), (source / "near.glb").read_bytes())

    def test_pinned_bundle(self):
        kit = parts.catalog()[parts.FIXTURE]
        source = parts.fetch(kit, self.base / "source", self.base / "cache",
                             archive=parts.fixture_archive(self.base), offline=True)
        a, b = self.base / "one.zip", self.base / "two.zip"
        report = meshopt_bundle.encode(kit, source, a, PROCESSOR)
        self.assertEqual(report, meshopt_bundle.encode(kit, source, b, PROCESSOR))
        self.assertEqual(a.read_bytes(), b.read_bytes())
        self.assertLess(report["after_bytes"], report["before_bytes"])
        # Pin every encoded member byte across hosts; ZIP_DEFLATED framing varies across zlib builds.
        self.assertEqual(report["members"], {
            "far.glb": {"size": 1832, "sha256": "8d3065967ffff7fef800b440ff24190d8f7a9a45995eca031116ffb8421d9d2f"},
            "manifest.json": {"size": 1852, "sha256": "f5835ed9f67d93a84e381a2c5ab0da82e667c2b285a9bd436224dd7609967639"},
            "near.glb": {"size": 1840, "sha256": "a6c9349d8765aa8c75c4a33af7fb12c25fe3d06d938442f3ce2e9b535320a5f8"},
        })
        candidate = replace(kit, archive=meshopt_bundle.identity(a), members=report["members"],
                            world_content_sha256="be30e0d1746d564353a223fd8dea5efec3d30443297176e4e1636c6aa3ce6dd3")
        root, cache = self.base / "tree", self.base / "encoded"
        tree = parts.fetch(candidate, root, cache, archive=a, offline=True, processor=PROCESSOR)
        if CHECKER:
            parts.admit(candidate, tree, CHECKER, PROCESSOR)
        self.assertEqual(parts.fetch(candidate, root, cache, offline=True, processor=PROCESSOR), tree)
        manifest = json.loads((tree / parts.MANIFEST).read_bytes())
        for name, digest in manifest["glbs"].items():
            data = (tree / name).read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(), digest)
            self.assertIn(EXT.encode(), data)
            self.assertIn(KHR.encode(), data)
        # Alter a stream and match the ZIP pin only. Member verification precedes decode.
        path = tree / "near.glb"
        data = bytearray(path.read_bytes())
        offset = 28 + struct.unpack_from("<I", data, 12)[0]
        data[offset] = 0
        path.write_bytes(data)
        bad = self.base / "corrupt.zip"
        parts.pack(tree, bad)
        candidate = replace(candidate, archive=meshopt_bundle.identity(bad))
        with self.assertRaisesRegex(ValueError, "near.glb.*SHA-256 mismatch"):
            parts.fetch(candidate, root, cache, archive=bad, offline=True, processor=PROCESSOR)
        # Even a fully re-pinned malformed stream cannot enter the cache.
        manifest["glbs"][path.name] = parts.file_digest(path)
        (tree / parts.MANIFEST).write_bytes(meshopt_bundle.canonical(manifest))
        bad = self.base / "repinned.zip"
        parts.pack(tree, bad)
        candidate = replace(candidate, archive=meshopt_bundle.identity(bad),
                            members={name: meshopt_bundle.identity(tree / name) for name in kit.members})
        with self.assertRaisesRegex(ValueError, "meshopt.stream"):
            parts.fetch(candidate, root, cache, archive=bad, offline=True, processor=PROCESSOR)
        self.assertFalse((cache / (candidate.archive["sha256"] + ".zip")).exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--processor", type=Path, required=True)
    parser.add_argument("--checker", type=Path)
    args, rest = parser.parse_known_args()
    PROCESSOR = args.processor.resolve()
    CHECKER = args.checker
    unittest.main(argv=[sys.argv[0], *rest])
