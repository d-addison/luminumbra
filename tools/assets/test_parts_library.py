"""Network-free controls for the reviewed parts library."""

from dataclasses import replace
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import sys
import tempfile
import unittest
from unittest import mock
import warnings
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
from fixtures.make_fixtures import make_document, write_glb


def identity(path):
    return {"size": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}


class SkinReadbackTest(unittest.TestCase):
    def test_compact_skin_palettes(self):
        # Independent wire fixture with one joint, three vertices per level.
        header = struct.pack("<4s4I4f", b"LMS2", 2, 3, 3, 1, 0, 0, 0, 1)
        vertex = struct.pack("<8f8B", *([0] * 12), 255, 0, 0, 0)
        geometry = vertex * 3 + struct.pack("<3I", 0, 1, 2)
        identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
        joint = struct.pack("<Ii26f", 1, -1, *identity, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1)
        base = header + geometry + joint + struct.pack("<2I", 0, 4)
        level = struct.pack("<4I", 1, 3, 3, 0) + geometry
        data = base + level * 3
        self.assertEqual(parts.mesh_info(data)["body"], {"role": "player", "triangles": [1] * 4})
        for damaged in (data[:-1], data + b"x", base + level * 2,
                        base + level * 2 + struct.pack("<4I", 1, 3, 3, 1) + geometry,
                        data[:-16] + bytes([128, 127, 0, 0]) + data[-12:]):
            with self.assertRaises(ValueError):
                parts.mesh_info(damaged)

        # A morph body keeps the complete v2 chain ahead of the shared target table.
        prefix = data[:4] + struct.pack("<I", 3) + data[8:]
        table = struct.pack("<I64sf", 1, b"Jaw", 0.25)
        deltas = struct.pack("<6f", 0.25, 0, 0, 0, 0, 0) * 3
        body = prefix + table + deltas * 4
        info = parts.mesh_info(body)
        self.assertEqual(info["body"], parts.mesh_info(data)["body"])
        self.assertEqual(info["morph"]["names"], ["Jaw"])
        single = prefix[:len(header + geometry + joint)] + struct.pack("<2I", 0xffffffff, 1)
        self.assertEqual(parts.mesh_info(single + table + deltas)["morph"], info["morph"])
        for damaged in (prefix, body[:-1], body + b"x", data + table + deltas * 4,
                        body[:-4] + struct.pack("<f", float("nan")),
                        prefix[:-16] + bytes([128, 127, 0, 0]) + prefix[-12:] + table + deltas * 4):
            with self.assertRaises(ValueError):
                parts.mesh_info(damaged)
        clip = struct.pack("<4sIIf5I4f", b"LANM", 3, 1, 1, info["morph"]["signature"],
                           3, 2, 1, 2, 0, 1, 0.25, 0.75)
        self.assertEqual(parts.clip_info(clip, [1], info["morph"])["version"], 3)
        with self.assertRaises(ValueError):
            parts.clip_info(clip, [1])
        with self.assertRaises(ValueError):
            parts.clip_info(clip[:-4] + struct.pack("<f", 2), [1], info["morph"])


class AtlasCoverTest(unittest.TestCase):
    def test_each_scatter_part_has_two_distinct_rooted_shapes(self):
        common = parts.ROOT / "data/common"
        scatter = json.loads((common / "atlas_content.json").read_text(encoding="utf-8"))["scatter"]
        profiles = json.loads((common / "foliage/scatter_set.json").read_text(encoding="utf-8"))["cover"]["profiles"]
        self.assertEqual(len(scatter), 9)
        self.assertEqual({key: value["part"] for key, value in profiles.items()}, scatter)
        for key, profile in profiles.items():
            with self.subTest(key=key):
                cards = profile["variants"]
                self.assertGreaterEqual(len({(c["half_width"], c["height"]) for c in cards}), 2)
                for card in cards:
                    root, tip = card["wind"]
                    self.assertEqual(root, 0)
                    self.assertTrue(0 <= tip <= 1)


class PartsLibraryTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name).resolve()
        self.cache = self.base / "cache"
        self.root = self.base / "build"
        self.archive = parts.fixture_archive(self.base)
        self.source = self.base / "fixture"
        self.kit = parts.catalog()[parts.FIXTURE]
        self.kit = replace(self.kit, name="atlas-v1", archive=dict(self.kit.archive, url=self.archive.as_uri()))
        environment = mock.patch.dict(os.environ, {"LUMINUMBRA_DEPS_CACHE": ""})
        environment.start()
        self.addCleanup(environment.stop)

    def fetch(self, **options):
        return parts.fetch(self.kit, self.root, self.cache, **options)

    def repack(self, *, add=None):
        # Isolate member checks. Give the mutated ZIP a matching outer identity
        # while leaving all reviewed member and world content pins alone.
        with zipfile.ZipFile(self.archive, "w") as bundle:
            for path in self.source.rglob("*"):
                if path.is_file():
                    bundle.write(path, path.relative_to(self.source).as_posix())
            if add:
                bundle.writestr(add, b"extra")
        self.kit.archive.update(identity(self.archive))

    def refuses(self, reason):
        with self.assertRaisesRegex(ValueError, reason):
            self.fetch()
        self.assertFalse(list(self.root.rglob("*.glb")))
        self.assertFalse(list(self.cache.rglob("*.zip")))

    def test_corrupt_bundle(self):
        # ZIP comments have no effect on the member CRCs.
        with zipfile.ZipFile(self.archive, "a") as bundle:
            bundle.comment = b"tampered"
        self.kit.archive["size"] = self.archive.stat().st_size
        self.refuses("bundle.*SHA-256 mismatch")

    def test_wrong_size(self):
        self.kit.archive["size"] -= 1
        self.refuses("bundle.*exceeds its declared size")

    def test_missing_member(self):
        (self.source / "near.glb").unlink()
        self.repack()
        self.refuses("missing .*near.glb")

    def test_extra_member(self):
        self.repack(add="unlisted.glb")
        self.refuses("extra .*unlisted.glb")

    def test_renamed_member(self):
        (self.source / "far.glb").rename(self.source / "renamed.glb")
        self.repack()
        self.refuses("missing .*far.glb.*extra .*renamed.glb")

    def test_corrupt_glb(self):
        path = self.source / "near.glb"
        path.write_bytes(b"!" + path.read_bytes()[1:])
        self.repack()
        self.refuses("near.glb.*SHA-256 mismatch")

    def test_incoming_manifest_cannot_change_pins(self):
        path = self.source / "manifest.json"
        path.write_bytes(path.read_bytes().replace(b"sound_tuft", b"other_tuft"))
        self.repack()
        self.refuses("manifest.json.*SHA-256 mismatch")

    def test_duplicate_member(self):
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            self.repack(add="near.glb")
        self.refuses("duplicate.*near.glb")

    def test_traversal(self):
        self.repack(add="../outside.glb")
        self.refuses("extra .*outside.glb")
        self.assertFalse(list(self.base.rglob("outside.glb")))

    def test_link(self):
        (self.source / "far.glb").unlink()
        link = zipfile.ZipInfo("far.glb")
        link.create_system = 3
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        self.repack(add=link)
        self.refuses("non-regular.*far.glb")

    def test_reviewed_member_pin_mismatch(self):
        self.kit.members["near.glb"]["sha256"] = "0" * 64
        self.refuses("near.glb.*SHA-256 mismatch")

    def test_catalog_requires_every_reviewed_kit_and_manifest(self):
        library = self.base / "library"
        shutil.copytree(parts.LIBRARY, library)
        (library / "bundles.json").write_bytes(b"{}")
        with self.assertRaisesRegex(ValueError, "bundle index.*missing.*atlas-fixture"):
            parts.catalog(library)
        shutil.copyfile(parts.LIBRARY / "bundles.json", library / "bundles.json")
        manifest = library / "manifests" / (parts.FIXTURE + ".json")
        manifest.write_bytes(manifest.read_bytes() + b" ")
        with self.assertRaisesRegex(ValueError, "committed manifest pin mismatch"):
            parts.catalog(library)

    def test_production_bundles_are_game_releases(self):
        self.assertTrue(parts.release_url("atlas-v1.0.0").startswith(parts.GAME_RELEASES + "/"))
        self.assertTrue(parts.release_url(parts.FIXTURE).startswith(parts.ENGINE_RELEASES + "/"))
        library = self.base / "library"
        shutil.copytree(parts.LIBRARY, library)
        path = library / "bundles.json"
        path.write_bytes(path.read_bytes().replace(b"/luminumbra/releases/", b"/luminumbra-game/releases/"))
        with self.assertRaisesRegex(ValueError, "expected versioned GitHub release URL"):
            parts.catalog(library)
    def test_optional_sound_sidecar_has_an_independent_pin(self):
        library = self.base / "library"
        shutil.copytree(parts.LIBRARY, library)
        sidecar = library / "manifests" / (parts.FIXTURE + ".sound.json")
        sidecar.write_bytes(sidecar.read_bytes().replace(b"footstep_soil", b"footstep_sand"))
        with self.assertRaisesRegex(ValueError, "part sound pin mismatch"):
            parts.catalog(library)
        path = library / "pins.json"
        pins = json.loads(path.read_bytes())
        del pins[parts.FIXTURE]["part_sound"]
        path.write_text(json.dumps(pins), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "extra .*sound.json"):
            parts.catalog(library)
        sidecar.unlink()
        self.assertIsNone(parts.catalog(library)[parts.FIXTURE].part_sound)

    def test_library_contains_only_reviewed_metadata(self):
        library = self.base / "library"
        shutil.copytree(parts.LIBRARY, library)
        shutil.copyfile(self.archive, library / "unexpected.zip")
        with self.assertRaisesRegex(ValueError, "extra .*unexpected.zip"):
            parts.catalog(library)

    def test_duplicate_reviewed_key_is_ambiguous(self):
        library = self.base / "library"
        shutil.copytree(parts.LIBRARY, library)
        path = library / "pins.json"
        duplicate = b'"world_content_sha256": "' + b"0" * 64 + b'", '
        path.write_bytes(path.read_bytes().replace(b'"members"', duplicate + b'"members"'))
        with self.assertRaisesRegex(ValueError, "Duplicate JSON field"):
            parts.catalog(library)

    def test_cached_archive_replays_into_clean_tree_without_source(self):
        self.assertEqual(identity(self.archive)["sha256"], self.kit.archive["sha256"])
        first = self.fetch()
        self.archive.unlink()
        with mock.patch("urllib.request.urlopen", side_effect=AssertionError("network")):
            self.assertEqual(self.fetch(offline=True), first)
            self.root = self.base / "second"
            second = self.fetch(offline=True)
            for name in self.kit.members:
                self.assertEqual((second / name).read_bytes(), (first / name).read_bytes())

    def test_corrupt_cached_archive(self):
        self.fetch()
        next(self.cache.glob("*.zip")).write_bytes(b"broken")
        with self.assertRaisesRegex(ValueError, "corrupt cached bundle"):
            self.fetch(offline=True)

    def test_corrupt_extracted_tree(self):
        installed = self.fetch()
        (installed / "far.glb").write_bytes(b"broken")
        with self.assertRaisesRegex(ValueError, "corrupt.*far.glb"):
            self.fetch(offline=True)

    def test_offline_miss(self):
        with mock.patch("urllib.request.urlopen", side_effect=AssertionError("network")):
            with self.assertRaisesRegex(ValueError, "offline.*unavailable"):
                self.fetch(offline=True)

    def test_shared_layer_is_read_only(self):
        shared = self.base / "shared"
        self.cache = shared / "parts-library"
        self.fetch()
        self.archive.unlink()
        shared_zip = next(self.cache.glob("*.zip"))
        before = shared_zip.stat().st_mtime_ns
        self.cache = self.base / "empty"
        self.root = self.base / "new-build"
        os.environ["LUMINUMBRA_DEPS_CACHE"] = str(shared)
        with mock.patch("urllib.request.urlopen", side_effect=AssertionError("network")):
            installed = self.fetch(offline=True)
        self.assertEqual(identity(installed / "near.glb"), self.kit.members["near.glb"])
        self.assertEqual(shared_zip.stat().st_mtime_ns, before)

    def test_explicit_candidate_cannot_hide_behind_warm_cache(self):
        original = self.fetch()
        self.archive.write_bytes(b"broken")
        with self.assertRaisesRegex(ValueError, "bundle.*ended early"):
            self.fetch(archive=self.archive, offline=True)
        self.assertEqual(self.fetch(offline=True), original)

    def test_pinned_glb_must_agree_with_committed_manifest(self):
        library = self.base / "library"
        shutil.copytree(parts.LIBRARY, library)
        path = library / "pins.json"
        pins = json.loads(path.read_bytes())
        pins[parts.FIXTURE]["members"]["far.glb"]["sha256"] = "0" * 64
        path.write_text(json.dumps(pins), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "GLB pin mismatch far.glb"):
            parts.catalog(library)

    def test_strict_admission_flags_legacy_species_before_processing(self):
        with mock.patch("subprocess.run") as run:
            with self.assertRaisesRegex(ValueError, "3 to 5 variants"):
                parts.admit(self.kit, self.source, "checker", "processor", strict=True)
            run.assert_not_called()

    def test_unsupported_glb_is_refused_before_native_admission(self):
        (self.source / "near.glb").write_bytes(b"broken")
        with mock.patch("subprocess.run") as run:
            with self.assertRaisesRegex(ValueError, "near.glb.*glb.invalid"):
                parts.admit(self.kit, self.source, "checker", "processor")
            run.assert_not_called()

    def test_glossy_part_is_refused_before_native_admission(self):
        document, binary = make_document(skinned=False)
        document["materials"] = [{"pbrMetallicRoughness": {
            "metallicFactor": 0, "roughnessFactor": .2, "baseColorFactor": [.4, .4, .4, 1]}}]
        document["meshes"][0]["primitives"][0]["material"] = 0
        write_glb(self.source / "near.glb", document, binary)
        with mock.patch("subprocess.run") as run:
            with self.assertRaisesRegex(ValueError, "near.glb.*material.roughness"):
                parts.admit(self.kit, self.source, "checker", "processor")
            run.assert_not_called()

    def test_kit_readback_checks_resolved_finish_factors(self):
        document, binary = make_document(skinned=False)
        document["materials"] = [{"extras": {"luminumbra_material_class": "eye"},
                                  "pbrMetallicRoughness": {"metallicFactor": 0, "roughnessFactor": .105,
                                                          "baseColorFactor": [.1, .1, .1, 1]}}]
        document["meshes"][0]["primitives"][0]["material"] = 0
        write_glb(self.source / "near.glb", document, binary)
        record = {"class": "eye", "ior": 1.5, "specularFactor": 1, "specularColorFactor": [1, 1, 1],
                  "clearcoatFactor": 1, "clearcoatRoughnessFactor": .08}

        def compile_part(command, **kwargs):
            if command[0] == "processor" and command[2].suffix == ".lmesh":
                command[2].touch()
                Path(f"{command[2]}.textures.json").write_text(json.dumps({
                    "schema": "luminumbra.kit_textures.v1", "maps": []}), encoding="utf-8")
            elif command[0] == "processor":
                command[2].write_text(json.dumps({"schema": "luminumbra.kit_finishes.v1", "materials": [record]}), encoding="utf-8")

        with mock.patch("subprocess.run", side_effect=compile_part), mock.patch.object(
                parts, "mesh_info", return_value={"format": "LMSH", "vertices": 3, "triangles": 1}):
            parts.admit(self.kit, self.source, "checker", "processor")
            record["clearcoatRoughnessFactor"] = .12
            with self.assertRaisesRegex(ValueError, "compiled readback failed.*finish"):
                parts.admit(self.kit, self.source, "checker", "processor")

    def test_texture_counts_deduplicate_source_and_check_compiled_bytes(self):
        mesh = self.base / "part.lmesh"
        rows = []
        for n in range(2):
            path = Path(f"{mesh}.{n}.ktx2")
            path.write_bytes(b"data")
            rows.append(dict(image=3, suffix=f".{n}.ktx2", source_bytes=50, ktx2_bytes=4,
                             rgba8_bytes=64, desktop_bytes=16, sha256=identity(path)["sha256"]))
        Path(f"{mesh}.textures.json").write_text(json.dumps({
            "schema": "luminumbra.kit_textures.v1", "maps": rows}), encoding="utf-8")
        self.assertEqual(parts.texture_counts(mesh),
                         dict(source_bytes=50, ktx2_bytes=8, rgba8_bytes=128, desktop_bytes=32))
        for damage in (b"dat", b"dAta"):
            path.write_bytes(damage)
            with self.assertRaisesRegex(ValueError, "KTX2 byte count or SHA-256 mismatch"):
                parts.texture_counts(mesh)

    def test_direct_payload_must_match_producer_even_with_consistent_index(self):
        mesh = self.base / "part.lmesh"
        sidecar = Path(f"{mesh}.0.ktx2")
        sidecar.write_bytes(b"original")
        binding = dict(material=0, role="normalTexture")
        expected = [dict(binding, image=2, kind="normal", sha256=identity(sidecar)["sha256"],
                         source_bytes=8)]
        index = Path(f"{mesh}.textures.json")

        def update():
            row = dict(image=2, kind="normal", suffix=".0.ktx2", source_bytes=8, ktx2_bytes=8,
                       rgba8_bytes=64, desktop_bytes=16, sha256=identity(sidecar)["sha256"])
            index.write_text(json.dumps(dict(schema="luminumbra.kit_textures.v1", maps=[row],
                                             bindings=[dict(binding, map=0)])), encoding="utf-8")

        update()
        self.assertEqual(parts.texture_counts(mesh, expected)["source_bytes"], 8)
        sidecar.write_bytes(b"repacked")
        update()
        with self.assertRaisesRegex(ValueError, "direct BC"):
            parts.texture_counts(mesh, expected)

    def test_successful_processor_must_emit_readable_mesh(self):
        def compile_mesh(command, **kwargs):
            if command[0] == "processor":
                self.assertEqual(command[3:], ["--kit"])
                command[2].write_bytes(b"LMSH")

        with mock.patch("subprocess.run", side_effect=compile_mesh) as run:
            with self.assertRaisesRegex(ValueError, "compiled readback failed.*truncated"):
                parts.admit(self.kit, self.source, "checker", "processor")
            self.assertEqual(run.call_args_list[0].args[0],
                             ["checker", "--admit", self.source, self.kit.world_content_sha256,
                              *self.kit.part_sound])

    def test_unlisted_directory_in_zip(self):
        self.repack(add="unexpected/")
        self.refuses("non-regular.*unexpected/")

    def test_oversize_member(self):
        (self.source / "near.glb").write_bytes(b"x" * 1024)
        self.repack()
        self.refuses("near.glb.*expected 932 bytes, got 1024")

    def test_wrong_shape_in_index(self):
        library = self.base / "library"
        shutil.copytree(parts.LIBRARY, library)
        path = library / "bundles.json"
        path.write_text(json.dumps({parts.FIXTURE: []}), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "invalid bundle"):
            parts.catalog(library)

    def test_nested_paths(self):
        name = "parts/tuft/1.2.0/default/lod1.glb"
        target = self.source / name
        target.parent.mkdir(parents=True)
        (self.source / "far.glb").rename(target)
        self.kit.members[name] = self.kit.members.pop("far.glb")
        path = self.source / "manifest.json"
        path.write_bytes(path.read_bytes().replace(b"far.glb", name.encode("ascii")))
        self.kit.members["manifest.json"] = identity(path)
        self.repack()
        self.assertEqual((self.fetch() / name).read_bytes(), target.read_bytes())


if __name__ == "__main__":
    unittest.main()
