"""Compile installed, pinned static kit LODs for the developer browser."""

import argparse
import copy
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
import asset_kit
import kit_finish
import kit_geometry
import matlib
from luminumbra_author.contracts import GENERATION, MAX_OUTPUT, Refusal, canonical, digest, file_digest, parse_json
from luminumbra_author.formats import FINISH_EXTENSIONS, has_kit_finishes, mesh_info, texture_info
from luminumbra_author import kit_finish_glass as glass
from luminumbra_author.prefab import PrefabPlan, encode_glb
from validate_glb import parse_glb, parse_glb_bytes, report_for_path


REGISTRY = parts.ROOT / "data/common/physical_materials.json"


def stage_library(cache, directory, pin):
    """Publish the exact reviewed pack once for all linked LODs."""
    matlib.load(directory, pin, REGISTRY)
    target = parts.acquire.checked_path(cache, f"matlib/{pin}")
    if not target.exists():
        with tempfile.TemporaryDirectory(dir=cache) as work:
            staged = Path(work) / "pack"
            shutil.copytree(directory, staged, symlinks=True)
            entries = matlib.load(staged, pin, REGISTRY)[1]
            target.parent.mkdir(exist_ok=True)
            staged.rename(target)
    else:
        entries = matlib.load(target, pin, REGISTRY)[1]
    return pin, entries


def compile_library_lod(source, expected, processor, cache, pin, materials, context):
    # The native importer bakes scene transforms and preserves primitive ranges.
    with tempfile.TemporaryDirectory(dir=cache) as work:
        output = Path(work) / "output"
        output.mkdir()
        mesh = output / "part.lmesh"
        subprocess.run([processor, source, mesh, "--kit", *context, "--matlib",
                        cache / "matlib" / pin, pin, REGISTRY], check=True)
        if file_digest(source) != expected:
            raise ValueError("kit input changed during compilation")
        sidecar = output / "part.lmesh.matlib.json"
        bindings = parse_json(sidecar.read_bytes())
        if bindings["sha256"] != pin or bindings["mesh_sha256"] != file_digest(mesh):
            raise ValueError("matlib.bindings: stale compiled part")
        identity = file_digest(sidecar)
        target = parts.acquire.checked_path(cache, f"parts/{expected}/{identity}")
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists():
            output.rename(target)
        elif (file_digest(target / sidecar.name) != identity or
              file_digest(target / mesh.name) != bindings["mesh_sha256"]):
            raise ValueError("matlib.bindings: corrupt cached part")
        finishes = {row["extras"][matlib.KEY]["id"]: row["extras"][kit_finish.CLASS_KEY]
                    for row in materials}
        return dict(matlib=pin, bindings=identity, finishes=finishes)


def fit_static_profile(document):
    """Drop what the static layout and the plain matte finish cannot hold; keep every other finish."""
    for mesh in document.get("meshes", []):
        for primitive in mesh["primitives"]:
            # No colour or tangent stream. The shader derives tangents.
            for name in ("COLOR_0", "TANGENT"):
                primitive["attributes"].pop(name, None)
    if has_kit_finishes(document):
        return
    # Exporters write specular and IOR even on plain matte slots, where they have no effect.
    dropped = set()
    for material in document.get("materials", []):
        if not glass.candidate(material):
            for name in FINISH_EXTENSIONS & material.get("extensions", {}).keys():
                del material["extensions"][name]
                dropped.add(name)
    kept = {name for material in document.get("materials", []) for name in material.get("extensions", {})}
    for key in ("extensionsUsed", "extensionsRequired"):
        if key in document:
            document[key] = [name for name in document[key] if name not in dropped - kept]


def plant_draws(document, plan):
    """Map prefab mesh tasks to global primitive numbers in the original member."""
    result = {}
    offset = 0
    for index, mesh in enumerate(document["meshes"]):
        for number, draw in enumerate(plan.meshes.get(f"asset_{index}", ())):
            textures = plan.materials[draw["material"]]["textures"]
            uv = next(iter(textures.values()))["coordinates"]["set"] if textures else 0
            result[draw["file"]] = ["--primitive", str(offset + number), "--prefab-uv", str(uv)]
        offset += len(mesh["primitives"])
    return result


def compile_lod(source, expected, processor, processor_digest, cache, morph, pack=None, world=False,
                *, grows=None, manifest=None):
    """Use the native kit check, then the static prefab profile for material draws.

    A world pack keeps glass, emission and finish layers, and drops the vertex streams that the
    static layout cannot hold. The developer browser shows the core PBR channels only.
    """
    context = ["--plant-manifest", manifest] if grows is not None else []
    decoder = processor if manifest is not None else None
    report, status = report_for_path(source, profile="morph" if morph else "kit", matlib=pack,
                                     processor=decoder, grows=grows)
    if status:
        raise ValueError(f"{source.name}: {report['findings']}")
    if manifest is not None and grows is None:
        # An ordinary LOD alongside plant stages can use compressed geometry.
        document, binary = parse_glb_bytes(source.read_bytes(), kit=True, processor=processor)
    else:
        document, binary = parse_glb(source)
    if matlib.references(document.get("materials")):
        return compile_library_lod(source, expected, processor, cache, pack[0],
                                   document["materials"], context)
    if grows:
        kit_geometry.ensure_prefab_scene(document)
    # Correlation IDs are local to one immutable GLB. The producer need not
    # export Blender authoring-service metadata. Keep separate material slots.
    finishes = {"default": kit_finish.TABLE["default"]}
    for collection, key in (("nodes", "object"), ("meshes", "asset"), ("materials", "material")):
        for index, row in enumerate(document.get(collection, [])):
            identity = f"{key}_{index}"
            extras = row.setdefault("extras", {})
            extras[f"luminumbra.{key}_id"] = identity
            if key == "material":
                default = "glass" if row.get("alphaMode") == "BLEND" else finishes["default"]
                finishes[identity] = extras.get(kit_finish.CLASS_KEY, default)
    with tempfile.TemporaryDirectory(dir=cache) as work:
        stage = Path(work)
        checked = stage / ("checked.lmorph" if morph else "checked.lmesh")
        subprocess.run([processor, source, checked, "--kit", *context], check=True)
        if file_digest(source) != expected:
            raise ValueError("kit input changed during compilation")
        used = {primitive.get("material") for mesh in document["meshes"]
                for primitive in mesh["primitives"]}
        finishes = {key: finishes[key] for key in
                    ("default" if i is None else f"material_{i}" for i in used)}
        if morph or report["profile"] != "static":
            return {"unsupported": "Requires a morph or skinned preview", "finishes": finishes}
        if "glass" in finishes.values() and not world:
            return {"unsupported": "Glass requires a transparent kit mesh draw", "finishes": finishes}
        if grows:
            # Plan only the prefab hierarchy, materials and tasks here. The native
            # compiler reads each local mesh from the original pinned plant below.
            for model in document["meshes"]:
                for primitive in model["primitives"]:
                    for channel in ("_GROWTH_ORDER", "COLOR_0", "TANGENT"):
                        primitive["attributes"].pop(channel, None)
        # The browser owns the core PBR channels. Finish classes survive separately,
        # including when an optional finish extension is used.
        if world:
            fit_static_profile(document)
        else:
            for material in document.get("materials", []):
                for name in kit_finish.extensions(document):
                    material.get("extensions", {}).pop(name, None)
        try:
            plan = PrefabPlan(encode_glb(document, binary), "kit_lod")
            if world and plan.kit_finishes:
                plan.bind_finishes(report["finishes"])
        except Refusal as error:
            return {"unsupported": str(error), "finishes": finishes}
        finishes = {key: finishes[key] for key in plan.materials}
        draws = plant_draws(document, plan) if grows else {}
        outputs = stage / "outputs"
        outputs.mkdir()
        entries = {}
        remaining = MAX_OUTPUT
        for name, task in plan.tasks.items():
            mesh = task["kind"] == "mesh"
            if mesh and grows:
                subprocess.run([processor, source, outputs / name, "--kit", *context, *draws[name]],
                               check=True)
            else:
                path = stage / ("part.glb" if mesh else "map.image")
                payload = encode_glb(task["payload"], plan.binary) if mesh else task["payload"]
                path.write_bytes(payload)
                subprocess.run([processor, path, outputs / name, *task["arguments"]], check=True)
            remaining -= (outputs / name).stat().st_size
            if remaining < 0:
                raise ValueError("Compiled kit LOD exceeds the static prefab budget")
            data = (outputs / name).read_bytes()
            info = mesh_info(data) if mesh else texture_info(data)
            if mesh and grows and info["format"] != "LMS6":
                raise ValueError("Compiled plant draw lost its growth order")
            info.pop("joint_ids", None)
            entries[name] = dict(info, sha256=digest(data))
        descriptor = canonical(plan.description)
        (outputs / "prefab.json").write_bytes(descriptor)
        entries["prefab.json"] = dict(format="PREFAB", schema=plan.description["schema"],
                                      nodes=len(plan.description["nodes"]), meshes=len(plan.meshes),
                                      materials=len(plan.materials), bytes=len(descriptor),
                                      sha256=digest(descriptor))
        inputs = {"source.glb": expected, "finishes": digest(canonical(finishes))}
        identity = digest(canonical([inputs, processor_digest, entries]))
        generation = identity[:32]
        manifest = canonical(dict(schema=GENERATION, mode="NATIVE",
                                  job_id=generation, asset_id="kit_lod", revision=1,
                                  build_identity=identity, input_hashes=inputs,
                                  outputs=entries))
        (outputs / "manifest.json").write_bytes(manifest)
        destination = cache / ".luminumbra-author" / "generations" / generation
        destination.parent.mkdir(parents=True, exist_ok=True)
        if not destination.exists():
            outputs.rename(destination)
        return {"generation": generation, "sha256": digest(manifest),
                "finishes": finishes}


def fragment_glbs(source):
    """The id and one GLB per fragment of a fracture GLB, in its own frame, without the rest pose."""
    document, binary = parse_glb(source)
    nodes = document["nodes"]
    root = nodes[document["scenes"][0]["nodes"][0]]
    for child in root["children"]:
        node = nodes[child]
        piece = copy.deepcopy(document)
        kept = {key: value for key, value in node.items() if key not in ("translation", "rotation")}
        piece["nodes"] = [dict(root, children=[1]), dict(kept, mesh=0)]
        piece["scenes"] = [dict(document["scenes"][0], nodes=[0])]
        piece["meshes"] = [document["meshes"][node["mesh"]]]
        yield node["name"].removeprefix("frag_"), encode_glb(piece, binary)


def compile_fragments(source, expected, processor, processor_digest, cache, pack=None, world=False):
    """Compile the pieces of a broken prop, each as one LOD of its own."""
    if file_digest(source) != expected:
        raise ValueError("kit input changed during compilation")
    compiled = {}
    with tempfile.TemporaryDirectory(dir=cache) as work:
        for name, data in fragment_glbs(source):
            path = Path(work) / (name + ".glb")
            path.write_bytes(data)
            identity = digest(data)
            receipt = compile_lod(path, identity, processor, processor_digest, cache, False, pack, world)
            compiled[name] = dict(receipt, source=identity)
    return compiled


def prepare(library, installed, cache, processor, material_library=None, *, world=False):
    pins = parse_json((library / "pins.json").read_bytes())
    bundles = parse_json((library / "bundles.json").read_bytes())
    cache.mkdir(parents=True, exist_ok=True)
    pack = stage_library(cache, *material_library) if material_library else None
    compiled = {}
    processor_digest = file_digest(processor)
    for key, pin in pins.items():
        source = parts.acquire.checked_path(installed, key + "/" + bundles[key]["sha256"])
        if not source.exists():
            continue
        parts.acquire.verify_install(source, pin["members"])
        manifest = parse_json((source / parts.MANIFEST).read_bytes())
        asset_kit.load_manifest(manifest, asset_kit.read_glbs(manifest, source),
                                asset_kit.material_ids(REGISTRY), pack, processor=processor)
        plants = asset_kit.plant_members(manifest["parts"])
        plant_manifest = source / parts.MANIFEST if plants else None
        for part in manifest["parts"]:
            for lod in part["lods"]:
                name = lod["glb"]
                expected = manifest["glbs"][name]
                if expected not in compiled:
                    morph = part.get("prop", {}).get("morph", False)
                    compiled[expected] = compile_lod(
                        source / name, expected, processor, processor_digest, cache, morph,
                        pack, world, grows=plants.get(name), manifest=plant_manifest)
            name = part.get("prop", {}).get("fracture")
            if name:
                expected = manifest["glbs"][name]
                # Its own key: the same bytes may also be compiled whole, as a LOD.
                compiled[expected + "/fragments"] = compile_fragments(
                    source / name, expected, processor, processor_digest, cache, pack, world)
    if not compiled:
        raise ValueError("No installed kits. Fetch a pinned bundle first.")
    # Publish the index only after every generation is complete.
    with tempfile.TemporaryDirectory(dir=cache) as work:
        index = Path(work) / "index.json"
        index.write_bytes(canonical(compiled))
        index.replace(cache / "index.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--processor", type=Path, required=True)
    parser.add_argument("--installed", type=Path, default=parts.ROOT / "build/parts-library")
    parser.add_argument("--cache", type=Path, default=parts.ROOT / "build/kit-browser")
    parser.add_argument("--matlib", nargs=2, metavar=("DIR", "SHA256"))
    parser.add_argument("--library", type=Path, default=parts.LIBRARY)
    parser.add_argument("--world", action="store_true",
                        help="compile for an installed kit pack: keep glass, emission and finish layers")
    args = parser.parse_args()
    prepare(args.library, args.installed, args.cache, args.processor, args.matlib, world=args.world)
