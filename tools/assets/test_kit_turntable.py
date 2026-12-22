"""Software GL controls for pinned kit look evidence. Uses no producer files."""

import argparse
import copy
import hashlib
import json
import math
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
from fixtures.make_fixtures import GlbBuilder, make_document, write_glb
import kit_turntable as turntable
from test_parts_library import identity

sys.path.insert(0, str(parts.ROOT / "tools"))
from ppm_to_png import write_png

# Set from the command line by the KitTurntable CTest. Unittest discovery over
# tools/assets imports this module without them, so the render tests skip.
args = None


def fixture(directory, fault=""):
    doc, binary = make_document(skinned=False)
    doc["nodes"][0]["translation"] = [2, 0, 0]
    path = directory / "hinge.glb"
    if fault == "inverted":
        binary = bytearray(binary)
        struct.pack_into("<9f", binary, doc["bufferViews"][1]["byteOffset"], *([0, 0, -1] * 3))
    if fault == "small":
        doc["nodes"][0]["scale"] = [0.001, 1, 1]
    color = bytes([255, 0, 255]) if fault == "magenta" else bytes([223, 196, 180])
    if fault == "black":
        color = bytes(3)
        doc["nodes"][0]["rotation"] = [0, 1, 0, 0]
    image = directory / "color.png"
    write_png(image, 2, 2, color * 4)
    png = image.read_bytes()
    binary += bytes(-len(binary) % 4)
    doc["images"] = [{"bufferView": len(doc["bufferViews"]), "mimeType": "image/png"}]
    doc["bufferViews"].append({"byteOffset": len(binary), "byteLength": len(png), "buffer": 0})
    doc["textures"] = [{"source": 9 if fault == "missing" else 0}]
    pbr = {"baseColorTexture": {"index": 0}, "metallicFactor": 1, "roughnessFactor": 0.45}
    if fault == "nan":
        pbr["roughnessFactor"] = float("nan")
    if fault in ("magenta", "black"):
        pbr["metallicFactor"] = 0
    doc["materials"] = [{"name": "brass", "pbrMetallicRoughness": pbr,
                         "extras": {"luminumbra_material_class": "painted_worn_metal"}}]
    if fault == "cutout":
        doc["materials"][0]["alphaMode"] = "MASK"
    if fault == "black":
        doc["materials"][0]["occlusionTexture"] = {"index": 0}
    doc["meshes"][0]["primitives"][0]["material"] = 0
    write_glb(path, doc, bytes(binary) + png)
    return path


def hashes(directory):
    return {p.relative_to(directory): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in directory.rglob("*") if p.is_file()}


def finish_sphere(directory, name):
    # Gold is a conductor colour in the polished class. Use the reference balls
    # and stress the two directional effects within their admitted ranges.
    kind = "polished_metal" if name == "gold" else name
    presets = json.loads((parts.ROOT / "tools/blender/kit_finish_presets.json").read_bytes())
    ball = presets["classes"][kind]["ball"]
    color = [1, .71, .29] if name == "gold" else ball["base_color"]
    material = {"name": name, "extras": {"luminumbra_material_class": kind},
                "pbrMetallicRoughness": {"baseColorFactor": [*color, 1],
                                        "metallicFactor": ball["metallic"],
                                        "roughnessFactor": ball["roughness"]}}
    if kind == "brushed_metal":
        material["extensions"] = {"KHR_materials_anisotropy": {
            "anisotropyStrength": .8, "anisotropyRotation": math.pi / 2}}
    if kind == "subsurface":
        material["extensions"] = {"KHR_materials_diffuse_transmission": {
            "diffuseTransmissionFactor": .8}}

    # Split only U at +Z. Duplicate positions and smooth normals exactly there
    # and at the poles, omitting the zero-area half of each polar quad.
    slices, rings = 96, 48
    positions, uvs, indices = [], [], []
    for j in range(rings + 1):
        latitude = math.pi * (j / rings - .5)
        radius = 0 if j in (0, rings) else math.cos(latitude)
        for i in range(slices + 1):
            angle = math.tau * (i % slices) / slices
            positions.extend((radius * math.sin(angle), math.sin(latitude),
                              radius * math.cos(angle)))
            uvs.extend((i / slices, j / rings))
            if i < slices and j < rings:
                a = j * (slices + 1) + i
                b = a + slices + 1
                if j > 0:
                    indices.extend((a, a + 1, b))
                if j < rings - 1:
                    indices.extend((b, a + 1, b + 1))
    builder = GlbBuilder()
    count = len(positions) // 3
    attributes = {"POSITION": builder.accessor("f", positions, "VEC3", 5126, count=count),
                  "NORMAL": builder.accessor("f", positions, "VEC3", 5126, count=count),
                  "TEXCOORD_0": builder.accessor("f", uvs, "VEC2", 5126, count=count)}
    index = builder.accessor("H", indices, "SCALAR", 5123, count=len(indices))
    primitive = dict(attributes=attributes, indices=index, material=0)
    doc = dict(asset={"version": "2.0"}, buffers=[{}], bufferViews=builder.views,
               accessors=builder.accessors, meshes=[{"primitives": [primitive]}],
               nodes=[{"mesh": 0}], scenes=[{"nodes": [0]}], scene=0, materials=[material])
    if "extensions" in material:
        doc["extensionsUsed"] = list(material["extensions"])
    path = directory / (name + ".glb")
    write_glb(path, doc, bytes(builder.binary))
    return path


def glass_fixture(directory, refractive=False, mixed=False):
    doc, binary = make_document(skinned=False)
    glass = {"name": "glass_pane", "alphaMode": "BLEND",
             "pbrMetallicRoughness": {"baseColorFactor": [.5, .8, 1, 1 if refractive else .35],
                                      "metallicFactor": 0, "roughnessFactor": .25}}
    if refractive:
        glass["extensions"] = {
            "KHR_materials_transmission": {"transmissionFactor": .95},
            "KHR_materials_volume": {"thicknessFactor": .4, "attenuationColor": [.2, .65, 1],
                                     "attenuationDistance": 1},
            "KHR_materials_ior": {"ior": 1.5}}
        doc["extensionsUsed"] = list(glass["extensions"])
    doc["materials"] = [glass]
    doc["meshes"][0]["primitives"][0]["material"] = 0
    if mixed:
        glass["extras"] = {"luminumbra_material_class": "glass"}
        doc["materials"].append({"name": "brass", "pbrMetallicRoughness": {
            "baseColorFactor": [.6, .4, .2, 1], "metallicFactor": 1, "roughnessFactor": .45},
            "extras": {"luminumbra_material_class": "painted_worn_metal"}})
        opaque = copy.deepcopy(doc["meshes"][0])
        opaque["primitives"][0]["material"] = 1
        doc["meshes"].append(opaque)
        # The small opaque backing alone cannot meet the coverage threshold.
        doc["nodes"].append({"mesh": 1, "translation": [.1, .1, -.05], "scale": [.2, .2, 1]})
        doc["scenes"][0]["nodes"].append(1)
    path = directory / "glass.glb"
    write_glb(path, doc, binary)
    return path


class Turntable(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def tools(self):
        if args is None:
            self.skipTest("render tests need --processor and --renderer")
        return args.processor, args.renderer

    def test_finish_spheres(self):
        processor, renderer = self.tools()
        for name in ("polished_metal", "gold", "brushed_metal", "subsurface"):
            with self.subTest(name=name):
                output = self.root / name
                result = turntable.capture(finish_sphere(self.root, name), output,
                                           processor, renderer)
                studio = [f for f in result["frames"] if f["rig"] == "studio"]
                self.assertEqual(len(studio), 16)
                self.assertGreater(min(f["coverage"] for f in studio), .20)
                if name in ("polished_metal", "gold"):
                    # Covered, gamma-decoded Rec. 709 mean, even away from the key.
                    floor = min(f["luminance"]["mean"] for f in studio)
                    print(f"{name} minimum studio mean luminance {floor:.4f}")
                    self.assertGreater(floor, .20)
                    continue

                def red_plane(view):
                    w, h, channels, rgb = turntable.kit_finish.png((output / view).read_bytes())
                    self.assertEqual((w, h, channels), (192, 192, 3))
                    return [rgb[3*y*w:3*(y+1)*w:3] for y in range(h)]

                if name == "brushed_metal":
                    # Projected north pole at (96, 60.4), well inside the silhouette.
                    red = red_plane("studio-45-000.png")
                    jump = max(abs(red[y][x] - red[y + dy][x + dx])
                               for x in range(93, 99) for y in range(57, 63)
                               for dx, dy in ((1, 0), (0, 1)))
                    print(f"{name} maximum polar step {jump}")
                    self.assertLess(jump, 18)
                else:
                    # Side view puts the UV cut on the limb. The key terminator
                    # crosses the middle rows near x=83. Measure the change of
                    # column slope across it in the least attenuated channel.
                    red = red_plane("studio-15-090.png")
                    spikes = [max(abs(row[x - 6] - 2 * row[x] + row[x + 6])
                                  for x in range(73, 94)) for row in red[88:104]]
                    spike = sum(spikes) / len(spikes)
                    print(f"{name} mean terminator spike {spike:.2f}")
                    self.assertLess(spike, 10)
                    # Face the cut directly too. A split normal or UV-dependent
                    # stripe would move here with the mesh.
                    front = red_plane("studio-15-000.png")
                    self.assertLess(max(abs(row[95] - row[96]) for row in front[88:104]), 6)

    def test_missing_response(self):
        for peak in (0, 0.01, 0.015, float("nan")):
            with self.subTest(peak=peak), self.assertRaisesRegex(ValueError, "missing finish"):
                turntable.check_response({"finish": "painted_worn_metal", "name": "metal",
                                          "roughness_factor": .45,
                                          "specular_peak": peak, "specular_off_axis": .01})

        with self.assertRaisesRegex(ValueError, "excessive matte"):
            turntable.check_response({"finish": "matte_dielectric", "name": "chalk",
                                      "roughness_factor": .8,
                                      "specular_peak": .24, "specular_off_axis": .01})

    def test_glass_response(self):
        material = {"finish": "glass", "name": "glass", "glass_rendered_delta": .1,
                    "glass_transmission_rgb": [.3, .6, .9]}
        turntable.check_response(material)
        for field, values in (("glass_rendered_delta", (0, float("nan"))),
                              ("glass_transmission_rgb", ([float("nan"), .5, .5],
                                                          [-.2, .5, .5], [1.2, .5, .5], []))):
            for value in values:
                with self.subTest(field=field, value=value):
                    with self.assertRaisesRegex(ValueError, "missing glass response"):
                        turntable.check_response({**material, field: value})

    def test_prepare_glass(self):
        for refractive in (False, True):
            for mixed in (False, True):
                with self.subTest(refractive=refractive, mixed=mixed):
                    doc, _ = turntable.read_source(glass_fixture(self.root, refractive, mixed))
                    self.assertEqual(turntable.prepare(doc)["material0"]["finish"], "glass")

    def test_glass_turntables(self):
        processor, renderer = self.tools()
        for refractive in (False, True):
            for mixed in (False, True):
                with self.subTest(refractive=refractive, mixed=mixed):
                    path = glass_fixture(self.root, refractive, mixed)
                    # Admission and capture must agree for both glass contracts.
                    doc, _ = turntable.read_source(path)
                    self.assertEqual(turntable.prepare(doc)["material0"]["finish"], "glass")
                    result = turntable.capture(path, self.root / "glass-output",
                                               processor, renderer)
                    self.assertEqual(len(result["materials"]), 2 if mixed else 1)
                    glass = next(m for m in result["materials"] if m["finish"] == "glass")
                    self.assertGreater(glass["glass_rendered_delta"], 1 / 255)
                    red, green, blue = glass["glass_transmission_rgb"]
                    self.assertGreater(red, 0)
                    self.assertLess(red, green)
                    self.assertLess(green, blue)
                    for rig in ("studio", "dawn"):
                        self.assertGreater(max(f["coverage"] for f in result["frames"]
                                               if f["rig"] == rig), .1)
                    if mixed:
                        metal = next(m for m in result["materials"] if m["finish"] != "glass")
                        self.assertGreater(metal["specular_peak"],
                                           4 * metal["specular_off_axis"])
                    self.assertEqual(len(list((self.root / "glass-output").glob("*.png"))), 32)

    def test_look_refusals(self):
        for fault, rule in (("inverted", "inverted normals"), ("missing", "missing texture"),
                            ("nan", "non-finite material"), ("small", "frame coverage"),
                            ("magenta", "magenta"), ("black", "black pixel")):
            with self.subTest(fault=fault), self.assertRaisesRegex(ValueError, rule):
                turntable.capture(fixture(self.root, fault), self.root / fault,
                                  *self.tools())

    def test_good_repeat(self):
        # Exercise the v2 prop catalog, archive verifier and the actual output
        # directory twice, including all digests, labels and metadata.
        key = "brass-v2"
        source = self.root / "source"
        source.mkdir()
        path = fixture(self.root, "cutout").rename(source / "hinge.glb")
        manifest = json.loads((parts.ROOT / "test/fixtures/world_content/prop_kit.json").read_bytes())
        manifest["glbs"] = {path.name: identity(path)["sha256"]}
        part = manifest["parts"][0]
        del part["prop"]["fracture"]
        del manifest["fracture_sidecars"]
        part["lods"] = [{"level": 0, "glb": path.name}]
        document = source / parts.MANIFEST
        document.write_text(json.dumps(manifest), encoding="utf-8")
        archive = self.root / "kit.zip"
        parts.pack(source, archive)
        catalog = self.root / "library"
        (catalog / "manifests").mkdir(parents=True)
        (catalog / "manifests" / (key + ".json")).write_bytes(document.read_bytes())
        bundles = {key: dict(identity(archive), url=parts.release_url(key))}
        pins = {key: {"world_content_sha256": "0" * 64,
                      "members": {p.name: identity(p) for p in (document, path)}}}
        for name, contents in (("pins", pins), ("bundles", bundles)):
            (catalog / (name + ".json")).write_text(json.dumps(contents), encoding="utf-8")
        kit = parts.catalog(catalog)[key]
        directory = parts.fetch(kit, self.root / "root", self.root / "cache", archive=archive)
        output = self.root / "output"
        turntable.render_kit(kit, directory, output, *self.tools())
        expected = hashes(output)
        self.assertEqual(len(expected), 34)
        turntable.render_kit(kit, directory, output, *self.tools())
        self.assertEqual(expected, hashes(output))
        first = output / part["id"]
        result = json.loads((first / "part.json").read_bytes())
        for frame in result["frames"]:
            self.assertEqual(frame["sha256"], expected[Path(part["id"]) / frame["file"]])
        self.assertIn("llvmpipe", result["renderer"])
        self.assertEqual(result["bounds"]["min"], [2, 0, 0])
        self.assertEqual(result["bounds"]["max"], [3, 1, 0])
        self.assertEqual(result["materials"][0]["finish"], "painted_worn_metal")
        metal = result["materials"][0]
        self.assertGreater(metal["specular_peak"], 4 * metal["specular_off_axis"])
        self.assertGreater(metal["specular_peak"], 0.18)
        self.assertEqual({(f["rig"], f["elevation"], f["azimuth"]) for f in result["frames"]},
                         {(r, e, a) for r in ("studio", "dawn") for e in (15, 45)
                          for a in range(0, 360, 45)})
        for rig in ("studio", "dawn"):
            self.assertGreater(max(f["coverage"] for f in result["frames"] if f["rig"] == rig), 0.1)
        self.assertNotEqual((first / "studio-15-000.png").read_bytes(),
                            (first / "dawn-15-000.png").read_bytes())

    def test_pin(self):
        kit = parts.catalog()[parts.FIXTURE]
        directory = parts.fetch(kit, self.root / "root", self.root / "cache")
        first = self.root / "evidence"
        turntable.render_kit(kit, directory, first, *self.tools())
        sheet = (first / "contact.png").read_bytes()
        self.assertTrue(sheet.startswith(b"\x89PNG\r\n\x1a\n"))
        manifest = json.loads((directory / "manifest.json").read_bytes())
        for part in manifest["parts"]:
            folder = first / part["id"]
            data = json.loads((folder / "part.json").read_bytes())
            self.assertEqual(data["archive_sha256"], kit.archive["sha256"])
            self.assertEqual(data["id"], part["id"])
            self.assertEqual(len(list(folder.glob("*.png"))), 32)
            self.assertEqual([lod["triangles"] for lod in data["lods"]], [2, 1][:len(part["lods"])])
            for frame in data["frames"]:
                for key in ("luminance", "saturation"):
                    stats = frame[key]
                    if frame["covered_pixels"]:
                        self.assertLessEqual(stats["min"], stats["mean"])
                        self.assertLessEqual(stats["mean"], stats["max"])
                    else:
                        self.assertIsNone(stats)
            self.assertTrue(any(frame["luminance"] and frame["luminance"]["mean"] > 0
                                for frame in data["frames"]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--processor", type=Path, required=True)
    parser.add_argument("--renderer", type=Path, required=True)
    args, rest = parser.parse_known_args()
    unittest.main(argv=[sys.argv[0], *rest], verbosity=2)
