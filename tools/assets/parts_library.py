#!/usr/bin/env python3
"""Pack, fetch or admit pinned Atlas kits without a Blender installation."""

from __future__ import annotations

import argparse
import json
from dataclasses import dataclass
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/assets"))
sys.path.insert(0, str(ROOT / "tools/blender"))
sys.path.insert(0, str(ROOT / "tools/blender/authoring/service"))
import acquire
import kit_basis
import kit_lods
import asset_kit
from luminumbra_author.contracts import file_digest, parse_json
from luminumbra_author.formats import clip_info, mesh_info
from validate_glb import Validator, parse_glb_bytes, report_for_path, validate_wind_lods

LIBRARY = ROOT / "parts-library"
# Production kits are game content and ship as luminumbra-game releases. Only
# the synthetic admission fixture is an engine release.
ENGINE_RELEASES = "https://github.com/d-addison/luminumbra/releases/download"
GAME_RELEASES = "https://github.com/d-addison/luminumbra-game/releases/download"
FIXTURE = "atlas-fixture-v1"
MANIFEST = "manifest.json"
KIT_MEMBER = re.compile(r"(?:[a-z0-9][a-z0-9_.-]{0,63}/){0,7}[a-z][a-z0-9_]{0,63}\.(?:glb|fracture\.json)")
# ZIP member streams are binary-only. Their modes are "r" and "w".
open_zip_member = zipfile.ZipFile.open


def release_url(name):
    """Return the only accepted download URL for a reviewed bundle key."""
    host = ENGINE_RELEASES if name == FIXTURE else GAME_RELEASES
    return f"{host}/parts-{name}/{name}.zip"


@dataclass(frozen=True)
class Kit:
    name: str
    archive: dict
    members: dict
    world_content_sha256: str
    part_sound: tuple[Path, str] | None = None
    morphs: frozenset[str] = frozenset()


def inventory(label, expected, actual):
    missing, extra = sorted(set(expected) - set(actual)), sorted(set(actual) - set(expected))
    if missing or extra:
        raise ValueError(f"{label}: missing {missing}, extra {extra}")


def check_identity(label, item):
    if not isinstance(item, dict):
        raise ValueError(f"invalid {label}")
    try:
        acquire.validate_identity(item)
    except (TypeError, ValueError) as error:
        raise ValueError(f"invalid {label} size or SHA-256") from error


def catalog(library=LIBRARY):
    inventory("parts library", {"bundles.json", "pins.json", "manifests"},
              [path.name for path in library.iterdir()])
    bundles = parse_json((library / "bundles.json").read_bytes())
    pins = parse_json((library / "pins.json").read_bytes())
    if not isinstance(pins, dict) or not pins or not isinstance(bundles, dict):
        raise ValueError("expected a nonempty parts library")
    inventory("bundle index", pins, bundles)
    manifests = library / "manifests"
    expected_manifests = {key + ".json" for key in pins}
    kits = {}
    for name, pin in pins.items():
        if not re.fullmatch(r"[a-z][a-z0-9_-]*-v[0-9]+(?:\.[0-9]+)*", name):
            raise ValueError(f"invalid versioned bundle name {name!r}")
        archive = bundles[name]
        check_identity(f"bundle {name}", archive)
        if archive.get("url") != release_url(name):
            raise ValueError(f"{name}: expected versioned GitHub release URL")
        if (not isinstance(pin, dict) or not isinstance(pin.get("world_content_sha256"), str)
                or not re.fullmatch("[0-9a-f]{64}", pin["world_content_sha256"])):
            raise ValueError(f"{name}: invalid reviewed world content pin")
        members = pin.get("members")
        if not isinstance(members, dict) or MANIFEST not in members or len(members) < 2:
            raise ValueError(f"{name}: expected manifest and GLB pins")
        for path, identity in members.items():
            acquire.relative_path(path)
            if path != MANIFEST and (len(path) > 255 or not KIT_MEMBER.fullmatch(path)):
                raise ValueError(f"{name}: invalid GLB path {path!r}")
            check_identity(f"{name} member {path}", identity)
        if sum(entry["size"] for entry in members.values()) > acquire.MAX_PACK_BYTES:
            raise ValueError(f"{name}: kit exceeds expanded asset limit")
        manifest = acquire.checked_path(manifests, name + ".json")
        if not acquire.matches(manifest, members[MANIFEST]):
            raise ValueError(f"{name}: committed manifest pin mismatch")
        document = parse_json(manifest.read_bytes())
        if document["schema"] not in (asset_kit.SCHEMA_V1, asset_kit.SCHEMA_V2):
            raise ValueError(f"{name}: unsupported kit schema")
        morphs = frozenset()
        if document["schema"] == asset_kit.SCHEMA_V2:
            asset_kit.load_manifest(document, materials=asset_kit.material_ids(
                ROOT / "data/common/physical_materials.json"))
            morphs = frozenset(lod["glb"] for part in document["parts"]
                               if part.get("prop", {}).get("morph") for lod in part["lods"])
            if any(path in morphs for part in document["parts"]
                   if not part.get("prop", {}).get("morph")
                   for path, _ in asset_kit.part_files(part)):
                raise ValueError(f"{name}: GLB shared between mesh and morph profiles")
        expected = {path: item["sha256"] for path, item in members.items() if path != MANIFEST}
        assets = {**document["glbs"], **document.get("fracture_sidecars", {})}
        inventory(f"{name} GLB pins", expected, assets)
        for path, digest in expected.items():
            if assets[path] != digest:
                raise ValueError(f"{name}: GLB pin mismatch {path}")
        sidecar = None
        if "part_sound" in pin:
            check_identity(f"{name} part sound", pin["part_sound"])
            path = acquire.checked_path(manifests, name + ".sound.json")
            expected_manifests.add(path.name)
            if not acquire.matches(path, pin["part_sound"]):
                raise ValueError(f"{name}: committed part sound pin mismatch")
            sidecar = (path, pin["part_sound"]["sha256"])
        kits[name] = Kit(name, archive, members, pin["world_content_sha256"], sidecar, morphs)
    inventory("kit manifests", expected_manifests, [p.name for p in manifests.iterdir()])
    return kits


def pack(source: Path, output: Path, *, compression=zipfile.ZIP_STORED):
    """Fixed metadata and stored bytes keep the fixture identical across platforms."""
    paths = {}
    for path in source.rglob("*"):
        name = path.relative_to(source).as_posix()
        if acquire.is_redirect(path):
            raise ValueError(f"unexpected link {name}")
        if path.is_dir():
            continue
        if not path.is_file() or (name != MANIFEST and not KIT_MEMBER.fullmatch(name)):
            raise ValueError(f"unexpected file {name}")
        paths[name] = path
    if MANIFEST not in paths or len(paths) < 2:
        raise ValueError("expected manifest.json and GLBs")
    with zipfile.ZipFile(output, "x") as bundle:
        for name, path in sorted(paths.items()):
            info = zipfile.ZipInfo(name)
            info.create_system = 3
            info.compress_type = compression
            info.external_attr = (stat.S_IFREG | 0o644) << 16
            with path.open("rb") as src, open_zip_member(bundle, info, "w") as dest:
                shutil.copyfileobj(src, dest)


def fixture_archive(directory):
    sys.path.insert(0, str(ROOT / "test/fixtures/world_content"))
    import make_glbs

    # The generator also writes importer-only snapshots. Pack just the reviewed
    # kit members, which the manifest names.
    generated = directory / "generated"
    make_glbs.main(generated)
    manifest = ROOT / "test/fixtures/world_content/atlas_kit.json"
    source = directory / "fixture"
    source.mkdir()
    shutil.copyfile(manifest, source / MANIFEST)
    for name in parse_json(manifest.read_bytes())["glbs"]:
        shutil.copyfile(generated / name, source / name)
    output = directory / (FIXTURE + ".zip")
    pack(source, output)
    return output


def extract(archive, destination, members):
    with zipfile.ZipFile(archive) as bundle:
        files = {}
        for info in bundle.infolist():
            name = info.orig_filename
            if name in files:
                raise ValueError(f"duplicate member {name!r}")
            mode = stat.S_IFMT(info.external_attr >> 16)
            if info.is_dir() or mode not in (0, stat.S_IFREG):
                raise ValueError(f"non-regular member {name!r}")
            files[name] = info
        inventory("ZIP members", members, files)
        # Only create paths from the reviewed list, never from an archive entry.
        for name, identity in members.items():
            info = files[name]
            if info.file_size != identity["size"]:
                raise ValueError(f"{name}: expected {identity['size']} bytes, got {info.file_size}")
            target = acquire.checked_path(destination, name)
            target.parent.mkdir(parents=True, exist_ok=True)
            try:
                with open_zip_member(bundle, info) as stream:
                    acquire.copy_verified(stream, target, identity)
            except (ValueError, zipfile.BadZipFile, RuntimeError) as error:
                raise ValueError(f"{name}: {error}") from error


def download(url, target, identity):
    request = urllib.request.Request(url, headers={"User-Agent": "Luminumbra-assets/1"})
    try:
        with urllib.request.urlopen(request, timeout=30) as stream:
            if request.type == "https" and not stream.geturl().startswith("https://"):
                raise ValueError("redirected away from HTTPS")
            acquire.copy_verified(stream, target, identity)
    except (OSError, ValueError) as error:
        raise ValueError(f"bundle {target.name}: {error}") from error


def load_library(library_args):
    if library_args:
        import matlib
        root, pin, registry = library_args
        return pin, matlib.load(root, pin, registry)[1]
    return None


def fetch(kit, root, cache, *, offline=False, archive=None, processor=None, library=None,
          library_args=None):
    # Only staged deliveries need the library during fetch. Defer opening a
    # command-line pack until the pinned manifest has established that need.
    def plant_library():
        return library if library is not None else load_library(library_args)

    key = kit.archive["sha256"]
    destination = acquire.checked_path(root, f"{kit.name}/{key}")
    cached = acquire.checked_path(cache, key + ".zip")
    shared = os.environ.get("LUMINUMBRA_DEPS_CACHE")
    layers = [cached]
    if shared:
        layers.append(acquire.checked_path(Path(shared), "parts-library/" + cached.name))

    # An explicit local candidate must pass even on a warm cache. Never write
    # back to the shared dependency snapshot.
    source = None
    if archive is None:
        source = next((path for path in layers if path.exists()), None)
        if source is None and offline:
            raise ValueError(f"offline bundle unavailable: {cached.name}")
        if source is not None and not acquire.matches(source, kit.archive):
            raise ValueError(f"corrupt cached bundle {source}")
        if source is not None and destination.exists():
            acquire.verify_install(destination, kit.members)
            validate_parts(kit, destination, processor, plant_library=plant_library)
            return destination

    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as work:
        stage = Path(work) / "kit"
        if source is not None:
            extract(source, stage, kit.members)
            validate_parts(kit, stage, processor, plant_library=plant_library)
        else:
            if archive is None and kit.name == FIXTURE:
                archive = fixture_archive(Path(work))
            url = archive.resolve().as_uri() if archive else kit.archive["url"]
            cache.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(dir=cache) as pending:
                candidate = Path(pending) / cached.name
                download(url, candidate, kit.archive)
                extract(candidate, stage, kit.members)
                validate_parts(kit, stage, processor, plant_library=plant_library)
                os.replace(candidate, cached)
        if destination.exists():
            acquire.verify_install(destination, kit.members)
        else:
            stage.rename(destination)
    return destination


TEXTURE_BYTES = ("source_bytes", "ktx2_bytes", "rgba8_bytes", "desktop_bytes")


def check_direct_textures(index, expected):
    # The sidecar and its index can agree even if a processor re-encoded the PNG.
    # Compare each material slot to the image hashed during GLB admission.
    bindings = index.get("bindings")
    if not isinstance(bindings, list):
        raise ValueError("missing direct BC bindings")
    selected = {}
    for binding in bindings:
        if (not isinstance(binding, dict) or type(binding.get("material")) is not int
                or not isinstance(binding.get("role"), str) or type(binding.get("map")) is not int
                or not 0 <= binding["map"] < len(index["maps"])):
            raise ValueError("invalid direct BC binding")
        key = binding["material"], binding["role"]
        if key in selected:
            raise ValueError("duplicate direct BC binding")
        selected[key] = index["maps"][binding["map"]]
    fields = ("image", "kind", "source_bytes", "sha256")
    for source in expected:
        row = selected.get((source["material"], source["role"]))
        if (not row or row["ktx2_bytes"] != source["source_bytes"]
                or any(row.get(field) != source[field] for field in fields)):
            raise ValueError("compiled direct BC texture differs from embedded source")


def texture_counts(output, direct=()):
    index = parse_json(Path(f"{output}.textures.json").read_bytes())
    if (not isinstance(index, dict) or index.get("schema") != "luminumbra.kit_textures.v1"
            or not isinstance(index.get("maps"), list)):
        raise ValueError("invalid kit texture index")
    totals = dict.fromkeys(TEXTURE_BYTES, 0)
    sources = set()
    for number, row in enumerate(index["maps"]):
        suffix = f".{number}.ktx2"
        if (not isinstance(row, dict) or row.get("suffix") != suffix
                or any(type(row.get(k)) is not int or row[k] < 0 for k in (*TEXTURE_BYTES, "image"))):
            raise ValueError("invalid kit texture entry")
        path = Path(f"{output}{suffix}")
        if path.stat().st_size != row["ktx2_bytes"] or file_digest(path) != row.get("sha256"):
            raise ValueError("KTX2 byte count or SHA-256 mismatch")
        for key in totals:
            if key != "source_bytes" or row["image"] not in sources:
                totals[key] += row[key]
        sources.add(row["image"])
    if direct:
        check_direct_textures(index, direct)
    return totals


def plant_files(manifest, directory, library=None, *, processor=None):
    """Validate all authored stages with the same profile as the kit reader."""
    def read(name):
        return acquire.checked_path(directory, name).read_bytes()

    return set(asset_kit.check_plant_members(manifest["parts"], read, library, [],
                                             processor=processor))


def validate_parts(kit, directory, processor, library=None, *, plant_library=None):
    # Plant stages pass the kit reader and the per-file report; each image decodes once.
    with kit_basis.shared_decodes() as decodes:
        return _validate_parts(kit, directory, processor, library, plant_library, decodes)


def _validate_parts(kit, directory, processor, library, plant_library, decodes):
    manifest = parse_json((directory / MANIFEST).read_bytes())
    parts = manifest.get("parts", [])
    plants = asset_kit.plant_members(parts)
    if plants and plant_library is not None:
        library = plant_library()
    if plants:
        # Budgets and the explicit processor go through the same reader the kit uses.
        plant_files(manifest, directory, library, processor=processor)
        decodes.next_pass()
    profiles = {}
    wind_glbs = set()
    for name in kit.members:
        if name == MANIFEST or name.endswith(".fracture.json"):
            continue
        profile = "morph" if name in kit.morphs else "kit"
        report, status = report_for_path(directory / name, profile=profile, matlib=library,
                                         processor=processor, grows=plants.get(name))
        if status:
            raise ValueError(f"{name}: {report['findings']}")
        if report.get("wind"):
            wind_glbs.add(name)
        detected = "morph" if name in kit.morphs else report["profile"]
        profiles[name] = (detected, report.get("finishes"), report.get("direct_textures"),
                          report.get("body"))
    if wind_glbs:
        validate_wind_lods(parts, wind_glbs)
    return profiles


def compile_static_lods(kit, directory, manifest, processor, work, options=()):
    """Read back every authored and generated mesh against the reviewed canonical pin."""
    subprocess.run([processor, directory, work, "--kit-manifest", kit.world_content_sha256,
                    ROOT / "data/common/physical_materials.json", *options], check=True)
    return kit_lods.readback(Path(work), manifest, kit.world_content_sha256)


def standalone_kit(manifest):
    return (manifest["schema"] == asset_kit.SCHEMA_V2
            and all(part["kind"] == "prop" or "plant_growth" in part
                    for part in manifest["parts"]))


def static_parts(manifest):
    return all(not part.get("prop", {}).get("morph") for part in manifest["parts"])


def admit(kit, directory, checker, processor, library_args=None, *, strict=False,
          renderer=None, lod_reports=None):
    manifest = parse_json((directory / MANIFEST).read_bytes())
    # Only apply the migration gate to the requested bundle. A legacy kit
    # elsewhere in the reviewed catalog must not block a strict v2 import.
    if strict:
        materials = None
        if manifest["schema"] == asset_kit.SCHEMA_V2:
            materials = asset_kit.material_ids(ROOT / "data/common/physical_materials.json")
        asset_kit.load_manifest(manifest, strict=True, materials=materials)
    library = load_library(library_args)
    options = ["--matlib", *library_args] if library_args else []
    plants = asset_kit.plant_members(manifest.get("parts", []))
    if "fracture_sidecars" in manifest or plants:
        asset_kit.load_manifest(manifest, asset_kit.read_glbs(manifest, directory),
                                asset_kit.material_ids(ROOT / "data/common/physical_materials.json"),
                                library=library, processor=processor)
    profiles = validate_parts(kit, directory, processor, library)

    compiled = None
    totals = dict.fromkeys(TEXTURE_BYTES, 0)

    def count_maps(output, direct):
        for key, count in texture_counts(output, direct).items():
            totals[key] += count

    standalone = standalone_kit(manifest)
    if standalone and not plants and kit.part_sound is not None:
        raise ValueError("prop audio comes from physical materials")
    if not standalone or kit.part_sound is not None:
        if checker is None:
            if not standalone:
                raise ValueError("Atlas admission requires --checker world_content_kit_test")
            raise ValueError("Part sounds require --checker world_content_kit_test")
        command = [checker, "--admit", directory, kit.world_content_sha256]
        if kit.part_sound is not None:
            command.extend(kit.part_sound)
        subprocess.run(command, check=True)
    if standalone:
        # Compile the prop and adult chains together against the canonical pin.
        # LOD generation needs static geometry. Morph props keep their single
        # level and go through individual compilation and readback below.
        if static_parts(manifest):
            with tempfile.TemporaryDirectory(dir=directory.parent) as work:
                # Keep the original prop-only compiler invocation. Staged bundles
                # have already joined every prop slot to the supplied library.
                compiled = compile_static_lods(kit, directory, manifest, processor, work,
                                               options if plants else ())
                if renderer is not None:
                    from kit_turntable import compare_lods
                    reports = lod_reports if lod_reports is not None else (
                        directory.parent / "lod-reports")
                    compare_lods(directory, Path(work), processor, renderer, compiled,
                                 reports / f"{kit.name}.json", plants=plants,
                                 pack=library if plants else None,
                                 library_args=library_args if plants else None)
                for levels in compiled["parts"].values():
                    for level in levels:
                        if not level["generated"]:
                            _, _, direct, _ = profiles[level["material_glb"]]
                            if direct:
                                count_maps(Path(work) / level["mesh"], direct)
            # Keep fracture GLBs and non-adult stages for individual readback.
            for part in manifest["parts"]:
                for lod in part["lods"]:
                    profiles.pop(lod["glb"], None)
        else:
            # Mixed and morph-only deliveries bypass the static LOD compiler.
            from kit_geometry import indexed_triangles, texture_edge
            measurements = {}
            for part in manifest["parts"]:
                for lod in part["lods"]:
                    name = lod["glb"]
                    if name not in measurements:
                        doc, data = parse_glb_bytes((directory / name).read_bytes(), kit=True,
                                                    processor=processor)
                        measurements[name] = indexed_triangles(doc), texture_edge(doc, data)
                    asset_kit.check_detail(part, lod["level"], *measurements[name])
    # Mixed morph bundles compile static members individually.
    tails = {lod["glb"] for part in manifest.get("parts", ()) for lod in part["lods"] if lod["level"] == 4}
    for name, (profile, finishes, direct, body) in profiles.items():
        # A fresh directory prevents both stale output and collisions between
        # identically named LODs in different producer subdirectories.
        with tempfile.TemporaryDirectory(dir=directory.parent) as work:
            output = Path(work) / ("part.lmorph" if profile == "morph" else "part.lmesh")
            context = ["--plant-manifest", directory / MANIFEST] if name in plants else []
            subprocess.run([processor, directory / name, output, "--kit", *context, *options],
                           check=True)
            try:
                if profile == "morph":
                    from kit_geometry import lmor
                    source = directory / name
                    decoded = parse_glb_bytes(source.read_bytes(), kit=True, processor=processor)
                    expected, _ = lmor(Validator(source, *decoded, "morph"))
                    if file_digest(output) != expected:
                        raise ValueError("compiled morph digest mismatch")
                    if direct:
                        count_maps(output, direct)
                    print(f"{name}: LMOR")
                    continue
                info = mesh_info(output.read_bytes())
                if info.get("body") != body:
                    raise ValueError("compiled body role or triangle chain differs from source")
                if name in tails and not 1 <= info["triangles"] <= asset_kit.LOD4_MAX_TRIANGLES:
                    raise ValueError(f"{name}: LOD4 triangle budget")
                # Library-bound parts sample shared tiles and write no texture index.
                if direct or library is None or Path(f"{output}.textures.json").exists():
                    count_maps(output, direct)
                formats = {"static": ("LMSH", "LMS3", "LMS4", "LMS5"), "skinned": ("LMS2",)}
                if name in plants:
                    formats["static"] = ("LMS6",) if plants[name] else ("LMS5",)
                if info["format"] not in formats[profile]:
                    raise ValueError("compiled mesh profile mismatch")
                for clip in output.parent.glob("*.lanim"):
                    clip_info(clip.read_bytes(), info["joint_ids"], info.get("morph"))
                if finishes is not None:
                    table = output.with_suffix(".finishes.json")
                    subprocess.run([processor, directory / name, table, "--kit", *context],
                                   check=True)
                    if parse_json(table.read_bytes()) != finishes:
                        raise ValueError("finish table differs from validated materials")
            except (OSError, ValueError) as error:
                raise ValueError(f"{name}: compiled readback failed: {error}") from error
            print(f"{name}: {info['format']}, vertices={info['vertices']}, triangles={info['triangles']}")
    print("Kit textures", *[f"{key}={value}" for key, value in totals.items()],
          f"saved_bytes={totals['source_bytes'] - totals['ktx2_bytes']}",
          f"saved_vram_bytes={totals['rgba8_bytes'] - totals['desktop_bytes']}")
    return compiled


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    package = commands.add_parser("pack", help="create a deterministic release ZIP without writing pins")
    package.add_argument("source", type=Path, help="directory of manifest.json and GLBs")
    package.add_argument("output", type=Path)
    for action in ("fetch", "admit"):
        command = commands.add_parser(action)
        command.add_argument("bundle", nargs="?", help="versioned bundle name (default: all)")
        command.add_argument("--root", type=Path, default=ROOT / "build/parts-library")
        command.add_argument("--cache", type=Path, default=ROOT / ".asset-cache")
        command.add_argument("--archive", type=Path, help="verify a local ZIP even on cache hits")
        command.add_argument("--offline", action="store_true")
        command.add_argument("--matlib", nargs=3, metavar=("DIR", "SHA256", "REGISTRY"))
        if action == "admit":
            command.add_argument("--strict", action="store_true", help="reject small species groups")
            command.add_argument("--checker", type=Path,
                                 help="world_content_kit_test, required for Atlas or part sounds")
            command.add_argument("--renderer", type=Path, help="gate static LOD chains with kit_turntable")
            command.add_argument("--lod-reports", type=Path, help="directory for LOD visual reports")
        command.add_argument("--processor", type=Path, required=action == "admit", help="asset_processor binary")
    args = parser.parse_args()
    if args.action == "admit" and args.lod_reports and not args.renderer:
        parser.error("--lod-reports requires --renderer")
    if args.action == "pack":
        pack(args.source, args.output)
        print(f"{args.output.name} {args.output.stat().st_size} {file_digest(args.output)}")
        return
    kits = catalog()
    if args.archive and not args.bundle:
        parser.error("--archive requires one bundle name")
    if args.bundle and args.bundle not in kits:
        parser.error(f"unknown bundle {args.bundle}")
    for name in ([args.bundle] if args.bundle else kits):
        kit = kits[name]
        directory = fetch(kit, args.root, args.cache, offline=args.offline, archive=args.archive,
                          processor=args.processor, library_args=args.matlib)
        print(f"Verified {name} at {directory}", flush=True)
        if args.action == "admit":
            compiled = admit(kit, directory, args.checker, args.processor, args.matlib,
                             strict=args.strict, renderer=args.renderer, lod_reports=args.lod_reports)
            if compiled is not None:
                print(json.dumps(compiled, sort_keys=True, separators=(",", ":")))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, KeyError, TypeError, zipfile.BadZipFile, subprocess.CalledProcessError) as error:
        sys.exit(f"Parts library refused: {error}")
