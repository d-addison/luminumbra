"""Stage a small installed kit pack: ground cover, one silent tree, rocks with every finish,
the shells of ruins and cairns, and a loose prop that breaks.

All geometry and colour comes from this file. The result is a whole game root:
config/game-asset-packs.json pins game-assets/kits/fixture/1.0.0 file by file.
"""
from pathlib import Path
import math
import shutil
import struct
import subprocess
import sys
import zlib

ROOT = Path(__file__).resolve().parents[3]
sys.path[:0] = [str(ROOT / "tools/assets"), str(ROOT / "tools/blender"),
                str(Path(__file__).resolve().parent),
                str(Path(__file__).resolve().parents[1] / "fracture")]
import prepare_kit_browser as browser
import make_canopy
import make_fracture_fixture
import make_matlib_seed
from fixtures.make_fixtures import GlbBuilder, make_document
from luminumbra_author.contracts import canonical, digest, parse_json
from luminumbra_author.prefab import encode_glb
from test_part_admission import texture

INSTALL = "game-assets/kits/fixture/1.0.0"
# Slices and rings. Triangles are 2 * slices * (rings - 1).
PLANT = ((96, 63), (72, 51), (50, 31), (20, 16))  # 11904, 7200, 3000, 600.
SMALL = ((24, 16), (12, 9))                       # 720, 192.
STUCK = ((32, 21),)                               # 1280: never under the 800 average.
ROCK = ((48, 32), (24, 16), (12, 9))              # 2976, 720, 192.


def blob(radius, height, slices, rings, phase, wind=False):
    """A closed lumpy solid that rests on y = 0. A stand-in, not art."""
    positions, normals, uvs, indices, motion = [], [], [], [], []
    for j in range(rings + 1):
        latitude = math.pi * j / rings
        for i in range(slices + 1):
            angle = math.tau * (i % slices) / slices
            lump = 1 + .12 * math.sin(3 * angle + phase) * math.sin(latitude) ** 2
            around = radius * lump * math.sin(latitude) if 0 < j < rings else 0
            up = height * (1 - math.cos(latitude)) / 2
            positions += [around * math.sin(angle), up, around * math.cos(angle)]
            normal = [math.sin(latitude) * math.sin(angle), -math.cos(latitude),
                      math.sin(latitude) * math.cos(angle)]
            length = math.sqrt(sum(value * value for value in normal))
            normals += [value / length for value in normal]
            uvs += [i / slices, j / rings]
            motion += [round(255 * j / rings), 128, 0, 255]
            if i < slices and j < rings:
                a, b = j * (slices + 1) + i, (j + 1) * (slices + 1) + i
                if j > 0:
                    indices += [a, a + 1, b]
                if j < rings - 1:
                    indices += [b, a + 1, b + 1]
    return positions, normals, uvs, indices, motion if wind else None


def crate(low, high, splits):
    """A box whose faces are split into a grid."""
    positions, normals, uvs, indices = [], [], [], []
    for axis in range(3):
        u, v = (axis + 1) % 3, (axis + 2) % 3
        for side in (0, 1):
            first = len(positions) // 3
            for j in range(splits + 1):
                for i in range(splits + 1):
                    point, normal = [0, 0, 0], [0, 0, 0]
                    point[axis] = (low, high)[side][axis]
                    point[u] = low[u] + (high[u] - low[u]) * i / splits
                    point[v] = low[v] + (high[v] - low[v]) * j / splits
                    normal[axis] = 2 * side - 1
                    positions += point
                    normals += normal
                    uvs += [i / splits, j / splits]
            for j in range(splits):
                for i in range(splits):
                    a = first + j * (splits + 1) + i
                    b, c, d = a + 1, a + splits + 1, a + splits + 2
                    indices += [a, b, d, a, d, c] if side else [a, d, b, a, c, d]
    return positions, normals, uvs, indices, None


def glb(solids, materials, emissive=None):
    """One primitive per solid; solid i uses material i."""
    builder = GlbBuilder()
    primitives = []
    for slot, (positions, normals, uvs, indices, motion) in enumerate(solids):
        count = len(positions) // 3
        attributes = {
            "POSITION": builder.accessor("f", positions, "VEC3", 5126, count=count),
            "NORMAL": builder.accessor("f", normals, "VEC3", 5126, count=count),
            "TEXCOORD_0": builder.accessor("f", uvs, "VEC2", 5126, count=count)}
        if motion:
            attributes["_WIND"] = builder.accessor("B", motion, "VEC4", 5121, count=count,
                                                   normalized=True)
        primitives.append(dict(attributes=attributes, material=slot, indices=builder.accessor(
            "H", indices, "SCALAR", 5123, count=len(indices))))
    document, _ = make_document(skinned=False)
    document.update(bufferViews=builder.views, accessors=builder.accessors, materials=materials)
    document["meshes"][0]["primitives"] = primitives
    used = sorted({name for item in materials for name in item.get("extensions", {})})
    if used:
        document["extensionsUsed"] = used
    binary = bytes(builder.binary)
    if emissive:
        document, binary = texture((document, binary), "baseColorTexture", emissive, width=4)
        core = document["materials"][0]["pbrMetallicRoughness"]
        document["materials"][0]["emissiveTexture"] = core.pop("baseColorTexture")
        document["materials"][0]["emissiveFactor"] = [1, 1, 1]
    document["buffers"] = [{"byteLength": len(binary)}]
    return encode_glb(document, binary)


def matte(name, color, **extra):
    return dict(name=name, extras={"luminumbra_material_class": "matte_dielectric"},
                pbrMetallicRoughness=dict(baseColorFactor=[*color, 1], roughnessFactor=.9,
                                          metallicFactor=0), **extra)


def install(pack, key, manifest, glbs, sidecars=None):
    """The same layout as tools/assets/parts_library.py fetch, for a local archive."""
    manifest = dict(manifest, glbs={name: digest(data) for name, data in glbs.items()})
    files = dict(glbs)
    if sidecars:
        manifest["fracture_sidecars"] = {name: digest(data) for name, data in sidecars.items()}
        files.update(sidecars)
    files["manifest.json"] = canonical(manifest)
    members = {name: dict(size=len(data), sha256=digest(data)) for name, data in files.items()}
    archive = digest(canonical(members))
    source = pack / "installed" / key / archive
    source.mkdir(parents=True)
    for name, data in files.items():
        (source / name).write_bytes(data)
    (pack / "library/manifests").mkdir(parents=True, exist_ok=True)
    (pack / f"library/manifests/{key}.json").write_bytes(files["manifest.json"])
    return dict(members=members), dict(sha256=archive)


def cover():
    glbs, parts = {}, []

    def plant(name, radius, height, color, phase, wind, chain=PLANT):
        lods = []
        tips = [(0, 0, 0)] * 12 + [(255, 255, 255)] * 4 if name == "fern_d" else None
        for level, (slices, rings) in enumerate(chain):
            file = f"{name}_{level}.glb"
            glbs[file] = glb([blob(radius, height, slices, rings, phase, wind)],
                             [matte("leaf", color)], tips)
            lods.append(dict(level=level, glb=file, max_deviation_m=.004 * (level + 1)))
        parts.append(dict(id=name, kind="scatter", sound_id="sound_" + name, lods=lods))

    plant("fern", .22, .5, (.10, .28, .08), 0, True)
    plant("fern_b", .26, .45, (.13, .30, .08), 1, True)
    plant("fern_c", .18, .6, (.09, .24, .07), 2, False)
    plant("fern_d", .24, .4, (.12, .26, .10), 3, False)
    for phase, suffix in enumerate(("", "_b", "_c")):
        plant("tuft" + suffix, .12, .3, (.22, .34, .10), 4 + phase, False, SMALL)
        plant("cactus" + suffix, .15, .7, (.16, .32, .18), 7 + phase, False, STUCK)
    variants = {name: [name, name + "_b", name + "_c"] for name in ("tuft", "cactus")}
    variants["fern"] = ["fern", "fern_b", "fern_c", "fern_d"]
    manifest = dict(schema="luminumbra.asset_kit.v2", kit_id="atlas", material_version=1,
                    acoustic_version=1, parts=parts,
                    species_variants=variants)
    return manifest, glbs


def rocks(matlib_pin):
    subsurface = dict(
        name="wax", extras={"luminumbra_material_class": "subsurface"},
        pbrMetallicRoughness=dict(baseColorFactor=[.75, .6, .4, 1], roughnessFactor=.5,
                                  metallicFactor=0),
        extensions={"KHR_materials_diffuse_transmission": {"diffuseTransmissionFactor": .6}})
    pane = dict(
        name="glass_pane", alphaMode="BLEND", extras={"luminumbra_material_class": "glass"},
        pbrMetallicRoughness=dict(baseColorFactor=[.5, .8, 1, .35], roughnessFactor=.25,
                                  metallicFactor=0))
    crystal = dict(
        name="LuminCrystal",
        pbrMetallicRoughness=dict(baseColorFactor=[.05, .06, .08, 1], roughnessFactor=.8,
                                  metallicFactor=0))
    lamp = matte("lamp", (.5, .4, .3), emissiveFactor=[1, .6, .2])
    lamp["extensions"] = {"KHR_materials_emissive_strength": {"emissiveStrength": 4}}
    timber = dict(name="timber", extras={
        "luminumbra_material_class": "matte_dielectric",
        "luminumbra_matlib": dict(id="wood_raw", sha256=matlib_pin)})
    looks = {
        "boulder": ("stone", [matte("stone", (.35, .33, .30))], None),
        "wax_rock": ("wax", [subsurface], None),
        "glass_rock": ("glass", [pane], None),
        "ember_rock": ("stone", [lamp], None),
        "geode": ("glass", [crystal], [(255, 255, 255)] * 16),
        "log": ("wood_dry", [timber], None),
    }
    template = parse_json(Path(__file__).with_name("prop_kit.json").read_bytes())["parts"][0]["prop"]
    glbs, parts = {}, []
    for phase, (name, (physical, materials, glow)) in enumerate(looks.items()):
        lods = []
        for level, (slices, rings) in enumerate(ROCK if name == "boulder" else ROCK[:2]):
            file = f"{name}_{level}.glb"
            glbs[file] = glb([blob(.8, 1, slices, rings, phase)], materials, glow)
            lods.append(dict(level=level, glb=file, max_deviation_m=.01 * (level + 1)))
        prop = {key: template[key] for key in ("bench_frame", "item_origin", "footprint",
                                               "contact_centroid", "support_normal")}
        prop.update(mass_g=900, material_id=physical,
                    sockets=[dict(name="root", origin=[0, 0, 0],
                                  axes=[[1, 0, 0], [0, 1, 0], [0, 0, 1]])],
                    proxies=[dict(shape="box", center=[0, .5, 0], half_extents=[.4, .5, .4])])
        parts.append(dict(id=name, kind="prop", lods=lods, prop=prop))
    glow = dict(schema="luminumbra.emission.v1", material_version=1, kit_id="fixture_rocks",
                part="geode", material="LuminCrystal", linear_rgb=[.1, .3, .5], intensity=3,
                radius_m=5, aether_response=0, pulse_amplitude=0, pulse_hz=0)
    manifest = dict(schema="luminumbra.asset_kit.v2", kit_id="fixture_rocks", material_version=1,
                    acoustic_version=1, parts=parts)
    return manifest, glbs, glow


# Type, piece and part. Each part covers the stone that data/common/structures stamps.
STRUCTURES = (("cairn", "cairn", "cairn_shell"), ("ruin", "ruin_base", "ruin_floor"),
              ("ruin", "ruin_pillar", "ruin_column"), ("ruin", "ruin_wall", "ruin_course"))


def structures():
    template = parse_json(Path(__file__).with_name("prop_kit.json").read_bytes())["parts"][0]["prop"]
    glbs, parts, pieces = {}, [], {}
    for kind, piece, name in STRUCTURES:
        templates = map(parse_json, (path.read_bytes() for path in sorted(
            (ROOT / "data/common/structures" / kind).glob("*.json"))))
        boxes = next(value["boxes"] for value in templates if value.get("name") == piece)
        # A voxel fills half a metre around its lattice point.
        spans = [([value - .55 for value in box["min"]],
                  [value + size - .45 for value, size in zip(box["min"], box["size"])])
                 for box in boxes]
        lods = []
        for level, splits in enumerate((6, 1)):
            file = f"{name}_{level}.glb"
            glbs[file] = glb([crate(low, high, splits) for low, high in spans],
                             [matte(f"stone_{i}", (.38, .36, .32)) for i in range(len(spans))])
            lods.append(dict(level=level, glb=file, max_deviation_m=.001 * (level + 1)))
        prop = {key: template[key] for key in ("bench_frame", "item_origin", "footprint",
                                               "contact_centroid", "support_normal")}
        prop.update(mass_g=900, material_id="stone", sockets=[], proxies=[
            dict(shape="box", center=[(a + b) / 2 for a, b in zip(low, high)],
                 half_extents=[(b - a) / 2 for a, b in zip(low, high)]) for low, high in spans])
        parts.append(dict(id=name, kind="prop", lods=lods, prop=prop))
        pieces.setdefault(kind, {})[piece] = name
    manifest = dict(schema="luminumbra.asset_kit.v2", kit_id="fixture_structures",
                    material_version=1, acoustic_version=1, parts=parts)
    return manifest, glbs, pieces


def props():
    """A slab that breaks into the four break-stage blocks of the synthetic wall."""
    template = parse_json(Path(__file__).with_name("prop_kit.json").read_bytes())["parts"][0]["prop"]
    low, high = (-.9, 0, -.1), (.9, 1, .1)
    glbs, lods = {}, []
    for level, splits in enumerate((6, 1)):
        file = f"slab_{level}.glb"
        glbs[file] = glb([crate(low, high, splits)], [matte("stone", (.40, .36, .30))])
        lods.append(dict(level=level, glb=file, max_deviation_m=.001 * (level + 1)))
    document, binary, sidecar = make_fracture_fixture.build()
    document["materials"] = [matte("stone", (.40, .36, .30))]
    for primitive in document["meshes"][0]["primitives"]:
        primitive["material"] = 0
    glbs["slab_pieces.glb"] = encode_glb(document, binary)
    sidecar["glb_sha256"] = digest(glbs["slab_pieces.glb"])
    prop = {key: template[key] for key in ("bench_frame", "item_origin", "footprint",
                                           "contact_centroid", "support_normal")}
    prop.update(mass_g=20000, material_id="stone", sockets=[], fracture="slab_pieces.glb",
                proxies=[dict(shape="box", center=[0, .5, 0], half_extents=[.9, .5, .1])])
    manifest = dict(schema="luminumbra.asset_kit.v2", kit_id="fixture_props", material_version=1,
                    acoustic_version=1, parts=[dict(id="slab", kind="prop", lods=lods, prop=prop)])
    return manifest, glbs, {"slab_pieces.fracture.json": canonical(sidecar)}


# Kit trees wear the engine's leaf cutout, and startup compares the silhouette with
# views.alpha. The solid crown stays on the main stem of the generated leaf spray, which has no
# holes. generated_trees_test checks this patch.
LEAF = (.495, .04, .505, .06)
LMSH_HEADER = 28


def tree(directory, build, processor):
    build.mkdir()
    directory.mkdir(parents=True)
    for name, boxes in make_canopy.BOXES.items():
        for level, splits in enumerate((4, 2, 1)):
            source = build / f"{name}_{level}.glb"
            make_canopy.export(source, boxes, splits,
                               LEAF if name == "crown" else (0, 0, 1, 1))
            subprocess.run([processor, source, directory / f"{name}_{level}.lmesh"],
                           check=True, stdout=subprocess.DEVNULL)
    (directory / "views.alpha").write_bytes(make_canopy.reference())
    canopy = parse_json(Path(__file__).with_name("canopy.json").read_bytes())
    # The first trees ship without a sound.
    del canopy["sound_part"], canopy["sound_id"]
    for level in canopy["levels"][:3]:
        meshes = [directory / f"{canopy['roles'][role]}_{level['level']}.lmesh"
                  for role in ("trunk", "branches", "leaves")]
        level["mesh_sha256"] = digest(b"".join(m.read_bytes()[LMSH_HEADER:] for m in meshes))
    (directory / "canopy.json").write_bytes(canonical(canopy))
    return digest((directory / "canopy.json").read_bytes())


def surface(directory, build, processor):
    """One small page of plain colours per mesh."""
    directory.mkdir()
    pages = []
    for index, material in enumerate(("bark_0", "branches_0", "leaves_0")):
        page = {"material": material}
        for name, kind, pixel in (("base_color", "color", (90 + 40 * index, 120, 60, 255)),
                                  ("normal", "normal", (128, 128, 255, 255)),
                                  ("orm", "orm", (255, 180, 0, 255))):
            image = build / f"{material}_{name}.png"
            image.write_bytes(png(16, pixel))
            path = directory / f"{material}_{name}.ktx2"
            subprocess.run([processor, "--encode-ktx2", kind, image, path],
                           check=True, stdout=subprocess.DEVNULL)
            page[name] = {"path": path.name, "sha256": digest(path.read_bytes())}
        pages.append(page)
    (directory / "surface.json").write_bytes(
        canonical({"schema": "canopy_kit_surface.v1", "pages": pages}))
    return digest((directory / "surface.json").read_bytes())


def png(side, pixel):
    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data
                + struct.pack(">I", zlib.crc32(kind + data)))

    rows = (b"\0" + bytes(pixel) * side) * side
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def stage(root, processor):
    shutil.rmtree(root, ignore_errors=True)
    build, pack = root / "build", root / INSTALL
    build.mkdir(parents=True)
    pack.mkdir(parents=True)
    seed = build / "matlib"
    matlib_pin = make_matlib_seed.generate(seed)
    rock_manifest, rock_glbs, glow = rocks(matlib_pin)
    structure_manifest, structure_glbs, pieces = structures()
    pins, bundles = {}, {}
    for key, (manifest, glbs) in {"plants-v1": cover(),
                                  "rocks-v1": (rock_manifest, rock_glbs),
                                  "structures-v1": (structure_manifest, structure_glbs)}.items():
        pins[key], bundles[key] = install(pack, key, manifest, glbs)
    pins["props-v1"], bundles["props-v1"] = install(pack, "props-v1", *props())
    (pack / "library/pins.json").write_bytes(canonical(pins))
    (pack / "library/bundles.json").write_bytes(canonical(bundles))
    browser.prepare(pack / "library", pack / "installed", pack / "cache", processor,
                    (seed, matlib_pin), world=True)
    pinned = tree(pack / "trees/oak", build / "canopy", processor)
    surfaced = surface(pack / "trees/surface", build, processor)
    tips = dict(schema="luminumbra.emission.v1", material_version=1, kit_id="atlas",
                part="fern_d", material="Bioluminescent", linear_rgb=[.2, .85, .8], intensity=.9,
                radius_m=4, aether_response=0, pulse_amplitude=0, pulse_hz=0)
    (pack / "kit.json").write_bytes(canonical({
        "schema": "luminumbra.world_kit.v1",
        "cover": {"bundle": "plants-v1", "glow": [tips]},
        "canopy": {"bundle": "plants-v1", "anchor": "fixture_oak",
                   "trees": [{"directory": "trees/oak", "sha256": pinned}],
                   "surface": {"directory": "trees/surface", "sha256": surfaced}},
        "rocks": {"bundle": "rocks-v1", "parts": [part["id"] for part in rock_manifest["parts"]],
                  "glow": [glow]},
        "structures": {"bundle": "structures-v1", "pieces": pieces}}))
    files = [dict(path=path.relative_to(pack).as_posix(), size=path.stat().st_size,
                  sha256=digest(path.read_bytes()))
             for path in sorted(pack.rglob("*")) if path.is_file()]
    if len(files) > 1024:
        raise ValueError(f"{len(files)} files do not fit in one asset pack")
    (root / "config").mkdir()
    (root / "config/game-asset-packs.json").write_bytes(canonical({
        "schema": "luminumbra.game.asset-packs.v1",
        "packs": {"kit-fixture": {
            "version": "1.0.0", "install_dir": INSTALL, "required": True,
            # Never fetched: the fixture is staged in place.
            "archive": {"url": "https://example.invalid/kit-fixture.tar.gz", "size": 1,
                        "sha256": "0" * 64, "uncompressed_size": sum(f["size"] for f in files)},
            "files": files}}}))
    shutil.rmtree(build)
    return pack


if __name__ == "__main__":
    stage(Path(sys.argv[1]), Path(sys.argv[2]).resolve())
