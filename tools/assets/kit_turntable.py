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
import kit_basis
import kit_finish
import kit_geometry
import matlib
import validate_glb
from luminumbra_author import contracts, prefab, service
from luminumbra_author.formats import mesh_info

sys.path.insert(0, str(library.ROOT / "tools"))
from ppm_to_png import png_bytes, write_png

VIEWS = [(rig, elevation, azimuth) for rig in ("studio", "dawn")
         for elevation in (15, 45) for azimuth in range(0, 360, 45)]
MIN_COVERAGE = 0.02


def prefab_images(validator):
    """Bridge selected KTX2 maps to the static compiler, retaining cutout alpha."""
    doc = validator.document
    formats = {kit_finish.DIRECT, kit_finish.BASIS}
    if not formats.intersection(doc.get("extensionsUsed", [])):
        return validator.binary
    bindings, multichannel = kit_basis.bindings(doc)
    data = bytearray(validator.binary)
    for index, texture in enumerate(doc.get("textures", [])):
        extensions = texture.get("extensions", {})
        if not formats.intersection(extensions):
            continue
        direct = kit_finish.DIRECT in extensions
        selected = extensions[kit_finish.DIRECT if direct else kit_finish.BASIS]
        decoded = validator.ktx_images.get(index)
        if decoded is None:
            # Admission retains only the maps used for finish calculations.
            kind = bindings[index][0][2]
            if kind == "mask" and (not direct or selected["source"] in multichannel):
                kind = "orm"
            decoded = kit_basis.decode(kit_basis.ktx_source(validator, selected), kind,
                                       validator.processor, direct=direct)
        width, height, _, pixels = decoded
        image = png_bytes(width, height, pixels, alpha=True)
        data.extend(bytes(-len(data) % 4))
        if len(data) + len(image) > contracts.MAX_SNAPSHOT:
            raise ValueError("decoded kit maps exceed the prefab snapshot budget")
        texture["source"] = len(doc["images"])
        doc["images"].append(dict(bufferView=len(doc["bufferViews"]), mimeType="image/png"))
        doc["bufferViews"].append(dict(buffer=0, byteOffset=len(data), byteLength=len(image)))
        data.extend(image)
        for name in formats:
            extensions.pop(name, None)
        if not extensions:
            del texture["extensions"]
    for key in ("extensionsUsed", "extensionsRequired"):
        if key in doc:
            doc[key] = [name for name in doc[key] if name not in formats]
            if not doc[key]:
                del doc[key]
    doc["buffers"][0]["byteLength"] = len(data)
    return bytes(data)


def read_source(path, processor=None, *, morph=False, grows=None, pack=None):
    doc, binary = validate_glb.parse_glb_bytes(
        path.read_bytes(), kit=True, processor=processor, json_loader=contracts.parse_json,
        grows=grows)
    validator = validate_glb.Validator(path, doc, binary, "morph" if morph else "kit", pack)
    validator.processor = processor
    report, status = validate_glb.report_for_validator(validator, grows=grows)
    if any(f["rule_id"] in ("material.texture", "material.emissive_texture")
           for f in report["findings"]):
        raise ValueError(f"{path.name}: missing texture or invalid map: {report['findings']}")
    if status:
        raise ValueError(f"{path.name} failed kit admission: {report['findings']}")
    if report["profile"] != "static":
        raise ValueError(f"{path.name}: expected a static kit mesh")
    return doc, prefab_images(validator)


def prepare(doc, *, morph=False):
    """Assign deterministic prefab correlation IDs without modifying the pin."""
    kit_geometry.ensure_prefab_scene(doc)
    for mesh in doc["meshes"]:
        for primitive in mesh["primitives"]:
            # Still frames have no wind or response stream. The static shader
            # derives the tangent frame from the selected UVs.
            for name in ("_WIND", "_GROWTH_ORDER", "COLOR_0", "TANGENT"):
                primitive["attributes"].pop(name, None)
            if morph:
                # The native evaluator supplies the posed vertices from the
                # original LMOR. Only the material goes through the prefab.
                primitive.pop("targets")
                mesh.pop("weights", None)
    if morph:
        for node in doc["nodes"]:
            node.pop("weights", None)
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


def finite(value):
    return type(value) in (int, float) and math.isfinite(value)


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
    peak, off = material.get("specular_peak"), material.get("specular_off_axis")
    # Even fully rough GGX retains a broad lobe. Glossy metals concentrate
    # considerably more energy at the mirror angle.
    # The G-buffer sample also catches smooth patches selected by an ORM map.
    roughness = material.get("sample_roughness")
    factor = material.get("roughness_factor")
    if not all(finite(value) and 0 <= value <= 1 for value in (roughness, factor)):
        raise ValueError(f"{material['name']}: missing finish roughness")
    ratio = 4 if min(factor, roughness) <= .5 else 1.1
    if not (finite(peak) and finite(off) and peak > ratio * off >= 0):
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


def compare_part(source, work, previews, processor, renderer, part, levels, plants, pack,
                 library_args):
    """Use the verified LOD0 sphere for every camera, including displaced candidates."""
    rows = []
    bindings = {}
    with (work / levels[0]["mesh"]).open("rb") as mesh:
        sphere = struct.unpack_from("<4f", mesh.read(28), 12)
    job = dict(sphere=sphere, rows=rows)
    for level in levels:
        row = level.copy()
        rows.append(row)
        if row["generated"]:
            if "bindings" in rows[0]:
                row["bindings"] = contracts.file_digest(work / (row["mesh"] + ".matlib.json"))
            else:
                row["draws"] = [{**draw, **bindings[draw["material"]]} for draw in row["draws"]]
            continue
        name = row["material_glb"]
        doc, binary = read_source(source / name, processor, grows=plants.get(name), pack=pack)
        if matlib.references(doc.get("materials")):
            # Use the client loader for shared tiles and trim strips. Each authored
            # and generated mesh has its own compiled draw ranges.
            directory, pin, registry = library_args
            job["matlib"] = dict(directory=str(directory), pin=pin, registry=str(registry))
            row["bindings"] = contracts.file_digest(work / (row["mesh"] + ".matlib.json"))
            continue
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
    contracts.atomic_json(work / "visual-input.json", job)
    run_renderer(part, [renderer, "--lod", library.ROOT, work])
    result = contracts.parse_json((work / "visual-output.json").read_bytes())
    if ([r["level"] for r in result["levels"]] != [r["level"] for r in levels[1:]]
            or any(len(r["views"]) != 8 for r in result["levels"])):
        raise ValueError(f"{part}: incomplete LOD visual report")
    return result


def lod_measurements(chain):
    fields = ("level", "material_glb", "generated", "triangles", "sha256", "max_deviation_m")
    return [{key: row[key] for key in fields if key in row} for row in chain]


def compare_lods(source, work, processor, renderer, compiled, output, *, plants=None, pack=None,
                 library_args=None):
    parts = {}
    failures = []
    for part, levels in sorted(compiled["parts"].items()):
        with tempfile.TemporaryDirectory(dir=work) as previews:
            result = compare_part(source, work, Path(previews), processor, renderer, part,
                                  levels, plants or {}, pack, library_args)
        parts[part] = {**result, "compiled_lods": lod_measurements(levels)}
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


def check_materials(doc, materials, responses):
    # Unused materials and authoring meshes outside the selected scene have no draw.
    _, world = kit_geometry.scene(doc)
    used = {primitive["material"] for i in world if "mesh" in doc["nodes"][i]
            for primitive in doc["meshes"][doc["nodes"][i]["mesh"]]["primitives"]}
    if not used or responses.keys() != {f"material{i}" for i in used}:
        raise ValueError("missing or unexpected material binding")
    slots = {i: set() for i in used}
    for bindings in kit_basis.bindings(doc)[0].values():
        for index, role, _ in bindings:
            if index in slots:
                slots[index].add(role)
    kinds = {"matte_dielectric": "legacy", "painted_worn_metal": "legacy", "eye": "clearcoat"}
    result = []
    for index in sorted(used):
        key = f"material{index}"
        material = {**responses[key], **materials[key]}
        finish = material["finish"]
        if material.get("draw_finish") != kinds.get(finish, finish):
            raise ValueError(f"{material['name']}: wrong draw finish for {finish}")
        roles = material.get("texture_roles")
        if not isinstance(roles, list) or sorted(roles) != sorted(slots[index]):
            raise ValueError(f"{material['name']}: missing or unexpected texture binding")
        check_response(material)
        result.append(material)
    return result


def check_frames(frames, size):
    if [(f["rig"], f["elevation"], f["azimuth"]) for f in frames] != VIEWS:
        raise ValueError("missing or incomparable turntable views")
    for frame in frames:
        n = frame["covered_pixels"]
        if (type(n) is not int or not 0 <= n <= size * size or not finite(frame["coverage"])
                or frame["coverage"] != n / (size * size)):
            raise ValueError("invalid frame coverage")
        if not finite(frame["specular_peak"]) or frame["specular_peak"] < 0:
            raise ValueError("invalid frame specular peak")
        for field in ("luminance", "saturation"):
            stats = frame[field]
            if not n and stats is None:
                continue
            if (not n or not isinstance(stats, dict)
                    or not all(finite(stats.get(k)) for k in ("min", "mean", "max"))
                    or not 0 <= stats["min"] <= stats["mean"] <= stats["max"] <= 1
                    or (field == "luminance" and stats["min"] == 0)):
                raise ValueError(f"invalid frame {field}")
    # A single-sided card can legitimately disappear from behind or edge-on.
    for rig in ("studio", "dawn"):
        if max(f["coverage"] for f in frames if f["rig"] == rig) < MIN_COVERAGE:
            raise ValueError(f"insufficient frame coverage in {rig}")


def capture(path, output, processor, renderer, *, morph=False, grows=None):
    try:
        doc, binary = read_source(path, processor, morph=morph, grows=grows)
        materials = prepare(doc, morph=morph)
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            if morph:
                subprocess.run([processor, path, work / "part.lmorph", "--kit"], check=True)
            generation, digest = compile_prefab(work, processor, doc, binary)
            command = [renderer, library.ROOT, work, generation, digest]
            if morph:
                command.append("--morph")
            run_renderer(path.name, command)
            result = contracts.parse_json((work / "capture.json").read_bytes())
            pixels = (work / "frames.rgb").read_bytes()
    except contracts.Refusal as error:
        if error.finding["rule_id"] == "json.nonfinite":
            raise ValueError("non-finite material or GLB number") from error
        raise
    frames = result["frames"]
    size = result["width"]
    stride = size * size * 3
    if size != 192 or len(pixels) != stride * len(VIEWS) or "llvmpipe" not in result["renderer"]:
        raise ValueError("missing or incomparable turntable views")
    try:
        check_frames(frames, size)
        result["materials"] = check_materials(doc, materials, result.pop("responses"))
    except ValueError as error:
        raise ValueError(f"{path.name}: {error}") from error
    if morph:
        result["pose"] = "default_weights"
    output.mkdir(parents=True, exist_ok=True)
    for index, (frame, (rig, elevation, azimuth)) in enumerate(zip(frames, VIEWS, strict=True)):
        frame["file"] = f"{rig}-{elevation}-{azimuth:03d}.png"
        dest = output / frame["file"]
        write_png(dest, size, size, pixels[index * stride:(index + 1) * stride])
        frame["sha256"] = contracts.file_digest(dest)
    return result


def triangle_count(processor, path, morph, plant_manifest=None):
    if morph:
        doc, _ = read_source(path, processor, morph=True)
        return kit_geometry.indexed_triangles(doc)
    with tempfile.TemporaryDirectory() as temp:
        output = Path(temp) / "lod.lmesh"
        context = ["--plant-manifest", plant_manifest] if plant_manifest else []
        subprocess.run([processor, path, output, "--kit", *context],
                       check=True, stdout=subprocess.DEVNULL)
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


def admission_lods(kit, manifest, reports):
    report = contracts.parse_json((reports / f"{kit.name}.json").read_bytes())
    if (report["schema"] != "luminumbra.kit_lod_visual.v1" or report["passed"] is not True
            or report["asset_kit_sha256"] != kit.world_content_sha256
            or report["kit_id"] != manifest["kit_id"]
            or report["parts"].keys() != {p["id"] for p in manifest["parts"]}):
        raise ValueError(f"{kit.name}: stale LOD admission report")
    return {key: part["compiled_lods"] for key, part in report["parts"].items()}


def prop_lods(part, glbs, chain):
    levels = []
    if len(chain) != len(library.kit_lods.SWITCH_PIXELS):
        raise ValueError(f"{part['id']}: incomplete compiled LOD chain")
    for level, row in enumerate(chain):
        generated = level >= len(part["lods"])
        name = part["lods"][0 if generated else level]["glb"]
        if (row["level"] != level or row["generated"] is not generated or row["material_glb"] != name
                or type(row["triangles"]) is not int or row["triangles"] <= 0
                or not contracts.SHA.fullmatch(row["sha256"])):
            raise ValueError(f"{part['id']}: invalid compiled LOD{level}")
        lod = dict(level=level, glb=name, sha256=glbs[name], generated=generated,
                   mesh_sha256=row["sha256"], triangles=row["triangles"])
        if "max_deviation_m" in row:
            lod["max_deviation_m"] = row["max_deviation_m"]
        levels.append(lod)
    return levels


def measure_lods(kit, directory, manifest, processor, reports):
    """Keep source hashes and compiled mesh hashes distinct for generated levels."""
    parts = manifest["parts"]
    if library.standalone_kit(manifest) and library.static_parts(manifest):
        if reports is None:
            with tempfile.TemporaryDirectory() as work:
                compiled = library.compile_static_lods(kit, directory, manifest, processor, work)
            chains = compiled["parts"]
        else:
            chains = admission_lods(kit, manifest, reports)
        return {p["id"]: prop_lods(p, manifest["glbs"], chains[p["id"]]) for p in parts}
    plants = asset_kit.plant_members(parts)
    counts, levels = {}, {}
    for part in parts:
        lods = levels[part["id"]] = []
        for lod in part["lods"]:
            name = lod["glb"]
            digest = manifest["glbs"][name]
            if digest not in counts:
                member = directory / library.MANIFEST if name in plants else None
                counts[digest] = triangle_count(processor, directory / name,
                                                name in kit.morphs, member)
            lods.append({**lod, "sha256": digest, "generated": False, "triangles": counts[digest]})
    return levels


def render_kit(kit, directory, output, processor, renderer, *, reports=None):
    manifest = contracts.parse_json((directory / library.MANIFEST).read_bytes())
    materials = asset_kit.material_ids(library.ROOT / "data/common/physical_materials.json")
    has_plants = any("plant_growth" in part for part in manifest["parts"])
    glbs = asset_kit.read_glbs(manifest, directory) if has_plants else None
    asset_kit.load_manifest(manifest, glbs, materials=materials, processor=processor)
    plants = asset_kit.plant_members(manifest["parts"])
    levels = measure_lods(kit, directory, manifest, processor, reports)
    captures, rows = {}, []
    for part in manifest["parts"]:
        folder = output / part["id"]
        lods = levels[part["id"]]
        primary = lods[0]
        key = primary["sha256"]
        if key not in captures:
            result = capture(directory / primary["glb"], folder, processor, renderer,
                             morph=primary["glb"] in kit.morphs, grows=plants.get(primary["glb"]))
            captures[key] = (folder, result)
        else:
            original, result = captures[key]
            folder.mkdir(parents=True, exist_ok=True)
            for frame in result["frames"]:
                shutil.copyfile(original / frame["file"], folder / frame["file"])
        if result["triangles"] != primary["triangles"]:
            raise ValueError(f"{part['id']}: compiled vs rendered triangle mismatch")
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
    parser.add_argument("--lod-reports", type=Path, help="reuse this run's verified LOD readback")
    args = parser.parse_args()
    kits = library.catalog()
    for key in ([args.bundle] if args.bundle else kits):
        kit = kits[key]
        directory = library.fetch(kit, args.root, args.cache, offline=args.offline,
                                  processor=args.processor)
        render_kit(kit, directory, args.output / key, args.processor, args.renderer,
                   reports=args.lod_reports)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError, zipfile.BadZipFile) as error:
        sys.exit(f"Kit turntable refused: {error}")
