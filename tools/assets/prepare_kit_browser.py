"""Compile installed, pinned static kit LODs for the developer browser."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
import asset_kit
import kit_finish
from luminumbra_author.contracts import GENERATION, MAX_OUTPUT, Refusal, canonical, digest, file_digest, parse_json
from luminumbra_author.formats import mesh_info, texture_info
from luminumbra_author.prefab import PrefabPlan, encode_glb
from validate_glb import parse_glb, report_for_path


def compile_lod(source, expected, processor, processor_digest, cache, morph):
    """Use the native kit check, then the static prefab profile for material draws."""
    report, status = report_for_path(source, profile="morph" if morph else "kit")
    if status:
        raise ValueError(f"{source.name}: {report['findings']}")
    document, binary = parse_glb(source)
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
        subprocess.run([processor, source, checked, "--kit"], check=True)
        if file_digest(source) != expected:
            raise ValueError("kit input changed during compilation")
        used = {primitive.get("material") for mesh in document["meshes"]
                for primitive in mesh["primitives"]}
        finishes = {key: finishes[key] for key in
                    ("default" if i is None else f"material_{i}" for i in used)}
        if morph or report["profile"] != "static":
            return {"unsupported": "Requires a morph or skinned preview", "finishes": finishes}
        if "glass" in finishes.values():
            return {"unsupported": "Glass requires a transparent kit mesh draw", "finishes": finishes}
        # The static material path owns the core PBR channels. Finish classes
        # survive separately, including when an optional finish extension is used.
        for material in document.get("materials", []):
            for name in kit_finish.extensions(document):
                material.get("extensions", {}).pop(name, None)
        try:
            plan = PrefabPlan(encode_glb(document, binary), "kit_lod")
        except Refusal as error:
            return {"unsupported": str(error), "finishes": finishes}
        finishes = {key: finishes[key] for key in plan.materials}
        outputs = stage / "outputs"
        outputs.mkdir()
        entries = {}
        remaining = MAX_OUTPUT
        for name, task in plan.tasks.items():
            mesh = task["kind"] == "mesh"
            path = stage / ("part.glb" if mesh else "map.image")
            path.write_bytes(encode_glb(task["payload"], plan.binary) if mesh else task["payload"])
            subprocess.run([processor, path, outputs / name, *task["arguments"]], check=True)
            remaining -= (outputs / name).stat().st_size
            if remaining < 0:
                raise ValueError("Compiled kit LOD exceeds the static prefab budget")
            data = (outputs / name).read_bytes()
            info = mesh_info(data) if mesh else texture_info(data)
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


def prepare(library, installed, cache, processor):
    pins = parse_json((library / "pins.json").read_bytes())
    bundles = parse_json((library / "bundles.json").read_bytes())
    cache.mkdir(parents=True, exist_ok=True)
    compiled = {}
    processor_digest = file_digest(processor)
    for key, pin in pins.items():
        source = parts.acquire.checked_path(installed, key + "/" + bundles[key]["sha256"])
        if not source.exists():
            continue
        parts.acquire.verify_install(source, pin["members"])
        manifest = parse_json((source / parts.MANIFEST).read_bytes())
        asset_kit.load_manifest(manifest, asset_kit.read_glbs(manifest, source),
                                asset_kit.material_ids(parts.ROOT / "data/common/physical_materials.json"))
        for part in manifest["parts"]:
            for lod in part["lods"]:
                name = lod["glb"]
                expected = manifest["glbs"][name]
                if expected not in compiled:
                    morph = part.get("prop", {}).get("morph", False)
                    compiled[expected] = compile_lod(source / name, expected, processor,
                                                     processor_digest, cache, morph)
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
    args = parser.parse_args()
    prepare(parts.LIBRARY, args.installed, args.cache, args.processor)
