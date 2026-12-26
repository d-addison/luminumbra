"""Software GL controls for pinned kit look evidence. Uses no producer files."""

import argparse
import copy
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
from fixtures.make_fixtures import GlbBuilder, make_document, write_garden, write_glb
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


class TurntableMetrics(unittest.TestCase):
    def test_frame_contract(self):
        stats = dict(min=.1, mean=.3, max=.6)
        frames = [dict(rig=r, elevation=e, azimuth=a, coverage=.02, covered_pixels=2,
                       luminance=stats, saturation=stats, specular_peak=.2)
                  for r, e, a in turntable.VIEWS]
        frames[0] = dict(frames[0], coverage=0, covered_pixels=0, luminance=None,
                         saturation=None, specular_peak=0)
        turntable.check_frames(frames, 10)
        for field, value in (("coverage", .03), ("covered_pixels", -1),
                             ("specular_peak", float("nan")), ("luminance", None),
                             ("luminance", dict(stats, min=0)),
                             ("saturation", dict(stats, mean=.7)),
                             ("saturation", dict(stats, max=float("inf")))):
            with self.subTest(field=field, value=value), self.assertRaisesRegex(ValueError, "frame"):
                turntable.check_frames([*frames[:-1], {**frames[-1], field: value}], 10)
        with self.assertRaisesRegex(ValueError, "dawn"):
            turntable.check_frames([dict(f, coverage=.01, covered_pixels=1)
                                    if f["rig"] == "dawn" else f for f in frames], 10)
        with self.assertRaisesRegex(ValueError, "views"):
            turntable.check_frames([*frames[:-1], frames[0]], 10)

    def test_material_binding(self):
        with tempfile.TemporaryDirectory() as temp:
            doc, _ = turntable.read_source(fixture(Path(temp)))
        # Leave a third slot unused and bind two materials in the active scene.
        doc["materials"] = [copy.deepcopy(doc["materials"][0]) for _ in range(3)]
        primitives = doc["meshes"][0]["primitives"]
        primitives.append(dict(primitives[0], material=1))
        materials = turntable.prepare(doc)
        response = dict(draw_finish="legacy", texture_roles=["baseColorTexture"],
                        sample_roughness=.45, specular_peak=.5, specular_off_axis=.01)
        result = turntable.check_materials(doc, materials, {"material0": response,
                                                            "material1": response})
        self.assertEqual([m["index"] for m in result], [0, 1])
        with self.assertRaisesRegex(ValueError, "material binding"):
            turntable.check_materials(doc, materials, {"material0": response})
        for change, reason in ((dict(texture_roles=[]), "texture binding"),
                               (dict(draw_finish="sheen"), "draw finish")):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, reason):
                turntable.check_materials(doc, materials, {
                    "material0": response, "material1": {**response, **change}})

    def test_glossy_map(self):
        response = dict(finish="glossy_dielectric", name="glaze", roughness_factor=.6,
                        sample_roughness=.6, specular_peak=.03, specular_off_axis=.01)
        turntable.check_response(response)
        for roughness in (.3, None, float("nan")):
            with self.subTest(value=roughness), self.assertRaisesRegex(ValueError, "finish"):
                turntable.check_response(dict(response, sample_roughness=roughness))

    def test_source_refusals(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            turntable.read_source(fixture(root))
            with self.assertRaisesRegex(ValueError, "missing texture"):
                turntable.read_source(fixture(root, "missing"))
            with self.assertRaisesRegex(ValueError, "Nonfinite JSON number"):
                turntable.read_source(fixture(root, "nan"))

    def test_implicit_scene_at_rest(self):
        doc, _ = make_document(skinned=False)
        for key in ("nodes", "scenes", "scene"):
            del doc[key]
        attributes = doc["meshes"][0]["primitives"][0]["attributes"]
        attributes.update(_WIND=4, TANGENT=5, COLOR_0=6)
        materials = turntable.prepare(doc)
        self.assertEqual(doc["scenes"], [{"nodes": [0]}])
        self.assertEqual(set(attributes), {"POSITION", "NORMAL", "TEXCOORD_0"})
        self.assertEqual(materials["material0"]["finish"], "matte_dielectric")

    def test_selected_ktx_overrides_fallback(self):
        with tempfile.TemporaryDirectory() as temp:
            path = fixture(Path(temp))
            doc, binary = turntable.read_source(path)
        extension = turntable.kit_finish.DIRECT
        doc["extensionsUsed"] = [extension]
        doc["textures"][0]["extensions"] = {extension: {"source": 1}}
        # Supply the result of the validator's native BC decode. Verify all
        # channels, including a nonuniform alpha mask, survive the PNG bridge.
        validator = turntable.validate_glb.Validator(path, doc, binary, "kit")
        pixels = bytes(range(16))
        validator.ktx_images[0] = (2, 2, 4, pixels)
        result = turntable.prefab_images(validator)
        self.assertNotIn(extension, doc.get("extensionsUsed", []))
        image = doc["images"][doc["textures"][0]["source"]]
        view = doc["bufferViews"][image["bufferView"]]
        self.assertEqual(turntable.kit_finish.png(result[view["byteOffset"]:]), (2, 2, 4, pixels))


class Turntable(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def tools(self):
        if args is None:
            self.skipTest("render tests need --processor and --renderer")
        return args.processor, args.renderer

    def test_growth_order_turntable(self):
        processor, renderer = self.tools()
        doc, binary = turntable.read_source(fixture(self.root), processor)
        del doc["nodes"][0]["translation"]
        source = self.root / "garden"
        source.mkdir()
        manifest = write_garden(source, doc, binary)
        members = {p.name: identity(p) for p in source.iterdir()}
        kit = parts.Kit("garden-v1", {"sha256": "a" * 64}, members, identity(manifest)["sha256"])
        output = self.root / "output"
        reports = self.root / "lod-reports"
        parts.admit(kit, source, None, processor, renderer=renderer, lod_reports=reports)
        turntable.render_kit(kit, source, output, processor, renderer, reports=reports)
        data = json.loads((output / "leaf/part.json").read_bytes())
        self.assertEqual(len(data["frames"]), 32)
        self.assertEqual([row["triangles"] for row in data["lods"]], [1] * 5)
        self.assertEqual(turntable.triangle_count(processor, source / "adult.glb",
                                                  False, manifest), 1)
        self.assertEqual(identity(source / "adult.glb"), members["adult.glb"])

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
                                          "roughness_factor": .45, "sample_roughness": .45,
                                          "specular_peak": peak, "specular_off_axis": .01})

        with self.assertRaisesRegex(ValueError, "excessive matte"):
            turntable.check_response({"finish": "matte_dielectric", "name": "chalk",
                                      "roughness_factor": .8, "sample_roughness": .8,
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
        # Use fresh output directories so no frame can survive from the first run.
        from test_kit_textures import DIRECT, twin
        processor, renderer = self.tools()
        key = "brass-v2"
        source = self.root / "source"
        source.mkdir()
        path = source / "hinge.glb"
        original = turntable.read_source(fixture(self.root, "cutout"))
        color = self.root / "color.ktx2"
        subprocess.run([processor, "--encode-ktx2", "color", self.root / "color.png", color],
                       check=True)
        textured = self.root / "textured.glb"
        twin(original, [color.read_bytes()], textured, fallback=True, extension=DIRECT)
        subprocess.run([processor, textured, path, "--encode-kit"], check=True)
        manifest = json.loads((parts.ROOT / "test/fixtures/world_content/prop_kit.json").read_bytes())
        manifest["glbs"] = {path.name: identity(path)["sha256"]}
        part = manifest["parts"][0]
        del part["prop"]["fracture"]
        del manifest["fracture_sidecars"]
        part["prop"]["material_slots"] = {"brass": "steel"}
        part["lods"] = [{"level": 0, "glb": path.name}]
        document = source / parts.MANIFEST
        document.write_bytes(turntable.contracts.canonical(manifest))
        archive = self.root / "kit.zip"
        parts.pack(source, archive)
        catalog = self.root / "library"
        (catalog / "manifests").mkdir(parents=True)
        (catalog / "manifests" / (key + ".json")).write_bytes(document.read_bytes())
        bundles = {key: dict(identity(archive), url=parts.release_url(key))}
        pins = {key: {"world_content_sha256": identity(document)["sha256"],
                      "members": {p.name: identity(p) for p in (document, path)}}}
        for name, contents in (("pins", pins), ("bundles", bundles)):
            (catalog / (name + ".json")).write_text(json.dumps(contents), encoding="utf-8")
        kit = parts.catalog(catalog)[key]
        directory = parts.fetch(kit, self.root / "root", self.root / "cache", archive=archive,
                                processor=processor)
        output = self.root / "output"
        turntable.render_kit(kit, directory, output, processor, renderer)
        expected = hashes(output)
        self.assertEqual(len(expected), 34)
        repeat = self.root / "repeat"
        turntable.render_kit(kit, directory, repeat, processor, renderer)
        self.assertEqual(expected, hashes(repeat))
        first = output / part["id"]
        result = json.loads((first / "part.json").read_bytes())
        self.assertEqual([row["triangles"] for row in result["lods"]], [1] * 5)
        self.assertEqual([row["generated"] for row in result["lods"]], [False] + [True] * 4)
        for row in result["lods"]:
            self.assertEqual(row["sha256"], identity(path)["sha256"])
            self.assertRegex(row["mesh_sha256"], "^[a-f0-9]{64}$")
        contact = (output / "contact.png").read_bytes()
        width, height, channels, sheet = turntable.kit_finish.png(contact)
        self.assertEqual((width, height, channels), (900, 448, 3))
        for number, frame in enumerate(result["frames"]):
            self.assertEqual(frame["sha256"], expected[Path(part["id"]) / frame["file"]])
            _, _, _, image = turntable.kit_finish.png((first / frame["file"]).read_bytes())
            row, column = divmod(number, 8)
            # Match the entire thumbnail to its source, including the vertical orientation.
            for line in range(96):
                start = 3 * ((48 + row * 100 + line) * width + 100 + column * 100)
                source_row = 3 * 192 * 2 * line
                for channel in range(3):
                    self.assertEqual(sheet[start+channel:start+288:3],
                                     image[source_row+channel:source_row+576:6])
        self.assertIn("llvmpipe", result["renderer"])
        self.assertEqual(result["bounds"]["min"], [2, 0, 0])
        self.assertEqual(result["bounds"]["max"], [3, 1, 0])
        self.assertEqual(result["materials"][0]["finish"], "painted_worn_metal")
        metal = result["materials"][0]
        self.assertEqual(metal["texture_roles"], ["baseColorTexture"])
        self.assertAlmostEqual(metal["sample_roughness"], .45, delta=.01)
        self.assertGreater(metal["specular_peak"], 4 * metal["specular_off_axis"])
        self.assertGreater(metal["specular_peak"], 0.18)
        self.assertEqual({(f["rig"], f["elevation"], f["azimuth"]) for f in result["frames"]},
                         {(r, e, a) for r in ("studio", "dawn") for e in (15, 45)
                          for a in range(0, 360, 45)})
        for rig in ("studio", "dawn"):
            self.assertGreater(max(f["coverage"] for f in result["frames"] if f["rig"] == rig), 0.1)
        self.assertNotEqual((first / "studio-15-000.png").read_bytes(),
                            (first / "dawn-15-000.png").read_bytes())

    def test_default_morph_pose(self):
        from test_validate_glb_kit import with_targets
        doc, binary = with_targets(1, ("POSITION",))
        doc["nodes"][0].update(weights=[.5], scale=[-1, 1, 1])
        path = self.root / "pose.glb"
        write_glb(path, doc, binary)
        result = turntable.capture(path, self.root / "pose", *self.tools(), morph=True)
        self.assertEqual(result["pose"], "default_weights")
        self.assertAlmostEqual(result["bounds"]["min"][0], -1.005, places=5)
        self.assertAlmostEqual(result["bounds"]["max"][2], .005, places=5)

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
    parser.add_argument("--processor", type=Path)
    parser.add_argument("--renderer", type=Path)
    args, rest = parser.parse_known_args()
    if bool(args.processor) != bool(args.renderer):
        parser.error("supply both --processor and --renderer")
    if not args.processor:
        args = None
    unittest.main(argv=[sys.argv[0], *rest], verbosity=2)
