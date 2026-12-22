"""Stage the reviewed Atlas fixture and an independent two-LOD prop with an explicit finish."""

from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools/assets"))
import prepare_kit_browser as browser
sys.path.insert(0, str(Path(__file__).resolve().parent))
import kit_materials
from luminumbra_author.contracts import canonical, digest, parse_json
from luminumbra_author.prefab import encode_glb
from test_part_admission import part, surface, texture


def stage_residency(root, lods):
    """Distinct manifest pins reuse the compiled LODs and a textured fracture member."""
    manifest = parse_json(Path(__file__).with_name("prop_kit.json").read_bytes())
    doc, binary = texture(part(surface()), "baseColorTexture", [(120, 120, 120)] * 4, repeats=2)
    doc["buffers"][0]["byteLength"] = len(binary)
    files = {"near.glb": lods["near.glb"], "far.glb": lods["far.glb"],
             "readback.glb": encode_glb(doc, binary)}
    manifest["glbs"] = {name: digest(data) for name, data in files.items()}
    pins, bundles = {}, {}
    for index in range(17):
        key = f"culture-{index:02d}-v1"
        manifest["kit_id"] = f"culture_{index:02d}"
        files["manifest.json"] = canonical(manifest)
        members = {name: dict(size=len(data), sha256=digest(data)) for name, data in files.items()}
        archive = digest(canonical(members))
        directory = root / "installed" / key / archive
        directory.mkdir(parents=True, exist_ok=True)
        for name, data in files.items():
            (directory / name).write_bytes(data)
        pins[key] = dict(members=members)
        bundles[key] = dict(sha256=archive)
    (root / "pins.json").write_bytes(canonical(pins))
    (root / "bundles.json").write_bytes(canonical(bundles))


def stage(root, processor):
    parts = browser.parts
    installed = root / "installed"
    # An explicit local archive keeps the test independent of developer caches.
    root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=root) as work:
        atlas = parts.fetch(parts.catalog()[parts.FIXTURE], installed, root / "zip", offline=True,
                            archive=parts.fixture_archive(Path(work)))
    document, binary = browser.parse_glb(atlas / "near.glb")
    document["materials"] = [{
        "extras": {"luminumbra_material_class": "painted_worn_metal"},
        "pbrMetallicRoughness": {"metallicFactor": 1, "roughnessFactor": 0.6,
                                 "baseColorFactor": [0.45, 0.45, 0.45, 1]},
    }]
    document["meshes"][0]["primitives"][0]["material"] = 0
    files = {"near.glb": encode_glb(document, binary), "far.glb": (atlas / "far.glb").read_bytes()}
    document["materials"] = [{
        "name": "glass", "alphaMode": "BLEND",
        "pbrMetallicRoughness": {"baseColorFactor": [0.7, 0.9, 1, 0.3]},
    }]
    files["glass.glb"] = encode_glb(document, binary)
    manifest = parse_json(Path(__file__).with_name("prop_kit.json").read_bytes())
    del manifest["parts"][0]["prop"]["fracture"]
    del manifest["fracture_sidecars"]
    manifest["parts"].append(dict(manifest["parts"][0], id="glass_cup",
                                  lods=[{"level": 0, "glb": "glass.glb"}]))
    manifest["parts"][0]["prop"] = dict(manifest["parts"][0]["prop"],
                                        variation={"tint": 0.125, "dirt": 0.5, "edge_wear": 0.25})
    manifest["glbs"] = {name: digest(data) for name, data in files.items()}
    files["manifest.json"] = canonical(manifest)
    members = {name: dict(size=len(data), sha256=digest(data)) for name, data in files.items()}
    key = "salvage-v1"
    archive = digest(canonical(members))
    directory = installed / key / archive
    directory.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        (directory / name).write_bytes(data)
    library = root / "library"
    (library / "manifests").mkdir(parents=True, exist_ok=True)
    for name, record in (("bundles.json", dict(sha256=archive)), ("pins.json", dict(members=members))):
        reviewed = parse_json((parts.LIBRARY / name).read_bytes())
        (library / name).write_bytes(canonical({parts.FIXTURE: reviewed[parts.FIXTURE], key: record}))
    # Reviewed manifest bytes let item admission resolve parts without the installed bundles.
    reviewed = parts.LIBRARY / "manifests" / f"{parts.FIXTURE}.json"
    (library / "manifests" / reviewed.name).write_bytes(reviewed.read_bytes())
    (library / "manifests" / f"{key}.json").write_bytes(files["manifest.json"])
    browser.prepare(library, installed, root / "cache", processor)
    stage_residency(root / "residency", files)
    kit_materials.stage(root / "materials", processor)


if __name__ == "__main__":
    stage(Path(sys.argv[1]), Path(sys.argv[2]))
