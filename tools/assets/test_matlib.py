"""Feed identical, independently mutated library parts to both kit admission paths."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path[:0] = [str(HERE), str(HERE.parent / "blender")]
from fixtures.make_fixtures import make_document, write_garden, write_glb
import make_matlib_seed
import acquire

PROCESSOR = None
REGISTRY = ROOT / "data/common/physical_materials.json"


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def surface(pin, name="wood_raw", **options):
    return {"name": name, "extras": {"luminumbra_material_class": "matte_dielectric",
                                     "luminumbra_matlib": {"id": name, "sha256": pin, **options}}}


def write_part(path, materials, *, v=None, extension=False):
    doc, binary = make_document(skinned=False)
    doc["materials"] = materials
    primitive = doc["meshes"][0]["primitives"][0]
    doc["meshes"][0]["primitives"] = [dict(primitive, material=i) for i in range(len(materials))]
    if v is not None:
        uv = doc["accessors"][primitive["attributes"]["TEXCOORD_0"]]
        offset = doc["bufferViews"][uv["bufferView"]]["byteOffset"]
        binary = bytearray(binary)
        struct.pack_into("<f", binary, offset + 4, v)
    if extension:
        doc["meshes"][0]["extensions"] = {}
    write_glb(path, doc, binary)


class LibraryAdmission(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.library = self.root / "seed"
        self.path = self.library / "matlib.json"
        self.pin = make_matlib_seed.generate(self.library)
        self.manifest = json.loads(self.path.read_bytes())
        self.material = surface(self.pin)

    def repin(self):
        self.path.write_bytes(json.dumps(self.manifest).encode())
        self.pin = digest(self.path)
        self.material = surface(self.pin)

    def check(self, rule=None, *, materials=None, resolved=True, **geometry):
        source = self.root / "part.glb"
        target = self.root / "part.lmesh"
        target.unlink(missing_ok=True)
        sidecar = Path(str(target) + ".matlib.json")
        sidecar.unlink(missing_ok=True)
        write_part(source, materials or [self.material], **geometry)
        args = ["--matlib", self.library, self.pin, REGISTRY] if resolved else []
        commands = [[sys.executable, "-B", HERE.parent / "blender/validate_glb.py",
                     "--profile", "kit", source, *args]]
        if PROCESSOR:
            commands.append([PROCESSOR, source, target, "--kit", *args])
        for command in commands:
            with self.subTest(tool=str(command[0]), rule=rule):
                result = subprocess.run(command, capture_output=True, text=True)
                log = result.stdout + result.stderr
                self.assertEqual(result.returncode, int(bool(rule)), log)
                if rule:
                    self.assertIn(rule, log)
                if command[0] == PROCESSOR:
                    self.assertEqual(target.exists(), not rule)
                    self.assertEqual(sidecar.exists(), not rule)
                    if not rule:
                        binding = json.loads(sidecar.read_bytes())
                        self.assertEqual(binding["schema"], "luminumbra.matlib.draws.v2")
                        self.assertEqual(binding["base_color_space"], "srgb")
                        self.assertEqual(binding["mesh_sha256"], digest(target))
                        self.assertEqual(binding["sha256"], self.pin)
                        self.assertEqual([item["id"] for item in binding["ranges"]],
                                         [row["name"] for row in materials or [self.material]])

    def test_shared_reference(self):
        self.check()
        self.check(materials=[self.material, surface(self.pin, "wood_trim", strip="rail")])

    def test_grain_is_a_named_relief_or_absent(self):
        for grain in ("wood", "none", "Wood", "", 1, None, ["wood"]):
            with self.subTest(grain=grain):
                self.manifest["materials"][0]["grain"] = grain
                self.repin()
                self.check(None if grain in ("wood", "none") else "matlib.grain")

    def test_macro_amplitude_bounds(self):
        for amplitude in (0, 0.5, -0.01, 0.51, True, "0.1"):
            with self.subTest(amplitude=amplitude):
                self.manifest["materials"][0]["macro_amplitude"] = amplitude
                self.repin()
                self.check(None if amplitude in (0, 0.5) else "matlib.macro_amplitude")

    def test_processor_preserves_unrelated_extras(self):
        if PROCESSOR is None:
            self.skipTest("requires --processor")
        source = self.root / "legacy.glb"
        target = self.root / "legacy.lmesh"
        write_part(source, [{"name": "opaque", "extras": "artist notes"}])
        result = subprocess.run([PROCESSOR, source, target], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(Path(str(target) + ".matlib.json").exists())

    def test_processor_refuses_stale_companion(self):
        if PROCESSOR is None:
            self.skipTest("requires --processor")
        self.check()
        # The legacy GLB would produce the same mesh hash. Its output must
        # never look like an admitted library draw via the previous sidecar.
        source = self.root / "legacy.glb"
        write_part(source, [{"name": "opaque"}])
        target = self.root / "part.lmesh"
        result = subprocess.run([PROCESSOR, source, target], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("matlib.stale", result.stderr)

    def test_processor_refuses_stale_textures(self):
        if PROCESSOR is None:
            self.skipTest("requires --processor")
        source = self.root / "part.glb"
        write_part(source, [self.material])
        target = self.root / "part.lmesh"
        target.write_bytes(b"previous mesh")
        index = self.root / "part.lmesh.textures.json"
        index.write_bytes(b"previous index")
        result = subprocess.run([PROCESSOR, source, target, "--kit", "--matlib",
                                 self.library, self.pin, REGISTRY], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("Error [textures.stale]", result.stderr)
        self.assertEqual(target.read_bytes(), b"previous mesh")
        self.assertEqual(index.read_bytes(), b"previous index")
        self.assertFalse((self.root / "part.lmesh.matlib.json").exists())

    def test_required_resolution(self):
        self.check("matlib", resolved=False)
        self.check("matlib.id", materials=[surface(self.pin, "unknown")])
        self.check("matlib.pin", materials=[surface("0" * 64)])
        self.pin = "0" * 64
        self.check("matlib.pin")

    def test_class_and_override(self):
        self.material["extras"]["luminumbra_material_class"] = "painted_worn_metal"
        self.check("matlib.finish")
        self.material = dict(surface(self.pin), pbrMetallicRoughness={"metallicFactor": 0})
        self.check("matlib.material")

    def test_missing_or_changed_map(self):
        normal = self.library / "wood_raw.normal.rgb8"
        normal.write_bytes(bytes(normal.stat().st_size))
        self.check("matlib.map")
        normal.unlink()
        self.check("matlib.map")

    def test_sheet(self):
        for material in (surface(self.pin, strip="rail"), surface(self.pin, "wood_trim"),
                         surface(self.pin, "wood_trim", strip="absent")):
            self.check("matlib.strip", materials=[material])
        self.manifest["materials"][1]["strips"][1]["first_row"] -= 1
        self.repin()
        self.check("matlib.strip")

    def test_sheet_local_v(self):
        self.check(v=1.25)
        self.check("matlib.uv", materials=[surface(self.pin, "wood_trim", strip="rail")], v=1.25)

    def test_extension_free_profile(self):
        self.check("matlib.profile", extension=True)

    def test_reserved_and_disabled_classes(self):
        for kind in ("glass", "unknown"):
            self.manifest["materials"][0]["finish_class"] = kind
            self.repin()
            self.check("matlib.finish")

    def test_physics_and_density(self):
        row = self.manifest["materials"][0]
        row["physical_material_id"] = "unknown"
        self.repin()
        self.check("matlib.physical")
        row["physical_material_id"] = "bone"
        self.repin()
        self.check("matlib.albedo")
        row["physical_material_id"] = "wood_dry"
        row["repeat_m"] = 0
        self.repin()
        self.check("matlib.density")

    def test_soil_sand_joins_the_sand_row(self):
        # Dry sand measures about 0.35 linear luminance, above the soil
        # row's band, so the catalogue's soil_sand tile needs its own row.
        row = dict(id="soil_sand", family="soil", physical_material_id="soil",
                   finish_class="matte_dielectric", texels_per_m=8, repeat_m=1, maps={})
        maps = {"base_color": bytes((190, 154, 92)) * 64,
                "normal": bytes((128, 128, 255)) * 64,
                "orm": bytes((255, 192, 0)) * 64}
        for role, data in maps.items():
            path = self.library / f"soil_sand.{role}.rgb8"
            path.write_bytes(data)
            row["maps"][role] = digest(path)
        self.manifest["materials"].insert(0, row)
        self.repin()
        sand = surface(self.pin, "soil_sand")
        self.check("matlib.albedo", materials=[sand])
        row["physical_material_id"] = "sand"
        self.repin()
        self.check(materials=[surface(self.pin, "soil_sand")])

    def test_rehashed_glossy_map_fails_even_if_unused(self):
        path = self.library / "wood_trim.orm.rgb8"
        pixels = bytearray(path.read_bytes())
        pixels[1::3] = bytes(len(pixels) // 3)
        path.write_bytes(pixels)
        self.manifest["materials"][1]["maps"]["orm"] = digest(path)
        self.repin()
        self.check("matlib.roughness")

    def test_closed_manifest(self):
        self.manifest["extra"] = 1
        self.repin()
        self.check("matlib.fields")

    def test_physical_slot_join(self):
        import asset_kit
        from test_asset_kit import prop_manifest
        doc = prop_manifest()
        part = doc["parts"][0]
        part["prop"].pop("fracture")
        del doc["fracture_sidecars"]
        source = self.root / "part.glb"
        write_part(source, [self.material])
        doc["glbs"] = {lod["glb"]: digest(source) for lod in part["lods"]}
        glbs = dict.fromkeys(doc["glbs"], source.read_bytes())
        ids = asset_kit.material_ids(REGISTRY)
        with self.assertRaisesRegex(ValueError, "matlib.required"):
            asset_kit.load_manifest(doc, glbs, ids)
        import matlib
        library = self.pin, matlib.load(self.library, self.pin, REGISTRY)[1]
        with self.assertRaisesRegex(ValueError, "matlib.physical"):
            asset_kit.load_manifest(doc, glbs, ids, library)
        part["prop"]["material_slots"]["wood_raw"] = "wood_dry"
        asset_kit.load_manifest(doc, glbs, ids, library)

    def test_prop_only_manifest_does_not_resolve_library_slots(self):
        if PROCESSOR is None:
            self.skipTest("requires --processor")
        import parts_library as parts
        from luminumbra_author.contracts import canonical
        from test_asset_kit import prop_manifest
        from test_parts_library import identity

        source = self.root / "source"
        source.mkdir()
        doc = prop_manifest()
        part = doc["parts"][0]
        del doc["glbs"][part["prop"].pop("fracture")]
        del doc["fracture_sidecars"]
        for name in doc["glbs"]:
            write_part(source / name, [self.material])
            doc["glbs"][name] = digest(source / name)
        manifest = source / parts.MANIFEST
        manifest.write_bytes(canonical(doc))
        archive = self.root / "props.zip"
        parts.pack(source, archive)
        members = {p.name: identity(p) for p in source.iterdir()}
        kit = parts.Kit("props-v1", identity(archive), members, digest(manifest))
        options = [self.library, self.pin, REGISTRY]
        pack = parts.load_library(options)
        # The slot falls back to steel. Per-file library validation alone accepts it.
        profiles = parts.validate_parts(kit, source, PROCESSOR, pack)
        self.assertEqual(set(profiles), set(doc["glbs"]))
        # Fetch must neither use a loaded pack nor open the CLI pack for prop-only data.
        missing = [self.root / "missing", self.pin, REGISTRY]
        for supplied in (dict(library=pack), dict(library_args=missing)):
            with self.assertRaisesRegex(ValueError, "matlib.required"):
                parts.fetch(kit, self.root / "tree", self.root / "cache", archive=archive,
                            offline=True, processor=PROCESSOR, **supplied)
        with self.assertRaises(subprocess.CalledProcessError) as failure:
            parts.admit(kit, source, None, PROCESSOR, options)
        command = failure.exception.cmd
        self.assertEqual(command[3:], ["--kit-manifest", kit.world_content_sha256, REGISTRY])
        result = subprocess.run([*command, "--matlib", *options], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("requires plant_growth", result.stderr)

        # The same prop in a staged bundle must pass the physical slot join.
        garden = write_garden(source, *make_document(skinned=False))
        mixed = json.loads(garden.read_bytes())
        mixed["parts"].append(part)
        mixed["glbs"].update(doc["glbs"])
        garden.write_bytes(canonical(mixed))
        members = {p.name: identity(p) for p in source.iterdir()}
        staged = parts.Kit("garden-v1", {}, members, digest(garden))
        with self.assertRaisesRegex(ValueError, "matlib.physical near.glb wood_raw"):
            parts.admit(staged, source, None, PROCESSOR, options)

    def test_glass_name_is_reserved(self):
        self.material["name"] = "glass_pane"
        self.check("matlib.material")

    def test_duplicate_and_unsorted_ids(self):
        self.manifest["materials"].reverse()
        self.repin()
        self.check("matlib.id")
        self.manifest["materials"] = [self.manifest["materials"][1]] * 2
        self.repin()
        self.check("matlib.id")

    def test_kit_qualification_passes_the_pin_to_both_tools(self):
        import parts_library
        from unittest import mock
        source = self.root / "part.glb"
        write_part(source, [self.material])
        manifest = {
            "schema": parts_library.asset_kit.SCHEMA_V1, "kit_id": "seed",
            "material_version": 1, "acoustic_version": 1,
            "glbs": {source.name: digest(source)},
            "parts": [{"id": "wood", "kind": "surface", "sound_id": "sound_wood",
                       "lods": [{"level": 0, "glb": source.name}]}],
        }
        parts_library.asset_kit.load_manifest(manifest)
        (self.root / parts_library.MANIFEST).write_text(json.dumps(manifest), encoding="utf-8")
        kit = parts_library.Kit("seed", {}, {source.name: {}}, "0" * 64)
        args = [self.library, self.pin, REGISTRY]
        with mock.patch("subprocess.run") as run:
            with self.assertRaisesRegex(ValueError, "compiled readback failed"):
                parts_library.admit(kit, self.root, "checker", "processor", args)
            run.assert_any_call(["checker", "--admit", self.root, kit.world_content_sha256],
                                check=True)
            self.assertEqual(run.call_args.args[0][3:], ["--kit", "--matlib", *args])

    def test_release_identity(self):
        import matlib
        archive = self.root / "pack.tar.gz"
        pack = matlib.archive(self.library, archive)
        self.assertIn("/luminumbra-game/releases/download/matlib-v0.1.0/", pack["archive"]["url"])
        target = acquire.install(pack, self.root, self.root / "cache", offline=True, local=archive)
        self.assertEqual(digest(target / "matlib.json"), self.pin)
        pack["archive"]["url"] = pack["archive"]["url"].replace("0.1.0", "0.1.1")
        with self.assertRaises(ValueError):
            acquire.validate_pack(pack)

    def test_offline_fixture(self):
        config = json.loads((ROOT / "config/game-asset-packs.json").read_bytes())
        pack = config["fixtures"]["matlib-seed"]
        archive = self.root / "seed.tar.gz"
        import matlib
        self.assertEqual(matlib.archive(self.library, archive, fixture=True), pack)
        self.assertEqual(digest(archive), pack["archive"]["sha256"])
        target = acquire.install(pack, self.root, self.root / "cache", offline=True, local=archive)
        self.assertEqual(digest(target / "matlib.json"), self.pin)
        pack["version"] = "9.0.0"
        with self.assertRaises(ValueError):
            acquire.install(pack, self.root, self.root / "cache", offline=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--processor", type=Path)
    parser.add_argument("--render-fixture", type=Path)
    args, rest = parser.parse_known_args()
    if args.render_fixture:
        root = args.render_fixture
        pin = make_matlib_seed.generate(root / "seed", dark_ramp=True)
        write_part(root / "part.glb", [surface(pin)])
        subprocess.run([args.processor, root / "part.glb", root / "part.lmesh", "--kit",
                        "--matlib", root / "seed", pin, REGISTRY], check=True)
        # Vary only the compiled colour-space contract, preserving both pins.
        binding = json.loads((root / "part.lmesh.matlib.json").read_bytes())
        untagged = dict(binding)
        del untagged["base_color_space"]
        for name, variant in (("legacy", dict(untagged, schema="luminumbra.matlib.draws.v1")),
                              ("missing", untagged),
                              ("linear", dict(binding, base_color_space="linear"))):
            (root / f"{name}.lmesh").write_bytes((root / "part.lmesh").read_bytes())
            (root / f"{name}.lmesh.matlib.json").write_text(json.dumps(variant), encoding="ascii")
        (root / "pin").write_text(pin, encoding="ascii")
        sys.exit(0)
    PROCESSOR = args.processor
    unittest.main(argv=[sys.argv[0], *rest])
