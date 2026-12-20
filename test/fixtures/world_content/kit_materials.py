"""Stage a pinned library prop beside an independently shaded ordinary twin."""
from pathlib import Path
import shutil
import subprocess
import tempfile

import make_matlib_seed
import prepare_kit_browser as browser
from fixtures.make_fixtures import make_document
from luminumbra_author.contracts import canonical, digest, file_digest, parse_json
from luminumbra_author.prefab import encode_glb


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
    for strip in ("rail", "bead"):
        files[strip + ".glb"] = glb(extras={
            "luminumbra_material_class": "matte_dielectric",
            "luminumbra_matlib": dict(id="wood_trim", sha256=pin, strip=strip)})
    manifest = parse_json(Path(__file__).with_name("prop_kit.json").read_bytes())
    prop = manifest["parts"][0]
    del prop["prop"]["fracture"]
    manifest["parts"] = [
        dict(prop, id="trim", lods=[dict(level=0, glb="rail.glb"), dict(level=1, glb="bead.glb")]),
        dict(prop, id="twin", lods=[dict(level=0, glb="twin.glb")])]
    manifest["glbs"] = {name: digest(data) for name, data in files.items()}
    files["manifest.json"] = canonical(manifest)
    members = {name: dict(size=len(data), sha256=digest(data)) for name, data in files.items()}
    archive = digest(canonical(members))
    source = root / "installed" / "trim-kit" / archive
    source.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        (source / name).write_bytes(data)
    library = root / "library"
    library.mkdir(exist_ok=True)
    (library / "pins.json").write_bytes(canonical({"trim-kit": dict(members=members)}))
    (library / "bundles.json").write_bytes(canonical({"trim-kit": dict(sha256=archive)}))

    # Include a valid, visibly different ordinary generation for the same geometry.
    # A browser that ignores the library receipt will successfully place this one.
    with tempfile.TemporaryDirectory(dir=root) as work:
        plain = Path(work) / "plain.glb"
        plain.write_bytes(glb(pbrMetallicRoughness=dict(
            baseColorFactor=[.6, .6, .6, 1], roughnessFactor=1, metallicFactor=0)))
        fallback = browser.compile_lod(plain, file_digest(plain), processor,
                                       file_digest(processor), cache, False)
    generations = cache / ".luminumbra-author" / "generations"
    template = generations / fallback["generation"]
    shutil.copytree(seed, cache / "matlib" / pin, dirs_exist_ok=True)
    index = {}
    for name, sha in manifest["glbs"].items():
        if name == "twin.glb":
            index[sha] = browser.compile_lod(source / name, sha, processor,
                                             file_digest(processor), cache, False)
            continue
        generation = sha[:32]
        destination = generations / generation
        shutil.copytree(template, destination, dirs_exist_ok=True)
        receipt = parse_json((template / "manifest.json").read_bytes())
        receipt["job_id"] = generation
        receipt["input_hashes"]["source.glb"] = sha
        data = canonical(receipt)
        (destination / "manifest.json").write_bytes(data)
        with tempfile.TemporaryDirectory(dir=cache) as work:
            mesh = Path(work) / "part.lmesh"
            subprocess.run([processor, source / name, mesh, "--kit", "--matlib", seed, pin,
                            browser.parts.ROOT / "data/common/physical_materials.json"], check=True)
            bindings = file_digest(Path(work) / "part.lmesh.matlib.json")
            shutil.copytree(work, cache / "parts" / sha / bindings, dirs_exist_ok=True)
        index[sha] = dict(fallback, generation=generation, sha256=digest(data),
                          matlib=pin, bindings=bindings)
    (cache / "index.json").write_bytes(canonical(index))
