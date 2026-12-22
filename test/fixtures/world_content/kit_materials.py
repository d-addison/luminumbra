"""Stage a pinned library prop beside an independently shaded ordinary twin."""
from pathlib import Path
import shutil

import make_matlib_seed
import prepare_kit_browser as browser
from fixtures.make_fixtures import make_document
from luminumbra_author.contracts import canonical, digest, parse_json
from luminumbra_author.prefab import encode_glb


def install(root, manifest, glbs):
    files = dict(glbs)
    manifest = dict(manifest, glbs={name: digest(data) for name, data in files.items()})
    files["manifest.json"] = canonical(manifest)
    members = {name: dict(size=len(data), sha256=digest(data)) for name, data in files.items()}
    archive = digest(canonical(members))
    source = root / "installed" / "trim-kit-v1" / archive
    source.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        (source / name).write_bytes(data)
    library = root / "library"
    (library / "manifests").mkdir(parents=True, exist_ok=True)
    (library / "manifests/trim-kit-v1.json").write_bytes(files["manifest.json"])
    (library / "pins.json").write_bytes(canonical({"trim-kit-v1": dict(members=members)}))
    (library / "bundles.json").write_bytes(canonical({"trim-kit-v1": dict(sha256=archive)}))

    return manifest["glbs"]


def stage(root, processor):
    cache = root / "cache"
    cache.mkdir(parents=True, exist_ok=True)
    seed = root / "seed"
    pin = make_matlib_seed.generate(seed)
    doc, binary = make_document(skinned=False)
    doc["meshes"][0]["primitives"][0]["material"] = 0

    def glb(**properties):
        doc["materials"] = [dict(name="handle", **properties)]
        return encode_glb(doc, binary)

    # The seed's rail is solid sRGB (120, 96, 72) with roughness 192/255.
    linear = [((c / 255 + .055) / 1.055) ** 2.4 for c in (120, 96, 72)]
    files = {"twin.glb": glb(pbrMetallicRoughness=dict(
        baseColorFactor=[*linear, 1], roughnessFactor=192 / 255, metallicFactor=0))}
    files["plain.glb"] = glb(pbrMetallicRoughness=dict(
        baseColorFactor=[.6, .6, .6, 1], roughnessFactor=1, metallicFactor=0))
    for strip in ("rail", "bead"):
        files[strip + ".glb"] = glb(extras={
            "luminumbra_material_class": "matte_dielectric",
            "luminumbra_matlib": dict(id="wood_trim", sha256=pin, strip=strip)})
    manifest = parse_json(Path(__file__).with_name("prop_kit.json").read_bytes())
    prop = manifest["parts"][0]
    del prop["prop"]["fracture"]
    del manifest["fracture_sidecars"]
    manifest["parts"] = [
        dict(prop, id="trim", lods=[dict(level=0, glb="rail.glb"), dict(level=1, glb="bead.glb")]),
        dict(prop, id="plain", lods=[dict(level=0, glb="plain.glb")]),
        dict(prop, id="twin", lods=[dict(level=0, glb="twin.glb")])]
    hashes = install(root, manifest, files)
    library = root / "library"
    browser.prepare(library, root / "installed", cache, processor, (seed, pin))
    index = parse_json((cache / "index.json").read_bytes())

    # Include a valid, visibly different ordinary generation for the same geometry.
    # A browser that ignores the library receipt will successfully place this one.
    fallback = index[hashes["plain.glb"]]
    generations = cache / ".luminumbra-author" / "generations"
    template = generations / fallback["generation"]
    for sha, entry in index.items():
        if "matlib" not in entry:
            continue
        generation = sha[:32]
        destination = generations / generation
        shutil.copytree(template, destination, dirs_exist_ok=True)
        receipt = parse_json((template / "manifest.json").read_bytes())
        receipt["job_id"] = generation
        receipt["input_hashes"]["source.glb"] = sha
        entry["generation"] = generation
        # Keep the decoy admissible even to a reader checking finish hashes.
        receipt["input_hashes"]["finishes"] = digest(canonical(entry["finishes"]))
        data = canonical(receipt)
        (destination / "manifest.json").write_bytes(data)
        entry["sha256"] = digest(data)
    # Keep the compiled bead intact but pin an unknown source entry on the second LOD.
    # A reader trusting only the receipt would display the valid bead instead.
    missing = glb(extras={
        "luminumbra_material_class": "matte_dielectric",
        "luminumbra_matlib": dict(id="absent_trim", sha256=pin, strip="bead")})
    broken = install(root / "unknown", manifest, {**files, "bead.glb": missing})
    index[broken["bead.glb"]] = index[hashes["bead.glb"]]
    shutil.copytree(cache / "parts" / hashes["bead.glb"],
                    cache / "parts" / broken["bead.glb"], dirs_exist_ok=True)
    (cache / "index.json").write_bytes(canonical(index))

    # The second prop shares the compiled LOD but overrides its physical slot.
    wrong = dict(prop["prop"], material_slots={"handle": "steel"})
    other = dict(manifest["parts"][0], id="wrong_handle", prop=wrong)
    install(root / "physical", dict(manifest, parts=[*manifest["parts"], other]), files)
