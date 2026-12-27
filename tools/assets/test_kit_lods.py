"""End-to-end static prop LOD controls, including the pinned parts-library path."""

import argparse
from collections import Counter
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
import zipfile
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
import make_matlib_seed
import meshopt_bundle
from test_matlib import surface as library_surface
from fixtures.make_fixtures import GlbBuilder, make_document, write_glb
from test_part_admission import surface, texture

PROCESSOR = None
CHECKER = None
REGISTRY = parts.ROOT / "data/common/physical_materials.json"
CAPS = (100, 60, 35, 20, 20)
SWITCH_PIXELS = (0, 200, 100, 50, 25)
PANEL_MESHES = ("panel.lmesh", "panel.lod1.lmesh", "panel.lod2.lmesh", "panel.lod3.lmesh",
                "panel.lod4.lmesh")


def panel(path, n=16, *, pin=None, wind=False, growth=False, response=False, extra_triangle=False,
          split=False, scale=1, reverse=False, edges=None):
    """Three patches. Growing leaves split only growth at the bent seam inside draw zero."""
    builder = GlbBuilder()
    expected = set()
    primitives = []
    for patches in ((0, 1), (2,)):
        positions, normals, uvs, indices = [], [], [], []
        for patch in patches:
            start = len(positions) // 3
            for j in range(n + 1):
                for i in range(n + 1):
                    x, y = i / n, j / n
                    if growth:
                        bend = (1 - abs(2 * y - 1)) / 64 if patch + x == 1 else 0
                        positions.extend((patch + x + bend, y, 0))
                        uvs.extend(((patch + x) / 4, y))
                    else:
                        positions.extend((patch + x, y, (x * (1 - x) + y * (1 - y)) / 8))
                        uvs.extend(((x + int(patch == 2)) / 2, y))
                    normals.extend((0, 0, 1))
                    if i < n and j < n:
                        a = start + j * (n + 1) + i
                        b = a + n + 1
                        indices.extend((a, a + 1, b, b, a + 1, b + 1))
        if extra_triangle and primitives:
            start = len(positions) // 3
            positions.extend((4, 0, 0, 5, 0, 0, 4, 1, 0))
            normals.extend((0, 0, 1) * 3)
            uvs.extend((0, 0, 1, 0, 0, 1))
            indices.extend((start, start + 1, start + 2))
        if split:
            # Triangle soup has no shared indices, even in the interior of each patch.
            positions = [positions[3*i+j] for i in indices for j in range(3)]
            normals = [normals[3*i+j] for i in indices for j in range(3)]
            uvs = [uvs[2*i+j] for i in indices for j in range(2)]
            indices = list(range(len(indices)))
        positions = [v * scale for v in positions]
        count = len(positions) // 3
        attrs = {"POSITION": builder.accessor("f", positions, "VEC3", 5126, count=count),
                 "NORMAL": builder.accessor("f", normals, "VEC3", 5126, count=count),
                 "TEXCOORD_0": builder.accessor("f", uvs, "VEC2", 5126, count=count)}
        if response:
            mask = [lane for i in range(count) for lane in (i % 256, 251, 252, 253)]
            attrs["COLOR_0"] = builder.accessor("B", mask, "VEC4", 5121, count=count, normalized=True)
        if wind:
            packed = []
            orders = []
            vertices = []
            for k in range(count):
                # Coincident vertices at x=2 differ only in phase or only in growth order.
                row = k // (n + 1) % (n + 1)
                phase = 17 if growth else 17 + len(primitives)
                lanes = (row * 15, (31 * row) % 256, 255 - row, phase)
                vertex = (*positions[3*k:3*k+3], *normals[3*k:3*k+3], *uvs[2*k:2*k+2], *lanes)
                if growth:
                    rank = count - 1 - k if reverse else k
                    order, = struct.unpack("<f", struct.pack("<f", rank / (count - 1)))
                    orders.extend((-2, order))
                    vertex += (order,)
                vertices.append(vertex)
                expected.add(vertex)
                packed.extend((0, 0, 0, 0, *lanes))
            if edges is not None:
                edges.update(boundaries(vertices, zip(*[iter(indices)] * 3, strict=True)))
            ref = builder.accessor("B", packed, "VEC4", 5121, count=count, normalized=True)
            builder.accessors[ref]["byteOffset"] = 4
            builder.views[-1]["byteStride"] = 8
            attrs["_WIND"] = ref
            if growth:
                ref = builder.accessor("f", orders, "SCALAR", 5126, count=count)
                builder.accessors[ref]["byteOffset"] = 4
                builder.views[-1]["byteStride"] = 8
                attrs["_GROWTH_ORDER"] = ref
        index = builder.accessor("I", indices, "SCALAR", 5125, count=len(indices))
        primitives.append(dict(attributes=attrs, indices=index, material=len(primitives)))
    glass = dict(surface("glass"), name="glass_panel", alphaMode="BLEND")
    glass["pbrMetallicRoughness"]["baseColorFactor"][3] = .5
    doc = dict(asset={"version": "2.0"}, buffers=[{}], bufferViews=builder.views,
               accessors=builder.accessors, meshes=[{"primitives": primitives}],
               nodes=[{"mesh": 0}], scenes=[{"nodes": [0]}], scene=0,
               materials=[surface("matte_dielectric"), glass])
    if pin is not None:
        # Reverse the material table so primitive order cannot stand in for material indices.
        doc["materials"] = [library_surface(pin, "wood_trim", strip="rail"), library_surface(pin)]
        primitives[0]["material"], primitives[1]["material"] = 1, 0
        write_glb(path, doc, bytes(builder.binary))
    else:
        write_glb(path, *texture((doc, bytes(builder.binary)), "baseColorTexture", [(150, 150, 150)]))
    return expected


def peaked_triangle(path, peak):
    builder = GlbBuilder()
    positions = [0, 0, 0, 1, 0, 0, 0, 1, 0, .25, .25, peak]
    attrs = {"POSITION": builder.accessor("f", positions, "VEC3", 5126, count=4),
             "NORMAL": builder.accessor("f", [0, 0, 1] * 4, "VEC3", 5126, count=4),
             "TEXCOORD_0": builder.accessor("f", [0, 0, 1, 0, 0, 1, .25, .25],
                                            "VEC2", 5126, count=4)}
    faces = builder.accessor("I", [0, 1, 3, 3, 1, 2, 0, 3, 2], "SCALAR", 5125, count=9)
    draw = dict(attributes=attrs, indices=faces, material=0)
    doc = dict(asset={"version": "2.0"}, buffers=[{}], bufferViews=builder.views,
               accessors=builder.accessors, meshes=[{"primitives": [draw]}],
               nodes=[{"mesh": 0}], scenes=[{"nodes": [0]}], scene=0,
               materials=[surface("matte_dielectric")])
    write_glb(path, *texture((doc, bytes(builder.binary)), "baseColorTexture", [(150, 150, 150)]))


def mesh(path):
    data = path.read_bytes()
    info = parts.mesh_info(data)
    vertices = list(struct.iter_unpack("<8f", data[28:28 + 32 * info["vertices"]]))
    faces = list(struct.iter_unpack("<3I", data[28 + 32 * info["vertices"]:]))
    return vertices, faces


def growth_mesh(data):
    info = parts.mesh_info(data)
    if info["format"] != "LMS6":
        raise AssertionError("missing growth stream")
    count = info["vertices"]
    end = 28 + 32 * count
    wind = end + 12 * info["triangles"]
    growth = wind + 4 * count
    vertices = struct.iter_unpack("<8f", data[28:end])
    weights = struct.iter_unpack("<4B", data[wind:growth])
    orders = struct.iter_unpack("<f", data[growth:])
    decoded = [v + w + o for v, w, o in zip(vertices, weights, orders, strict=True)]
    return decoded, list(struct.iter_unpack("<3I", data[end:wind]))


def boundaries(vertices, faces):
    # Compare directed edges using the actual vertex tuples, separately per material.
    edges = Counter()
    for face in faces:
        triangle = [vertices[i] for i in face]
        glass = all(v[0] >= 2 for v in triangle)
        if not glass and any(v[0] > 2 for v in triangle):
            raise AssertionError("triangle crosses material boundary")
        for i, v in enumerate(triangle):
            edges[glass, triangle[i - 1], v] += 1
    return edges - Counter({(m, b, a): n for (m, a, b), n in edges.items()})


def identity(path):
    return {"size": path.stat().st_size, "sha256": parts.file_digest(path)}


class KitLods(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Plain unittest discovery over tools/assets imports this module without
        # --processor; the WorldContentKitLodGeneration CTest always passes it.
        if PROCESSOR is None:
            raise unittest.SkipTest("needs --processor (run by the WorldContentKitLodGeneration CTest)")

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.source = self.root / "source"
        self.source.mkdir()
        self.base = self.source / "panel.glb"
        panel(self.base)

    def emit(self, *options):
        return subprocess.run([PROCESSOR, self.base, self.root / "panel.lmesh", "--kit",
                               "--emit-lods", *options], capture_output=True, text=True)

    def plant(self, *, pin=None):
        stages = []
        self.edges = Counter()
        for stage in ("sprout", "young", "adult", "old", "dead"):
            path = self.base if stage == "adult" else self.source / f"{stage}.glb"
            vertices = panel(path, 16 if stage == "adult" else 8, pin=pin, wind=True, growth=True,
                             edges=self.edges if stage == "adult" else None)
            if stage == "adult":
                self.expected = vertices
            stages.append(dict(stage=stage, lods=[dict(level=0, glb=path.name)]))
        growth = dict(schema="luminumbra.plant_growth.v1", root=[0, 0, 0], up="+Y",
                      texture_page="leaves", grows=True, stages=stages)
        part = dict(id="panel", kind="scatter", sound_id="rustle", plant_growth=growth,
                    lods=stages[2]["lods"])
        self.plant_doc = dict(schema=parts.asset_kit.SCHEMA_V2, kit_id="garden",
                              material_version=1, acoustic_version=1, parts=[part],
                              species_variants={"panel": ["panel"]})
        self.manifest = self.source / "manifest.json"
        self.pin_plant()

    def pin_plant(self):
        self.plant_doc["glbs"] = {p.relative_to(self.source).as_posix(): parts.file_digest(p)
                                  for p in self.source.rglob("*.glb")}
        self.manifest.write_bytes(json.dumps(self.plant_doc, sort_keys=True,
                                             separators=(",", ":")).encode())

    def plant_member(self, path, *options):
        return subprocess.run([PROCESSOR, path, self.root / "member.lmesh", "--kit",
                               "--plant-manifest", self.manifest, *options],
                              capture_output=True, text=True)

    def refuse_plant(self, rule):
        self.pin_plant()
        run = self.plant_member(self.base, "--primitive", "0")
        self.assertNotEqual(run.returncode, 0)
        self.assertIn(rule, run.stderr)
        self.assertFalse((self.root / "member.lmesh").exists())
        run = self.compile(self.source, "invalid", parts.file_digest(self.manifest))
        self.assertNotEqual(run.returncode, 0)
        self.assertIn(rule, run.stderr)
        self.assertFalse((self.root / "invalid").exists())
        report, status = parts.report_for_path(self.base, "kit", processor=PROCESSOR, grows=True)
        self.assertEqual(status, 1)
        self.assertEqual(report["findings"][0]["rule_id"], rule)
        with self.assertRaisesRegex(ValueError, rule):
            parts.asset_kit.load_manifest(self.plant_doc,
                                         parts.asset_kit.read_glbs(self.plant_doc, self.source))

    def test_growth_order_absent_escaped_key_keeps_mesh_bytes(self):
        doc, binary = make_document(skinned=False)
        doc["asset"]["extras"] = {"author": "x"}
        write_glb(self.base, doc, binary)
        escaped = self.source / "escaped.glb"
        doc["asset"]["extras"] = {"otherauthor": "x"}
        write_glb(escaped, doc, binary)
        escaped.write_bytes(escaped.read_bytes().replace(b"otherauthor", br"\u0061uthor"))
        self.assertIn(br'"\u0061uthor"', escaped.read_bytes())
        for profile, flags in (("ordinary", []), ("kit", ["--kit"])):
            report, status = parts.report_for_path(escaped, profile)
            self.assertEqual(status, 0, report)
            meshes = []
            for path in (self.base, escaped):
                output = self.root / f"{path.stem}-{profile}.lmesh"
                subprocess.run([PROCESSOR, path, output, *flags], check=True)
                meshes.append(output.read_bytes())
            self.assertEqual(meshes[0], meshes[1])

    def test_growth_order_escaped_keys(self):
        self.plant()
        doc, binary = parts.parse_glb_bytes(self.base.read_bytes())
        attrs = doc["meshes"][0]["primitives"][0]["attributes"]
        order = doc["accessors"][attrs["_GROWTH_ORDER"]]
        view = doc["bufferViews"][order["bufferView"]]
        payload = bytearray(binary)
        for i in range(order["count"]):
            struct.pack_into("<f", payload, view["byteOffset"] + 8 * i, .375)
        # Keep the JSON chunk length unchanged while escaping the first letter.
        order["orderByteOffset"] = order.pop("byteOffset")
        write_glb(self.base, doc, bytes(payload))
        self.base.write_bytes(self.base.read_bytes().replace(b'orderByteOffset', br'\u0062yteOffset'))
        self.refuse_plant("glb.escaped_key")

        order["byteOffset"] = order.pop("orderByteOffset")
        for row in doc["meshes"][0]["primitives"]:
            attributes = row["attributes"]
            attributes["other_GROWTH_ORDER"] = attributes.pop("_GROWTH_ORDER")
        write_glb(self.base, doc, binary)
        self.base.write_bytes(self.base.read_bytes().replace(b'other_GROWTH', br'\u005fGROWTH'))
        for options in ([], ["--kit"]):
            run = subprocess.run([PROCESSOR, self.base, self.root / "hidden.lmesh", *options],
                                 capture_output=True, text=True)
            self.assertNotEqual(run.returncode, 0)
            self.assertIn("glb.escaped_key", run.stderr)
        self.assertFalse((self.root / "hidden.lmesh").exists())

    def test_growth_order_escaped_accessor_type(self):
        self.plant()
        doc, binary = parts.parse_glb_bytes(self.base.read_bytes())
        attrs = doc["meshes"][0]["primitives"][0]["attributes"]
        doc["accessors"][attrs["_GROWTH_ORDER"]]["type"] = "otherSCALAR"
        write_glb(self.base, doc, binary)
        self.base.write_bytes(self.base.read_bytes().replace(b"otherSCALAR", br"\u0053CALAR"))
        self.refuse_plant("glb.escaped_value")

    def test_growth_order_allows_escaped_values(self):
        self.plant()
        doc, binary = parts.parse_glb_bytes(self.base.read_bytes())
        doc["asset"]["generator"] = 'quoted "key": café'
        write_glb(self.base, doc, binary)
        self.pin_plant()
        result = self.plant_member(self.base)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(parts.report_for_path(self.base, "kit", grows=True)[1], 0)

    def test_growth_order_compressed_fallback_and_placeholder(self):
        self.plant()
        panel(self.base, 4, wind=True, growth=True)
        encoded = self.root / "packed.glb"
        result = subprocess.run([PROCESSOR, self.base, encoded, "--encode-kit"],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("plant.order_compressed", result.stderr)
        self.assertFalse(encoded.exists())
        doc, binary = parts.parse_glb_bytes(self.base.read_bytes())
        attrs = doc["meshes"][0]["primitives"][1]["attributes"]
        order = doc["accessors"][attrs["_GROWTH_ORDER"]]
        view = doc["bufferViews"][order["bufferView"]]
        # Vertex codec v0, one block with zero deltas, padded tail and a NaN seed.
        self.assertEqual((order["count"], view["byteStride"]), (25, 8))
        stream = b"\xa0" + bytes(8) + bytes(24) + struct.pack("<ff", 0, math.nan)
        binary += bytes(-len(binary) % 4)
        ext = "EXT_meshopt_compression"
        doc["extensionsUsed"] = [ext]
        view["extensions"] = {ext: dict(buffer=0, byteOffset=len(binary),
                                        byteLength=len(stream), byteStride=8,
                                        count=25, mode="ATTRIBUTES")}
        write_glb(self.base, doc, binary + stream)
        decoded = self.root / "unpacked.glb"
        subprocess.run([PROCESSOR, self.base, decoded, "--decode-kit"], check=True)
        unpacked, data = parts.parse_glb_bytes(decoded.read_bytes())
        start = unpacked["bufferViews"][order["bufferView"]]["byteOffset"]
        self.assertTrue(math.isnan(struct.unpack_from("<f", data, start + 4)[0]))
        self.assertIn("GLB digest mismatch", self.plant_member(self.base).stderr)
        self.refuse_plant("plant.order_compressed")
        doc["extensionsRequired"] = [ext]
        doc["buffers"].append(dict(byteLength=view["byteLength"],
                                   extensions={ext: {"fallback": True}}))
        view.update(buffer=1, byteOffset=0)
        write_glb(self.base, doc, binary + stream)
        self.refuse_plant("plant.order_compressed")

    def test_growth_order_requires_one_uncompressed_buffer(self):
        import prepare_kit_browser as browser

        self.plant()
        doc, binary = parts.parse_glb_bytes(self.base.read_bytes())
        for change in ({"extensionsUsed": ["EXT_meshopt_compression"]},
                       {"buffers": [*doc["buffers"], {"byteLength": 4}]}):
            with self.subTest(change=change):
                write_glb(self.base, {**doc, **change}, binary)
                self.refuse_plant("plant.order_compressed")
                with self.assertRaisesRegex(ValueError, "one embedded GLB buffer"):
                    browser.compile_lod(self.base, parts.file_digest(self.base), PROCESSOR,
                                        parts.file_digest(PROCESSOR), self.root, False,
                                        grows=True, manifest=self.manifest)

    def test_growth_order_rejects_redirected_member_and_directory(self):
        self.plant()
        young = self.source / "young.glb"
        external = self.root / young.name
        young.rename(external)
        try:
            young.symlink_to(external)
        except OSError as error:
            self.skipTest(f"symlinks unavailable: {error}")
        result = self.plant_member(young)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kit.lod.link", result.stderr)
        young.unlink()
        nested = self.source / "stages"
        nested.mkdir()
        member = nested / young.name
        external.rename(member)
        stages = self.plant_doc["parts"][0]["plant_growth"]["stages"]
        stages[1]["lods"][0]["glb"] = "stages/young.glb"
        self.pin_plant()
        nested.rename(self.root / "outside")
        nested.symlink_to(self.root / "outside", target_is_directory=True)
        result = self.plant_member(member)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kit.lod.link", result.stderr)
        self.assertFalse((self.root / "member.lmesh").exists())

    def test_growth_order_member_parent_spelling(self):
        self.plant()
        parent = self.source.with_name(self.source.name.upper())
        if not parent.exists() or not parent.samefile(self.source):
            self.skipTest("requires case-insensitive parent paths")
        result = self.plant_member(parent / self.base.name)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(set(growth_mesh((self.root / "member.lmesh").read_bytes())[0]),
                         self.expected)

    def test_growth_order_probe_requires_complete_mesh(self):
        from authoring.probes.compiled_readback import static_readback

        self.plant()
        result = self.plant_member(self.base)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = (self.root / "member.lmesh").read_bytes()
        report = static_readback(data)
        self.assertEqual(report["compiled_bounds"], {"min": [0, 0, 0], "max": [3, 1, 0]})
        end = 28 + 32 * report["vertices"]
        for damaged in (data[:end], data[:-1], data[:-4] + struct.pack("<f", math.nan)):
            with self.assertRaises(ValueError):
                static_readback(damaged)

    def test_growth_order_browser_draws(self):
        import prepare_kit_browser as browser

        self.plant()
        for path in self.source.glob("*.glb"):
            doc, binary = parts.parse_glb_bytes(path.read_bytes())
            doc["materials"][1] = dict(surface("matte_dielectric"), name="leaf")
            doc["nodes"] = [dict(mesh=0, scale=[2, 2, 2]), dict(mesh=0)]
            doc["scenes"] = [dict(nodes=[0, 1])]
            if path == self.base:
                del doc["scene"], doc["scenes"]
            # The prefab's first material uses UV1. UV0 would collapse the entire map.
            attrs = doc["meshes"][0]["primitives"][0]["attributes"]
            doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]["texCoord"] = 1
            attrs["TEXCOORD_1"] = attrs["TEXCOORD_0"]
            count = doc["accessors"][attrs["POSITION"]]["count"]
            builder = GlbBuilder()
            builder.binary.extend(binary)
            builder.views = doc["bufferViews"]
            builder.accessors = doc["accessors"]
            attrs["TEXCOORD_0"] = builder.accessor("f", [0] * (count * 2), "VEC2", 5126,
                                                    count=count)
            write_glb(path, doc, bytes(builder.binary))
        self.pin_plant()
        installed, catalog, cache = (self.root / name for name in ("installed", "catalog", "cache"))
        catalog.mkdir()
        key, archive = "garden-v1", "a" * 64
        tree = installed / key / archive
        tree.parent.mkdir(parents=True)
        self.source.rename(tree)
        pins = {key: {"members": {p.name: identity(p) for p in tree.iterdir()}}}
        (catalog / "pins.json").write_text(json.dumps(pins), encoding="utf-8")
        (catalog / "bundles.json").write_text(json.dumps({key: {"sha256": archive}}),
                                              encoding="utf-8")
        browser.prepare(catalog, installed, cache, PROCESSOR)
        digest = self.plant_doc["glbs"]["panel.glb"]
        receipt = json.loads((cache / "index.json").read_bytes())[digest]
        self.assertIn("generation", receipt, receipt)
        output = cache / ".luminumbra-author" / "generations" / receipt["generation"]
        prefab = json.loads((output / "prefab.json").read_bytes())
        self.assertEqual(len(prefab["nodes"]), 2)
        draws = prefab["meshes"]["asset_0"]
        self.assertEqual(len(draws), 2)
        actual, edges, triangles = set(), Counter(), 0
        for draw in draws:
            vertices, faces = growth_mesh((output / draw["file"]).read_bytes())
            actual.update(vertices)
            edges.update(boundaries(vertices, faces))
            triangles += len(faces)
        self.assertEqual(triangles, 1536)
        self.assertEqual(actual, self.expected)
        self.assertEqual(edges, self.edges)
        self.assertEqual(parts.file_digest(tree / "panel.glb"), digest)

    def test_growth_order_standalone_material_library(self):
        library = self.root / "seed"
        pin = make_matlib_seed.generate(library)
        self.plant(pin=pin)
        archive = self.root / "garden.zip"
        parts.pack(self.source, archive)
        members = {p.name: identity(p) for p in self.source.iterdir()}
        kit = parts.Kit("garden-v1", identity(archive), members, parts.file_digest(self.manifest))
        cache = self.root / "cache"
        with mock.patch.object(parts, "catalog", return_value={kit.name: kit}):
            # Validate the local candidate, cached extraction and installed tree.
            for action, root, extra in (("fetch", "first", ["--archive", archive]),
                                        ("fetch", "second", []), ("admit", "second", [])):
                args = ["parts_library", action, kit.name, "--offline", "--root", self.root / root,
                        "--cache", cache, "--processor", PROCESSOR, "--matlib", library, pin,
                        REGISTRY, *extra]
                with mock.patch.object(sys, "argv", list(map(str, args))), \
                        mock.patch("builtins.print") as output:
                    parts.main()
                if action == "admit":
                    compiled = json.loads(output.call_args.args[0])
                    self.assertEqual(len(compiled["parts"]["panel"]), 5)

    def test_growth_order_standalone_sound(self):
        if CHECKER is None:
            self.skipTest("needs --checker")
        self.plant()
        sidecar = self.root / "garden.sound.json"
        binding = dict(sound_id="rustle", acoustic_class="rustle", event="ambient_forest")
        sounds = dict(schema="luminumbra.part_sound.v1", kit_id="garden", material_version=1,
                      acoustic_version=1, bindings=[binding])
        members = {p.name: identity(p) for p in self.source.iterdir()}

        def admit(pin=None):
            sidecar.write_bytes(json.dumps(sounds).encode())
            kit = parts.Kit("garden", {}, members, parts.file_digest(self.manifest),
                            (sidecar, pin or parts.file_digest(sidecar)))
            return parts.admit(kit, self.source, CHECKER, PROCESSOR)

        self.assertEqual(len(admit()["parts"]["panel"]), 5)
        with self.assertRaises(subprocess.CalledProcessError) as failure:
            admit("0" * 64)
        self.assertEqual(failure.exception.cmd[0], CHECKER)
        binding["acoustic_class"] = "contact"
        with self.assertRaises(subprocess.CalledProcessError) as failure:
            admit()
        self.assertEqual(failure.exception.cmd[0], CHECKER)

    def add_prop(self):
        path = self.source / "prop.glb"
        panel(path)
        fixture = parts.ROOT / "test/fixtures/world_content/prop_kit.json"
        prop = json.loads(fixture.read_bytes())["parts"][0]
        del prop["prop"]["fracture"]
        prop["lods"] = [dict(level=0, glb=path.name)]
        prop["prop"]["material_slots"] = {"part": "steel", "glass_panel": "glass"}
        self.plant_doc["parts"].append(prop)
        self.pin_plant()

    def test_growth_order_standalone_and_mixed_admission(self):
        self.plant()
        for mixed in (False, True):
            if mixed:
                self.add_prop()
            members = {p.name: identity(p) for p in self.source.iterdir()}
            kit = parts.Kit("garden", {}, members, parts.file_digest(self.manifest))
            with mock.patch.object(subprocess, "run", wraps=subprocess.run) as calls:
                compiled = parts.admit(kit, self.source, None, PROCESSOR)
            self.assertEqual(set(compiled["parts"]), {p["id"] for p in self.plant_doc["parts"]})
            commands = [call.args[0] for call in calls.call_args_list]
            stages = [args[1].name for args in commands if "--plant-manifest" in args
                      and args[2].suffix == ".lmesh" and self.manifest in args]
            self.assertCountEqual(stages, ["sprout.glb", "young.glb", "old.glb", "dead.glb"])

    def test_growth_order_mixed_zip_admission(self):
        import prepare_kit_browser as browser

        self.plant()
        self.add_prop()
        members = {p.name: identity(p) for p in self.source.iterdir()}
        kit = parts.Kit("garden-v1", {"size": 0}, members, parts.file_digest(self.manifest))
        output = self.root / "candidate.zip"
        report = meshopt_bundle.encode(kit, self.source, output, PROCESSOR)
        with zipfile.ZipFile(output) as archive:
            encoded = json.loads(archive.read(parts.MANIFEST))
            stages = parts.asset_kit.plant_members(encoded["parts"])
            self.assertEqual(len(stages), 5)
            for name in stages:
                self.assertEqual(archive.read(name), (self.source / name).read_bytes())
            prop = archive.read("prop.glb")
            self.assertIn(b"EXT_meshopt_compression", prop)
            self.assertEqual(encoded["glbs"]["prop.glb"], hashlib.sha256(prop).hexdigest())
        # Without stages, full inventory validation still uses the original GLB reader.
        ordinary = dict(encoded, parts=encoded["parts"][1:],
                        glbs={"prop.glb": encoded["glbs"]["prop.glb"]})
        del ordinary["species_variants"]
        with self.assertRaisesRegex(ValueError, "GLB must declare exactly one buffer"):
            parts.asset_kit.load_manifest(ordinary, {"prop.glb": prop},
                                          parts.asset_kit.material_ids(REGISTRY),
                                          processor=PROCESSOR)
        pin = hashlib.sha256(meshopt_bundle.canonical(encoded)).hexdigest()
        candidate = parts.Kit(kit.name, identity(output), report["members"], pin)
        installed = self.root / "tree"
        tree = parts.fetch(candidate, installed, self.root / "cache",
                           offline=True, archive=output, processor=PROCESSOR)
        compiled = parts.admit(candidate, tree, None, PROCESSOR)
        self.assertEqual(set(compiled["parts"]), {"panel", "tin_cup"})
        catalog = self.root / "catalog"
        catalog.mkdir()
        pins = {kit.name: {"members": candidate.members}}
        (catalog / "pins.json").write_bytes(meshopt_bundle.canonical(pins))
        bundles = {kit.name: candidate.archive}
        (catalog / "bundles.json").write_bytes(meshopt_bundle.canonical(bundles))
        cache = self.root / "browser"
        browser.prepare(catalog, installed, cache, PROCESSOR)
        receipts = json.loads((cache / "index.json").read_bytes())
        receipt = receipts[encoded["glbs"]["prop.glb"]]
        self.assertIn("glass", receipt["finishes"].values())
        self.assertEqual((tree / "prop.glb").read_bytes(), prop)
        # Even the equivalent original geometry must fail the encoded inventory pin.
        (tree / "prop.glb").write_bytes((self.source / "prop.glb").read_bytes())
        with self.assertRaisesRegex(ValueError, "GLB digest mismatch prop.glb"):
            parts.admit(candidate, tree, None, PROCESSOR)

    def test_growth_order_follows_vertices_through_welding_fetch_and_lods(self):
        self.plant()
        pin = parts.file_digest(self.manifest)
        kit = parts.Kit("garden", {}, self.plant_doc["glbs"], pin)
        self.assertEqual(set(parts.validate_parts(kit, self.source, PROCESSOR)), set(kit.members))
        result = self.compile(self.source, "garden", pin)
        self.assertEqual(result.returncode, 0, result.stderr)
        directory = self.root / "garden"
        rows = parts.kit_lods.readback(directory, self.plant_doc, pin)["parts"]["panel"]
        result = self.emit("--plant-manifest", self.manifest)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertLess(len({v[:-1] for v in self.expected}), len(self.expected))

        seam = [(a, b) for _, a, b in self.edges if a[6] == b[6] == .25]
        self.assertEqual(len(seam), 32)
        self.assertTrue(any(a[0] > 1 for a, _ in seam))
        for a, b in seam:
            self.assertTrue(any(c[:-1] == b[:-1] and d[:-1] == a[:-1]
                                and c[-1] != b[-1] and d[-1] != a[-1] for c, d in seam))

        def read_vertices(data):
            vertices, faces = growth_mesh(data)
            self.assertEqual(len(set(vertices)), len(vertices))
            self.assertEqual(boundaries(vertices, faces), self.edges)
            # Swap just the indices of the two copies at the bend. The vertex set stays intact.
            copies = [i for i, v in enumerate(vertices) if v[6:8] == (.25, .5)]
            self.assertEqual(len(copies), 2)
            left, right = copies
            swap = {left: right, right: left}
            changed = [tuple(swap.get(i, i) for i in face) for face in faces]
            self.assertNotEqual(boundaries(vertices, changed), self.edges)
            return set(vertices)

        for level, row in enumerate(rows):
            data = (self.root / row["mesh"]).read_bytes()
            self.assertEqual(data, (directory / row["mesh"]).read_bytes())
            actual = read_vertices(data)
            if level == 0:
                self.assertEqual(actual, self.expected)
            else:
                self.assertTrue(actual and actual < self.expected)
            for damaged in (data[:-1], data + b"x", data[:-4] + struct.pack("<f", math.nan),
                            data[:-4] + struct.pack("<f", 1.1), b"LMS5" + data[4:]):
                with self.assertRaises(ValueError):
                    parts.mesh_info(damaged)

        compact = self.root / "compact.lmesh"
        subprocess.run([PROCESSOR, self.base, compact, "--kit", "--plant-manifest",
                        self.manifest, "--max-tris", "300"], check=True)
        actual = read_vertices(compact.read_bytes())
        self.assertTrue(actual and actual < self.expected)

    def test_growth_order_authored_lod_preserves_its_own_seam(self):
        self.plant()
        edges = Counter()
        for stage in self.plant_doc["parts"][0]["plant_growth"]["stages"]:
            path = self.source / (stage["stage"] + "_coarse.glb")
            adult = stage["stage"] == "adult"
            vertices = panel(path, 8, wind=True, growth=True, reverse=True,
                             edges=edges if adult else None)
            if adult:
                expected = vertices
            stage["lods"].append(dict(level=1, glb=path.name))
        self.pin_plant()
        pin = parts.file_digest(self.manifest)
        result = self.compile(self.source, "authored", pin)
        self.assertEqual(result.returncode, 0, result.stderr)
        directory = self.root / "authored"
        rows = parts.kit_lods.readback(directory, self.plant_doc, pin)["parts"]["panel"]
        self.assertEqual([r["generated"] for r in rows], [False, False, True, True, True])
        self.assertEqual(rows[1]["material_glb"], "adult_coarse.glb")
        for level, row in enumerate(rows):
            vertices, faces = growth_mesh((directory / row["mesh"]).read_bytes())
            self.assertEqual(boundaries(vertices, faces), edges if level == 1 else self.edges)
            if level == 1:
                self.assertEqual(set(vertices), expected)

    def test_growth_order_manifest_checks_nonadult_stages_before_compilation(self):
        self.plant()
        path = self.source / "sprout.glb"
        panel(path, 8, wind=True)
        self.pin_plant()
        run = self.compile(self.source, "incomplete", parts.file_digest(self.manifest))
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("sprout.glb: plant.order_missing", run.stderr)
        self.assertFalse((self.root / "incomplete").exists())

    def test_growth_order_requires_declared_pinned_stage(self):
        self.plant()
        output = self.root / "result.lmesh"

        def refuse(rule, *options, source=self.base):
            run = subprocess.run([PROCESSOR, source, output, *options],
                                 capture_output=True, text=True)
            self.assertNotEqual(run.returncode, 0)
            self.assertIn(rule, run.stderr)
            self.assertFalse(output.exists())

        for profile, flags in (("ordinary", ()), ("kit", ("--kit",))):
            report, status = parts.report_for_path(self.base, profile=profile)
            self.assertNotEqual(status, 0)
            self.assertIn("plant.order_forbidden", {r["rule_id"] for r in report["findings"]})
            refuse("plant.order_forbidden", *flags)
        refuse("plant.order_forbidden", "--wind")
        refuse("requires --kit", "--plant-manifest", self.manifest)
        options = ["--kit", "--plant-manifest", self.manifest]
        copy_path = self.root / "copy.glb"
        copy_path.write_bytes(self.base.read_bytes())
        refuse("missing from the kit inventory", *options, source=copy_path)
        part = self.plant_doc["parts"][0]
        part["plant_growth"]["grows"] = False
        self.pin_plant()
        refuse("plant.order_forbidden", *options)
        part["plant_growth"]["grows"] = True
        self.pin_plant()
        self.base.write_bytes((self.source / "young.glb").read_bytes())
        refuse("GLB digest mismatch", *options)
        del part["plant_growth"]
        for name in ("sprout", "young", "old", "dead"):
            part["lods"].append(dict(level=len(part["lods"]), glb=name + ".glb"))
        self.pin_plant()
        refuse("expected a plant_growth stage model", *options)

    def test_growth_order_refusals_include_unselected_primitives(self):
        self.plant()
        doc, binary = parts.parse_glb_bytes(self.base.read_bytes())
        attrs = doc["meshes"][0]["primitives"][1]["attributes"]
        order = doc["accessors"][attrs["_GROWTH_ORDER"]]
        view = doc["bufferViews"][order["bufferView"]]
        start = view["byteOffset"] + order["byteOffset"]
        output = self.root / "refused.lmesh"

        def refuse(rule, payload=binary):
            write_glb(self.base, doc, payload)
            self.pin_plant()
            run = subprocess.run([PROCESSOR, self.base, output, "--kit",
                                  "--plant-manifest", self.manifest, "--primitive", "0"],
                                 capture_output=True, text=True)
            self.assertNotEqual(run.returncode, 0)
            self.assertIn(rule, run.stderr)
            self.assertFalse(output.exists())

        original = order.copy()
        for field, value, rule in (("type", "VEC2", "plant.order_format"),
                                   ("type", 1, "plant.order_format"),
                                   ("componentType", 5125, "plant.order_format"),
                                   ("componentType", 5126.0, "plant.order_format"),
                                   ("normalized", True, "plant.order_normalized"),
                                   ("normalized", 0, "plant.order_normalized"),
                                   ("count", order["count"] - 1, "plant.order_count"),
                                   ("count", order["count"] + 1, "plant.order_count"),
                                   ("count", True, "plant.order_count"),
                                   ("sparse", {}, "accessor.sparse"),
                                   ("byteOffset", 8, "accessor.data")):
            with self.subTest(field=field, value=value):
                order[field] = value
                refuse(rule)
                order.clear()
                order.update(original)
        for value in (-.01, 1.01, math.nan, math.inf, -math.inf):
            with self.subTest(value=value):
                payload = bytearray(binary)
                struct.pack_into("<f", payload, start, value)
                refuse("plant.order_range", bytes(payload))
        for attr, rule in (("_WIND", "attribute.wind_missing"),
                           ("_GROWTH_ORDER", "plant.order_missing")):
            saved = attrs.pop(attr)
            refuse(rule)
            attrs[attr] = saved
        attrs["_UNKNOWN"] = attrs["_GROWTH_ORDER"]
        refuse("attribute.custom")

    def test_growth_order_absent_keeps_exact_wind_bytes(self):
        self.plant()
        doc, binary = make_document(skinned=False)
        builder = GlbBuilder()
        builder.binary.extend(binary)
        builder.views = doc["bufferViews"]
        builder.accessors = doc["accessors"]
        wind = bytes((0, 0, 0, 0, 17, 33, 1, 7, 255, 127, 88, 56))
        attrs = doc["meshes"][0]["primitives"][0]["attributes"]
        attrs["_WIND"] = builder.accessor("B", list(wind), "VEC4", 5121,
                                           count=3, normalized=True)
        write_glb(self.base, doc, bytes(builder.binary))
        output = self.root / "wind.lmesh"
        subprocess.run([PROCESSOR, self.base, output, "--kit"], check=True)
        expected = struct.pack("<4sII4f", b"LMS5", 3, 3, .5, .5, 0, math.sqrt(.5))
        for x, y in ((0, 0), (1, 0), (0, 1)):
            expected += struct.pack("<8f", x, y, 0, 0, 0, 1, x, y)
        expected += struct.pack("<3I", 0, 1, 2) + wind
        self.assertEqual(output.read_bytes(), expected)

        # Presence comes from the declaration, even when every order is zero.
        for grows in (False, True):
            if grows:
                attrs["_GROWTH_ORDER"] = builder.accessor("f", [0, 0, 0], "SCALAR", 5126, count=3)
                builder.accessors[-1]["normalized"] = False
            for path in self.source.glob("*.glb"):
                write_glb(path, doc, bytes(builder.binary))
            self.plant_doc["parts"][0]["plant_growth"]["grows"] = grows
            self.pin_plant()
            stage = self.root / f"stage-{grows}.lmesh"
            subprocess.run([PROCESSOR, self.source / "young.glb", stage, "--kit",
                            "--plant-manifest", self.manifest], check=True)
            stage_bytes = b"LMS6" + expected[4:] + bytes(12) if grows else expected
            self.assertEqual(stage.read_bytes(), stage_bytes)

    def test_wind_stream_survives_welding_and_all_generated_levels(self):
        expected = panel(self.base, wind=True, response=True)
        kit, tree = self.bundle()
        result = self.compile(tree, "wind", kit.world_content_sha256)
        self.assertEqual(result.returncode, 0, result.stderr)
        directory = self.root / "wind"
        source = json.loads((tree / "manifest.json").read_bytes())
        rows = parts.kit_lods.readback(directory, source, kit.world_content_sha256)["parts"]["panel"]
        for level, row in enumerate(rows):
            data = (directory / row["mesh"]).read_bytes()
            magic, count, indices = struct.unpack_from("<4sII", data)
            self.assertEqual(magic, b"LMS5")
            end = 28 + 32 * count
            vertices = struct.iter_unpack("<8f", data[28:end])
            weights = struct.iter_unpack("<4B", data[end + 4 * indices:])
            actual = {v + w for v, w in zip(vertices, weights, strict=True)}
            self.assertEqual(len(actual), count)
            if level == 0:
                self.assertEqual(actual, expected)
            else:
                self.assertTrue(actual and actual < expected)

    def test_rigid_response_only_contributes_red(self):
        panel(self.base, response=True)
        result = self.emit()
        self.assertEqual(result.returncode, 0, result.stderr)
        data = (self.root / "panel.lmesh").read_bytes()
        magic, count, indices = struct.unpack_from("<4sII", data)
        self.assertEqual(magic, b"LMS5")
        tail = data[28 + count * 32 + indices * 4:]
        self.assertEqual(len(tail), 4 * count)
        self.assertEqual(set(tail[::4]), set(range(256)))
        self.assertTrue(all(g == b == a == 0 for _, g, b, a in struct.iter_unpack("<4B", tail)))

    def test_wind_must_be_present_on_every_authored_level(self):
        panel(self.base, wind=True)
        with self.assertRaisesRegex(ValueError, "kit.lod.wind"):
            self.bundle(2)
        pin = parts.file_digest(self.source / "manifest.json")
        result = self.compile(self.source, "missing-wind", pin)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kit.lod.wind", result.stderr)

    def test_missing_levels_and_seams(self):
        result = self.emit()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.root / "panel.lod3.lmesh").is_file(), "missing LOD3")
        reference = self.root / "reference.lmesh"
        subprocess.run([PROCESSOR, self.base, reference, "--kit"], check=True)
        self.assertEqual((self.root / "panel.lmesh").read_bytes(), reference.read_bytes())
        vertices, faces = mesh(self.root / "panel.lmesh")
        self.assertEqual(len(faces), 1536)
        edges = boundaries(vertices, faces)
        self.assertEqual(len(edges), 192)
        for level in (1, 2, 3, 4):
            coarse, triangles = mesh(self.root / f"panel.lod{level}.lmesh")
            self.assertGreater(len(triangles), 0)
            self.assertLessEqual(len(triangles), len(faces) * CAPS[level] // 100)
            self.assertTrue(set(coarse) <= set(vertices))
            vertices = coarse
            self.assertEqual(boundaries(coarse, triangles), edges)

    def test_weld_before_finding_open_edges(self):
        result = self.emit()
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = [(self.root / name).read_bytes() for name in PANEL_MESHES[1:]]
        panel(self.base, split=True)
        result = self.emit()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([(self.root / name).read_bytes() for name in PANEL_MESHES[1:]], expected)

    def test_cap_applies_across_both_draws(self):
        panel(self.base, 32)
        kit, tree = self.bundle()
        directory = self.root / "capped"
        for name in ("capped", "repeat"):
            result = self.compile(tree, name, kit.world_content_sha256)
            self.assertEqual(result.returncode, 0, result.stderr)
        source = json.loads((tree / "manifest.json").read_bytes())
        rows = parts.kit_lods.readback(directory, source, kit.world_content_sha256)["parts"]["panel"]
        self.assertGreater(rows[0]["triangles"] * CAPS[3] // 100, 600)
        self.assertLessEqual(rows[4]["triangles"], rows[3]["triangles"])
        tail = rows[4]
        self.assertLessEqual(tail["triangles"], 600)
        self.assertGreater(tail["triangles"], 0)
        self.assertEqual([draw["material"] for draw in tail["draws"]], [0, 1])
        output = directory / tail["mesh"]
        self.assertEqual(output.read_bytes(), (self.root / "repeat" / tail["mesh"]).read_bytes())
        self.assertEqual(boundaries(*mesh(output)), boundaries(*mesh(directory / "panel.lmesh")))

    def test_locked_perimeters_can_exceed_the_combined_tail_cap(self):
        # Each patch needs at least 208 - 2 triangles to retain its perimeter.
        # Both draws fit separately, but together they need at least 618.
        panel(self.base, 52)
        result = self.emit()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kit.lod.budget: LOD4", result.stderr)
        self.assertFalse(list(self.root.glob("*.lmesh")))

    def test_locked_budget_is_not_best_effort(self):
        panel(self.base, 2)
        result = self.emit()
        self.assertNotEqual(result.returncode, 0, "protected edges prevent the requested reduction")
        self.assertIn("kit.lod.budget", result.stderr)
        self.assertFalse(list(self.root.glob("*.lmesh")))
        kit, tree = self.bundle()
        rejected = self.compile(tree, "locked", kit.world_content_sha256)
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn("kit.lod.budget", rejected.stderr)
        self.assertFalse((self.root / "locked/kit.lods.json").exists())

    def test_ordinary_lod_export_keeps_two_variants(self):
        subprocess.run([PROCESSOR, self.base, self.root / "tree.lmesh", "--emit-lods"], check=True)
        self.assertEqual(sorted(p.name for p in self.root.glob("*.lmesh")),
                         ["tree.lmesh", "tree.lod1.lmesh", "tree.lod2.lmesh"])

    def test_kit_cannot_decimate_its_reference(self):
        result = self.emit("--max-tris", "100")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kit.lod", result.stderr)

    def library_panel(self, n=16):
        library = self.root / "seed"
        self.pin = make_matlib_seed.generate(library)
        panel(self.base, n, pin=self.pin)
        return ["--matlib", library, self.pin, REGISTRY]

    def test_library_draws_per_level(self):
        options = self.library_panel()
        reference = self.root / "reference.lmesh"
        subprocess.run([PROCESSOR, self.base, reference, "--kit", *options], check=True)
        names = PANEL_MESHES
        outputs = []
        # Replay in both a clean directory and over a complete prior generation.
        for run in ("first", "second", "second"):
            directory = self.root / run
            directory.mkdir(exist_ok=True)
            subprocess.run([PROCESSOR, self.base, directory / names[0], *options,
                            "--emit-lods", "--kit"], check=True)
            outputs.append({p.name: p.read_bytes() for p in directory.iterdir()})
        self.assertEqual(outputs[0], outputs[1])
        self.assertEqual(outputs[0], outputs[2])
        self.assertEqual(set(outputs[0]), set(names) | {name + ".matlib.json" for name in names})
        for suffix in ("", ".matlib.json"):
            self.assertEqual(outputs[0][names[0] + suffix], Path(str(reference) + suffix).read_bytes())
        for level, name in enumerate(names):
            path = self.root / "first" / name
            vertices, faces = mesh(path)
            self.assertEqual(path.read_bytes()[:4], b"LMSH")
            self.assertLessEqual(len(faces), 1536 * CAPS[level] // 100)
            # Derive the expected split from geometry, independently of the companion.
            left = sum(all(vertices[i][0] <= 2 for i in face) for face in faces)
            self.assertTrue(0 < left < len(faces))
            self.assertTrue(all(vertices[i][0] <= 2 for face in faces[:left] for i in face))
            self.assertTrue(all(vertices[i][0] >= 2 for face in faces[left:] for i in face))
            self.assertEqual(json.loads(outputs[0][name + ".matlib.json"]), {
                "schema": "luminumbra.matlib.draws.v2", "base_color_space": "srgb",
                "sha256": self.pin,
                "mesh_sha256": parts.file_digest(path),
                "ranges": [{"id": "wood_raw", "strip": "", "count": left * 3},
                           {"id": "wood_trim", "strip": "rail", "count": (len(faces) - left) * 3}]})

    def test_library_selected_primitive(self):
        options = [*self.library_panel(), "--primitive", "1"]
        result = self.emit(*options)
        self.assertEqual(result.returncode, 0, result.stderr)
        # The separate single-draw decimator also needs the final count in its binding.
        reduced = self.root / "reduced.lmesh"
        subprocess.run([PROCESSOR, self.base, reduced, "--kit", *options, "--max-tris", "100"],
                       check=True)
        self.assertLess(len(mesh(reduced)[1]), 512)
        for path in [reduced, *(self.root / name for name in PANEL_MESHES)]:
            vertices, faces = mesh(path)
            self.assertTrue(faces and all(v[0] >= 2 for v in vertices))
            table = json.loads(Path(str(path) + ".matlib.json").read_bytes())
            self.assertEqual(table["mesh_sha256"], parts.file_digest(path))
            self.assertEqual(table["ranges"], [
                {"id": "wood_trim", "strip": "rail", "count": 3 * len(faces)}])

    def test_library_option_keeps_unlinked_kit_textures(self):
        library = self.root / "seed"
        pin = make_matlib_seed.generate(library)
        result = self.emit("--matlib", library, pin, REGISTRY)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.root / "panel.lmesh.textures.json").is_file())
        self.assertEqual(len(list(self.root.glob("*.lmesh"))), len(PANEL_MESHES))
        self.assertFalse(list(self.root.glob("*.matlib.json")))

    def test_library_refusals_leave_no_outputs(self):
        options = self.library_panel()
        result = subprocess.run([PROCESSOR, self.base, self.root / "panel.lmesh", "--emit-lods",
                                 *options], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--matlib requires --kit", result.stderr)
        for args, rule in (([], "matlib.required"),
                           (["--matlib", self.root / "seed", "0" * 64, REGISTRY], "matlib.pin"),
                           ([*options, "--max-tris", "100"], "kit.lod"),
                           ([*options, "--bake-wear"], "matlib.wear")):
            with self.subTest(rule=rule):
                result = self.emit(*args)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(rule, result.stderr)
                self.assertEqual({p.name for p in self.root.iterdir()}, {"seed", "source"})

    def test_library_locked_budget_leaves_no_outputs(self):
        result = self.emit(*self.library_panel(n=2))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kit.lod.budget", result.stderr)
        self.assertEqual({p.name for p in self.root.iterdir()}, {"seed", "source"})

    def test_library_blocked_companion_preserves_previous_outputs(self):
        options = self.library_panel()
        previous = self.root / "panel.lmesh"
        previous.write_bytes(b"previous")
        blocked = self.root / "panel.lod3.lmesh.matlib.json"
        blocked.mkdir()
        result = self.emit(*options)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("mesh.output", result.stderr)
        self.assertEqual(previous.read_bytes(), b"previous")
        self.assertEqual(set(self.root.glob("panel*")), {previous, blocked})

    def test_kit_lods_refuse_stale_library_companion(self):
        stale = self.root / "panel.lod2.lmesh.matlib.json"
        stale.write_bytes(b"stale")
        result = self.emit()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("matlib.stale", result.stderr)
        self.assertEqual(stale.read_bytes(), b"stale")
        self.assertEqual(list(self.root.glob("panel*")), [stale])

    def bundle(self, levels=1, *, extra_triangle=False):
        doc = json.loads((parts.ROOT / "test/fixtures/world_content/prop_kit.json").read_bytes())
        part = doc["parts"][0]
        del part["prop"]["fracture"]
        del doc["fracture_sidecars"]
        part["id"] = "panel"
        part["prop"]["material_slots"] = {"part": "steel", "glass_panel": "glass"}
        part["lods"] = [{"level": 0, "glb": "panel.glb"}]
        for level in range(1, levels):
            name = f"custom{level}.glb"
            panel(self.source / name, (0, 14, 12, 11, 10)[level],
                  extra_triangle=extra_triangle and level == 4)
            part["lods"].append({"level": level, "glb": name})
        doc["glbs"] = {p.name: parts.file_digest(p) for p in self.source.glob("*.glb")}
        raw = json.dumps(doc, sort_keys=True, separators=(",", ":")).encode()
        (self.source / "manifest.json").write_bytes(raw)
        library = self.root / "library"
        (library / "manifests").mkdir(parents=True)
        name = "panels-v1"
        (library / "manifests" / f"{name}.json").write_bytes(raw)
        archive = self.root / "panels.zip"
        parts.pack(self.source, archive)
        pins = dict(world_content_sha256=hashlib.sha256(raw).hexdigest(),
                    members={p.name: identity(p) for p in self.source.iterdir()})
        (library / "pins.json").write_bytes(json.dumps({name: pins}).encode())
        entry = dict(identity(archive), url=parts.release_url(name))
        (library / "bundles.json").write_bytes(json.dumps({name: entry}).encode())
        kit = parts.catalog(library)[name]
        tree = parts.fetch(kit, self.root / "installed", self.root / "cache", offline=True, archive=archive)
        return kit, tree

    def compile(self, source, name, pin):
        return subprocess.run([PROCESSOR, source, self.root / name, "--kit-manifest", pin, REGISTRY],
                              capture_output=True, text=True)

    def test_byte_replay_and_measured_budget(self):
        kit, tree = self.bundle()
        pin = kit.world_content_sha256
        outputs = []
        for name in ("one", "two"):
            result = self.compile(tree, name, pin)
            self.assertEqual(result.returncode, 0, result.stderr)
            outputs.append({p.name: p.read_bytes() for p in (self.root / name).iterdir()})
        self.assertEqual(outputs[0], outputs[1])
        source = json.loads((tree / "manifest.json").read_bytes())
        directory = self.root / "one"
        doc = parts.kit_lods.readback(directory, source, pin)
        rows = doc["parts"]["panel"]
        for row in rows[1:]:
            self.assertEqual([d["material"] for d in row["draws"]], [0, 1])
            vertices, faces = mesh(directory / row["mesh"])
            split = row["draws"][0]["index_end"] // 3
            self.assertTrue(all(vertices[i][0] <= 2 for tri in faces[:split] for i in tri))
            self.assertTrue(all(vertices[i][0] >= 2 for tri in faces[split:] for i in tri))
        for change, reason in (({"error_ppm": 0}, "budget"),
                               ({"max_deviation_m": -1}, "budget"),
                               ({"max_deviation_m": True}, "budget"),
                               ({"max_deviation_m": 1}, "budget"),
                               ({"generator_version": 2}, "version"),
                               ({"generated": False}, "provenance"),
                               ({"draws": []}, "material draws"),
                               ({"triangles": 1}, "readback")):
            bad = copy.deepcopy(doc)
            bad["parts"]["panel"][1].update(change)
            (directory / "kit.lods.json").write_bytes(json.dumps(bad).encode())
            with self.assertRaisesRegex(ValueError, reason):
                parts.kit_lods.readback(directory, source, pin)

    def test_pins_and_missing_authored_member(self):
        kit, tree = self.bundle(2)
        wrong = self.compile(tree, "wrong", "0" * 64)
        self.assertNotEqual(wrong.returncode, 0)
        self.assertIn("asset kit digest mismatch", wrong.stderr)
        (tree / "custom1.glb").unlink()
        missing = self.compile(tree, "missing", kit.world_content_sha256)
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("inventory mismatch", missing.stderr)
        self.assertFalse((self.root / "missing/kit.lods.json").exists())

    def test_switch_error_by_role_and_scale(self):
        _, tree = self.bundle()
        source = json.loads((tree / "manifest.json").read_bytes())
        part = source["parts"][0]
        focal = 1080 / (2 * math.tan(math.radians(30)))
        reference = None
        for role, tier, scale, cap in (("placed", "default", 1, 2), ("placed", "default", 2, 2),
                                       ("held", "default", 1, 1), ("placed", "hero", 1, 1)):
            part.update(detail_role=role, detail_tier=tier)
            panel(self.base, scale=scale)
            source["glbs"]["panel.glb"] = parts.file_digest(self.base)
            raw = json.dumps(source, sort_keys=True, separators=(",", ":")).encode()
            (self.source / "manifest.json").write_bytes(raw)
            pin = hashlib.sha256(raw).hexdigest()
            name = f"{role}-{tier}-{scale}"
            result = self.compile(self.source, name, pin)
            self.assertEqual(result.returncode, 0, result.stderr)
            directory = self.root / name
            rows = parts.kit_lods.readback(directory, source, pin)["parts"]["panel"]
            diameter = 2 * struct.unpack_from("<f", (directory / "panel.lmesh").read_bytes(), 24)[0]
            errors = [r["max_deviation_m"] for r in rows[1:]]
            self.assertGreater(errors[0], 0)
            self.assertEqual(errors, sorted(errors))
            self.assertGreater(errors[-1], errors[0])
            for level, error in enumerate(errors, 1):
                distance = diameter * focal / SWITCH_PIXELS[level]
                self.assertLessEqual(error * focal / distance, cap + 1e-12)
            if reference is None:
                reference = errors
            elif scale == 2:
                self.assertEqual(errors, [2 * e for e in reference])

            # Keep ppm consistent when breaking monotonicity or exceeding the
            # final switch cap so neither rejection can rely on a ppm mismatch.
            path = directory / "kit.lods.json"
            original = path.read_bytes()
            excess = diameter * (cap + .25) / SWITCH_PIXELS[4]
            for level, deviation in ((2, 0), (4, excess)):
                doc = json.loads(original)
                doc["parts"]["panel"][level].update(
                    max_deviation_m=deviation, error_ppm=math.ceil(deviation * 1_000_000 / diameter))
                path.write_bytes(json.dumps(doc).encode())
                with self.assertRaisesRegex(ValueError, "budget"):
                    parts.kit_lods.readback(directory, source, pin)

    def test_admission_and_vector(self):
        kit, tree = self.bundle()
        first = parts.admit(kit, tree, None, PROCESSOR)
        second = parts.admit(kit, tree, None, PROCESSOR)
        self.assertEqual(first, second)
        rows = first["parts"]["panel"]
        self.assertEqual([r["level"] for r in rows], [0, 1, 2, 3, 4])
        self.assertFalse(rows[0]["generated"])
        for level, row in enumerate(rows[1:], 1):
            self.assertTrue(row["generated"])
            self.assertEqual(row["generator_version"], 3)
            self.assertEqual(row["material_glb"], "panel.glb")
            self.assertGreater(row["error_ppm"], 0)
            self.assertLessEqual(row["error_ppm"], 2_000_000 // SWITCH_PIXELS[level])
            self.assertLessEqual(row["triangles"], rows[0]["triangles"] * CAPS[level] // 100)
        # A shallow patch should simplify past the old ratio target.
        self.assertLess(rows[1]["triangles"], 900)
        self.assertEqual({p.name for p in tree.iterdir()}, set(kit.members))

    def test_known_peak_deviation_and_byte_vector(self):
        # Each possible collapse of the interior peak leaves the same ordered
        # triangle. Its plane is exactly the peak height from the source vertex.
        peak = 1 / 1024
        peaked_triangle(self.base, peak)
        kit, tree = self.bundle()
        result = self.compile(tree, "peak", kit.world_content_sha256)
        self.assertEqual(result.returncode, 0, result.stderr)
        directory = self.root / "peak"
        source = json.loads((tree / "manifest.json").read_bytes())
        rows = parts.kit_lods.readback(directory, source, kit.world_content_sha256)["parts"]["panel"]
        expected = struct.pack("<4sII4f", b"LMSH", 3, 3, .5, .5, 0, math.sqrt(.5))
        for x, y in ((0, 0), (1, 0), (0, 1)):
            expected += struct.pack("<8f", x, y, 0, 0, 0, 1, x, y)
        expected += struct.pack("<3I", 0, 1, 2)
        for row in rows[1:]:
            self.assertEqual(row["max_deviation_m"], peak)
            self.assertEqual((directory / row["mesh"]).read_bytes(), expected)

    def test_declared_error_carries_across_the_authored_prefix(self):
        _, tree = self.bundle(2)
        source = json.loads((tree / "manifest.json").read_bytes())
        part = source["parts"][0]
        # At 100 pixels, 5 cm on this panel lies between one and two pixels.
        part["lods"][1]["max_deviation_m"] = .05
        for role in ("placed", "held"):
            part["detail_role"] = role
            raw = json.dumps(source, sort_keys=True, separators=(",", ":")).encode()
            (self.source / "manifest.json").write_bytes(raw)
            pin = hashlib.sha256(raw).hexdigest()
            result = self.compile(self.source, role, pin)
            if role == "held":
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("kit.lod.budget", result.stderr)
            else:
                self.assertEqual(result.returncode, 0, result.stderr)
                doc = parts.kit_lods.readback(self.root / role, source, pin)
                errors = [r["max_deviation_m"] for r in doc["parts"]["panel"][1:]]
                self.assertEqual(errors[0], .05)
                self.assertEqual(errors, sorted(errors))

    def test_compiled_rows_preserve_detail_and_recorded_deviation(self):
        self.bundle(2)
        manifest = self.source / "manifest.json"
        source = json.loads(manifest.read_bytes())
        part = source["parts"][0]
        part.update(detail_role="held", detail_tier="hero")
        part["lods"][1]["max_deviation_m"] = 0.005
        raw = json.dumps(source, sort_keys=True, separators=(",", ":")).encode()
        manifest.write_bytes(raw)
        pin = hashlib.sha256(raw).hexdigest()
        result = self.compile(self.source, "measured", pin)
        self.assertEqual(result.returncode, 0, result.stderr)
        doc = parts.kit_lods.readback(self.root / "measured", source, pin)
        rows = doc["parts"]["panel"]
        self.assertEqual(rows[0]["detail_role"], "held")
        self.assertEqual(rows[0]["detail_tier"], "hero")
        self.assertIsNone(rows[0].get("max_deviation_m"))
        self.assertEqual(rows[1]["max_deviation_m"], 0.005)
        for row in rows[2:]:
            self.assertTrue(row["generated"])
            self.assertGreaterEqual(row["max_deviation_m"], 0.005)

    def test_authored_wins(self):
        kit, tree = self.bundle(2)
        rows = parts.admit(kit, tree, None, PROCESSOR)["parts"]["panel"]
        self.assertEqual([r["generated"] for r in rows], [False, False, True, True, True])
        output = self.root / "expected.lmesh"
        subprocess.run([PROCESSOR, tree / "custom1.glb", output, "--kit"], check=True)
        self.assertEqual(rows[1]["sha256"], parts.file_digest(output))
        self.assertEqual(rows[1]["material_glb"], "custom1.glb")
        self.assertNotIn("generator_version", rows[1])
        self.assertEqual(rows[2]["material_glb"], "panel.glb")

    def test_four_authored_levels_still_generate_tail(self):
        kit, tree = self.bundle(4)
        rows = parts.admit(kit, tree, None, PROCESSOR)["parts"]["panel"]
        self.assertEqual([r["generated"] for r in rows], [False] * 4 + [True])
        self.assertEqual(rows[4]["material_glb"], "panel.glb")
        self.assertEqual(rows[4]["generator_version"], 3)

    def test_authored_tail_at_cap_wins_and_readback_refuses_rehashed_excess(self):
        kit, tree = self.bundle(5)
        pin = kit.world_content_sha256
        source = json.loads((tree / "manifest.json").read_bytes())
        parts.asset_kit.load_manifest(source, parts.asset_kit.read_glbs(source, tree),
                                      parts.asset_kit.material_ids(REGISTRY))
        result = self.compile(tree, "authored", pin)
        self.assertEqual(result.returncode, 0, result.stderr)
        directory = self.root / "authored"
        doc = parts.kit_lods.readback(directory, source, pin)
        rows = doc["parts"]["panel"]
        self.assertEqual([r["generated"] for r in rows], [False] * 5)
        row = rows[4]
        self.assertEqual(row["triangles"], 600)
        self.assertEqual(row["material_glb"], "custom4.glb")
        self.assertNotIn("generator_version", row)
        self.assertNotIn("error_ppm", row)
        expected = self.root / "expected.lmesh"
        subprocess.run([PROCESSOR, tree / "custom4.glb", expected, "--kit"], check=True)
        self.assertEqual(row["sha256"], parts.file_digest(expected))

        oversized = self.root / "oversized.glb"
        panel(oversized, 10, extra_triangle=True)
        path = directory / row["mesh"]
        subprocess.run([PROCESSOR, oversized, path, "--kit"], check=True)
        row.update(triangles=601, sha256=parts.file_digest(path))
        (directory / "kit.lods.json").write_bytes(json.dumps(doc).encode())
        with self.assertRaisesRegex(ValueError, "triangle budget exceeded panel LOD4 limit 600"):
            parts.kit_lods.readback(directory, source, pin)

    def test_authored_tail_counts_selected_mesh_instances(self):
        self.bundle(5)
        path = self.source / "custom4.glb"
        panel(path, 8)
        doc, binary = parts.parse_glb_bytes(path.read_bytes())
        doc["nodes"].append({"mesh": 0, "translation": [4, 0, 0]})
        doc["scenes"].append({"nodes": [0, 1]})
        for scene in (0, 1):
            doc["scene"] = scene
            write_glb(path, doc, binary)
            manifest = self.source / "manifest.json"
            source = json.loads(manifest.read_bytes())
            source["glbs"][path.name] = parts.file_digest(path)
            raw = json.dumps(source, sort_keys=True, separators=(",", ":")).encode()
            manifest.write_bytes(raw)
            result = self.compile(self.source, f"scene{scene}", hashlib.sha256(raw).hexdigest())
            if scene == 0:
                self.assertEqual(result.returncode, 0, result.stderr)
            else:
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("triangle budget exceeded panel LOD4 limit 600", result.stderr)
                self.assertFalse((self.root / "scene1").exists())

    def test_authored_601_refused_before_compilation(self):
        kit, tree = self.bundle(5, extra_triangle=True)
        source = json.loads((tree / "manifest.json").read_bytes())
        with self.assertRaisesRegex(ValueError, "triangle budget exceeded panel LOD4 limit 600"):
            parts.asset_kit.load_manifest(source, parts.asset_kit.read_glbs(source, tree),
                                          parts.asset_kit.material_ids(REGISTRY))
        result = self.compile(tree, "over", kit.world_content_sha256)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("triangle budget exceeded panel LOD4 limit 600", result.stderr)
        # CompileKit creates the output directory only after LoadAssetKit succeeds.
        self.assertFalse((self.root / "over").exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--processor", type=Path, required=True)
    parser.add_argument("--checker", type=Path)
    args, rest = parser.parse_known_args()
    PROCESSOR = args.processor
    CHECKER = args.checker
    unittest.main(argv=[sys.argv[0], *rest])
