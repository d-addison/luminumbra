#!/usr/bin/env python3
"""Capture deterministic static look evidence from verified parts-library kits."""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import asset_kit
import parts_library as library
import kit_finish
import validate_glb
from luminumbra_author import contracts, prefab, service
from luminumbra_author.formats import mesh_info

sys.path.insert(0, str(library.ROOT / "tools"))
from ppm_to_png import write_png

VIEWS = [(rig, elevation, azimuth) for rig in ("studio", "dawn")
         for elevation in (15, 45) for azimuth in range(0, 360, 45)]
MIN_COVERAGE = 0.02


def read_source(path):
    doc, binary = validate_glb.parse_glb_bytes(path.read_bytes(), json_loader=contracts.parse_json)
    report, status = validate_glb.report_for_validator(validate_glb.Validator(path, doc, binary, "kit"))
    if any(f["rule_id"] in ("material.texture", "material.emissive_texture")
           for f in report["findings"]):
        raise ValueError(f"{path.name}: missing texture or invalid map: {report['findings']}")
    if status:
        raise ValueError(f"{path.name} failed kit admission: {report['findings']}")
    if report["profile"] != "static":
        raise ValueError(f"{path.name}: expected a static kit mesh")
    return doc, binary


def prepare(doc):
    """Assign deterministic prefab correlation IDs without modifying the pin."""
    for collection, key in (("nodes", "object"), ("meshes", "asset")):
        for i, record in enumerate(doc[collection]):
            record["extras"] = {f"luminumbra.{key}_id": f"{key}{i}"}
    materials = doc.setdefault("materials", [])
    # The synthetic atlas has no glTF material. Give such primitives the
    # contract's default matte finish instead of glTF's default white metal.
    missing = [p for mesh in doc["meshes"] for p in mesh["primitives"] if "material" not in p]
    if missing:
        for primitive in missing:
            primitive["material"] = len(materials)
        materials.append({"name": "default", "pbrMetallicRoughness": {
            "baseColorFactor": [0.5, 0.5, 0.5, 1], "metallicFactor": 0}})
    result = {}
    for i, material in enumerate(materials):
        key = f"material{i}"
        name = material.get("name", key)
        extras = material.get("extras")
        extras = extras if isinstance(extras, dict) else {}
        default = "glass" if material.get("alphaMode") == "BLEND" else kit_finish.TABLE["default"]
        finish = extras.get(kit_finish.CLASS_KEY, default)
        roughness = material.get("pbrMetallicRoughness", {}).get("roughnessFactor", 1)
        result[key] = {"name": name, "index": i, "finish": finish, "roughness_factor": roughness}
        material["extras"] = {**extras, "luminumbra.material_id": key}
    return result


def compile_prefab(work, processor, doc, binary):
    # Use the normal static compiler, including its UV selection, texture
    # samplers, color spaces, normal mip chains and cutout coverage.
    source = prefab.encode_glb(doc, binary)
    (work / "part.glb").write_bytes(source)
    contracts.atomic_json(work / "asset.json", {
        "schema": contracts.ASSET, "asset_id": "kit.part", "revision": 1,
        "profile": contracts.PREFAB_PROFILE, "source": "part.glb", "dependencies": [],
        "exporter": {"id": "turntable", "sha256": contracts.file_digest(Path(__file__))}})
    toolchain = work / "toolchain.json"
    shutil.copy2(processor, work / "asset_processor")
    contracts.atomic_json(toolchain, {"schema": contracts.TOOLCHAIN, "id": "turntable",
                          "processor": "asset_processor",
                          "files": {"asset_processor": contracts.file_digest(processor)}})
    with service.BuildService(work, toolchain) as compiler:
        job = compiler.submit("asset.json", 1)
        while job["status"] not in service.TERMINAL:
            time.sleep(0.02)
            job = compiler.status(job["job_id"])
        if job["status"] != "succeeded":
            raise ValueError(f"static compilation failed: {job['findings']}")
        generation = job["job_id"]
        manifest = compiler.root / "generations" / generation / "manifest.json"
        return generation, contracts.file_digest(manifest)


def check_response(material):
    if material["finish"] == "glass":
        transmission = material.get("glass_transmission_rgb")
        delta = material.get("glass_rendered_delta")
        # Allow quantization error when the RGB slopes are recovered from 8-bit captures.
        if (not isinstance(transmission, list) or len(transmission) != 3
                or not all(type(v) in (int, float) and math.isfinite(v) and -.05 <= v <= 1.05
                           for v in transmission)
                or type(delta) not in (int, float) or not math.isfinite(delta)
                or not 1 / 255 < delta <= 1):
            raise ValueError(f"{material['name']}: missing glass response")
        return
    peak, off = material["specular_peak"], material["specular_off_axis"]
    # Even fully rough GGX retains a broad lobe. Glossy metals concentrate
    # considerably more energy at the mirror angle.
    # The texture can only reduce the roughness factor. If the whole finish
    # is glossy, a weak broad highlight from the default material must fail.
    ratio = 4 if material["roughness_factor"] <= .5 else 1.1
    if not (math.isfinite(peak) and math.isfinite(off) and peak > ratio * off >= 0):
        raise ValueError(f"{material['name']}: missing finish response")
    if material["finish"] == "matte_dielectric" and peak > 0.18:
        raise ValueError(f"{material['name']}: excessive matte highlight")


def run_renderer(label, command):
    env = dict(os.environ, LIBGL_ALWAYS_SOFTWARE="1", GALLIUM_DRIVER="llvmpipe",
               MESA_LOADER_DRIVER_OVERRIDE="swrast", __GLX_VENDOR_LIBRARY_NAME="mesa",
               LP_NUM_THREADS="2", MESA_GLTHREAD="false", XDG_SESSION_TYPE="x11")
    env.pop("WAYLAND_DISPLAY", None)
    if not env.get("DISPLAY"):
        command[:0] = ["xvfb-run", "-a", "-s", "-screen 0 1280x720x24 -noreset"]
    # xvfb-run combines diagnostics and stdout on some distributions.
    run = subprocess.run(command, env=env, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, encoding="utf-8")
    if run.returncode:
        raise ValueError(f"{label}: capture exited {run.returncode}: {run.stdout.strip()}")


def compare_part(source, work, previews, processor, renderer, part, levels):
    """Use the verified LOD0 sphere for every camera, including displaced candidates."""
    rows = []
    bindings = {}
    with (work / levels[0]["mesh"]).open("rb") as mesh:
        sphere = struct.unpack_from("<4f", mesh.read(28), 12)
    for level in levels:
        row = level.copy()
        rows.append(row)
        if row["generated"]:
            row["draws"] = [{**draw, **bindings[draw["material"]]} for draw in row["draws"]]
            continue
        doc, binary = validate_glb.parse_glb_bytes(
            (source / row["material_glb"]).read_bytes(), kit=True, processor=processor,
            json_loader=contracts.parse_json)
        # The static prefab profile renders at rest, with no wind or response stream.
        for mesh in doc["meshes"]:
            for primitive in mesh["primitives"]:
                for name in ("_WIND", "COLOR_0", "TANGENT"):
                    primitive["attributes"].pop(name, None)
        original_count = len(doc.get("materials", ()))
        materials = prepare(doc)
        if row["level"] == 0:
            for key, material in materials.items():
                index = material["index"]
                pbr = doc["materials"][index].get("pbrMetallicRoughness", {})
                # The kit compiler bakes the base colour UV transform into LMSH.
                extensions = pbr.get("baseColorTexture", {}).get("extensions", {})
                bindings[index if index < original_count else -1] = dict(
                    material_id=key, baked_uv="KHR_texture_transform" in extensions)
        project = previews / str(row["level"])
        project.mkdir()
        generation, digest = compile_prefab(project, processor, doc, binary)
        row["prefab"] = dict(project=str(project.resolve()), generation=generation, digest=digest)
    contracts.atomic_json(work / "visual-input.json", dict(sphere=sphere, rows=rows))
    run_renderer(part, [renderer, "--lod", library.ROOT, work])
    result = contracts.parse_json((work / "visual-output.json").read_bytes())
    if ([r["level"] for r in result["levels"]] != [r["level"] for r in levels[1:]]
            or any(len(r["views"]) != 8 for r in result["levels"])):
        raise ValueError(f"{part}: incomplete LOD visual report")
    return result


def compare_lods(source, work, processor, renderer, compiled, output):
    parts = {}
    failures = []
    for part, levels in sorted(compiled["parts"].items()):
        with tempfile.TemporaryDirectory(dir=work) as previews:
            result = compare_part(source, work, Path(previews), processor, renderer, part, levels)
        parts[part] = result
        for row in result["levels"]:
            if row["passed"] is not True:
                failures.append(f"{part} LOD{row['level']} view {row['worst_view']}: "
                                f"silhouette {row['silhouette_px']} px (limit {result['pixel_limit']}), "
                                f"RGB MAE {row['rgb_mae']:.3f} (limit {result['rgb_mae_limit']}), "
                                f"reference pixels {sum(v['reference_pixels'] for v in row['views'])}")
    report = dict(schema="luminumbra.kit_lod_visual.v1", kit_id=compiled["kit_id"],
                  asset_kit_sha256=compiled["asset_kit_sha256"], parts=parts, passed=not failures)
    output.parent.mkdir(parents=True, exist_ok=True)
    contracts.atomic_json(output, report)
    if failures:
        raise ValueError(f"LOD visual regression ({output}): " + ", ".join(failures))


def capture(path, output, processor, renderer):
    try:
        doc, binary = read_source(path)
        materials = prepare(doc)
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            generation, digest = compile_prefab(work, processor, doc, binary)
            run_renderer(path.name, [renderer, library.ROOT, work, generation, digest])
            result = contracts.parse_json((work / "capture.json").read_bytes())
            pixels = (work / "frames.rgb").read_bytes()
    except contracts.Refusal as error:
        if error.finding["rule_id"] == "json.nonfinite":
            raise ValueError("non-finite material or GLB number") from error
        raise
    frames = result["frames"]
    size = result["width"]
    stride = size * size * 3
    if ([(f["rig"], f["elevation"], f["azimuth"]) for f in frames] != VIEWS
            or size <= 0 or len(pixels) != stride * len(VIEWS) or "llvmpipe" not in result["renderer"]):
        raise ValueError("missing or incomparable turntable views")
    # A single-sided card can legitimately disappear from behind or edge-on.
    for rig in ("studio", "dawn"):
        if max(f["coverage"] for f in frames if f["rig"] == rig) < MIN_COVERAGE:
            raise ValueError(f"{path.name}: insufficient frame coverage in {rig}")
    responses = result.pop("responses")
    result["materials"] = []
    if not responses or set(responses) - materials.keys():
        raise ValueError("missing material binding")
    for key, source in materials.items():
        if key in responses:
            material = {**responses[key], **source}
            check_response(material)
            result["materials"].append(material)
    output.mkdir(parents=True, exist_ok=True)
    for index, (frame, (rig, elevation, azimuth)) in enumerate(zip(frames, VIEWS, strict=True)):
        frame["file"] = f"{rig}-{elevation}-{azimuth:03d}.png"
        dest = output / frame["file"]
        write_png(dest, size, size, pixels[index * stride:(index + 1) * stride])
        frame["sha256"] = contracts.file_digest(dest)
    return result


def triangle_count(processor, path):
    with tempfile.TemporaryDirectory() as temp:
        output = Path(temp) / "lod.lmesh"
        subprocess.run([processor, path, output, "--kit"], check=True, stdout=subprocess.DEVNULL)
        return mesh_info(output.read_bytes())["triangles"]


# Three-bit rows. The manifest limits part IDs to letters, digits and underscores.
GLYPHS = dict(zip("abcdefghijklmnopqrstuvwxyz0123456789_ ", (
    "25755", "65656", "34443", "65556", "74647", "74644", "34553", "55755", "72227",
    "11152", "55655", "44447", "57755", "57555", "25552", "65644", "25573", "65655",
    "34216", "72222", "55557", "55552", "55775", "55255", "55222", "71247",
    "75557", "26227", "71247", "71217", "55711", "74617", "64757", "71122", "75757",
    "75713", "00007", "00000"), strict=True))


def contact_sheet(output, rows):
    """Group eight angles horizontally, then elevations, rigs and parts."""
    tile = 96
    step = tile + 4
    header = 48
    width, height = 100 + 8 * step, len(rows) * (header + 4 * step)
    sheet = bytearray(b"\x18\x1c\x24" * (width * height))

    def label(x, y, text, color=b"\xe5\xed\xf5"):
        for letter in text:
            for row, bits in enumerate(GLYPHS[letter]):
                for bit in range(3):
                    if int(bits) & (4 >> bit):
                        for line in range(2):
                            p = ((y + row * 2 + line) * width + x + 2 * bit) * 3
                            sheet[p:p+6] = color * 2
            x += 8

    for index, (directory, result) in enumerate(rows):
        top = index * (header + 4 * step)
        label(8, top + 8, directory.name)
        for number, frame in enumerate(result["frames"]):
            row, col = divmod(number, 8)
            x, y = 100 + col * step, top + header + row * step
            if row == 0:
                angle = str(frame["azimuth"])
                label(x + tile // 2 - len(angle) * 4, top + 28, angle)
            if col == 0:
                label(8, y + tile // 2, f"{frame['rig']} {frame['elevation']}",
                      b"\xff\xb9\x67" if row >= 2 else b"\x93\xd5\xe7")
            w, h, channels, pixels = kit_finish.png((directory / frame["file"]).read_bytes())
            if (w, h, channels) != (2 * tile, 2 * tile, 3):
                raise ValueError("unexpected contact tile extent")
            for line in range(tile):
                p = ((y + line) * width + x) * 3
                start = line * w * 6
                for channel in range(3):
                    sheet[p+channel:p+tile*3:3] = pixels[start+channel:start+w*3:6]
    write_png(output / "contact.png", width, height, sheet)


def render_kit(kit, directory, output, processor, renderer):
    manifest = contracts.parse_json((directory / library.MANIFEST).read_bytes())
    materials = asset_kit.material_ids(library.ROOT / "data/common/physical_materials.json")
    asset_kit.load_manifest(manifest, materials=materials)
    captures, counts, rows = {}, {}, []
    for part in manifest["parts"]:
        folder = output / part["id"]
        lods = []
        for lod in part["lods"]:
            name = lod["glb"]
            digest = manifest["glbs"][name]
            if digest not in counts:
                counts[digest] = triangle_count(processor, directory / name)
            lods.append({**lod, "sha256": digest, "triangles": counts[digest]})
        primary = lods[0]
        key = primary["sha256"]
        if key not in captures:
            result = capture(directory / primary["glb"], folder, processor, renderer)
            if result["triangles"] != primary["triangles"]:
                raise ValueError(f"{part['id']}: compiled vs rendered triangle mismatch")
            captures[key] = (folder, result)
        else:
            original, result = captures[key]
            folder.mkdir(parents=True, exist_ok=True)
            for frame in result["frames"]:
                shutil.copyfile(original / frame["file"], folder / frame["file"])
        sidecar = {**result, "schema": "luminumbra.kit_turntable.v1", "id": part["id"],
                   "kit_id": manifest["kit_id"], "bundle": kit.name, "archive_sha256": kit.archive["sha256"],
                   "manifest_sha256": kit.members[library.MANIFEST]["sha256"], "lods": lods}
        document = json.dumps(sidecar, indent=2, sort_keys=True, allow_nan=False)
        (folder / "part.json").write_text(document + "\n", encoding="utf-8")
        rows.append((folder, result))
    contact_sheet(output, rows)
    print(f"{kit.name}: {len(rows)} parts, {len(captures)} unique turntables")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", nargs="?", help="versioned bundle key (default: all)")
    parser.add_argument("--root", type=Path, default=library.ROOT / "build/turntable-inputs")
    parser.add_argument("--cache", type=Path, default=library.ROOT / ".asset-cache")
    parser.add_argument("--offline", action="store_true")
    parser.add_argument("--processor", type=Path, required=True)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    kits = library.catalog()
    for key in ([args.bundle] if args.bundle else kits):
        kit = kits[key]
        directory = library.fetch(kit, args.root, args.cache, offline=args.offline)
        render_kit(kit, directory, args.output / key, args.processor, args.renderer)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError, zipfile.BadZipFile) as error:
        sys.exit(f"Kit turntable refused: {error}")
