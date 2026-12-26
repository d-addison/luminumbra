#!/usr/bin/env python3
"""Offline kit admission. Run --bundle lum-kit-check.pyz to make one pinnable file."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import io
import json
from pathlib import Path
import re
import stat
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

if __package__ in (None, "") and not hasattr(globals().get("__loader__"), "archive"):
    here = Path(__file__).resolve().parent
    sys.path[:0] = [str(here), str(here.parent / "assets")]

from kit_contract import (
    MIB,
    SHA,
    Refusal,
    biome_join,
    canonical,
    digest,
    fields,
    identifier,
    integer,
    manifest,
    parse,
    require,
    variant_warnings,
)
from kit_geometry import preflight, readback, sdk_piece, texture_edge, validate_piece
import asset_kit
import matlib
import prop_rig

VERSION = "0.2.0"
MODULES = ("kit_check.py", "kit_contract.py", "kit_geometry.py", "prop_rig.py", "validate_glb.py",
           "kit_finish.py", "kit_finish.json")
ASSET_MODULES = ("asset_kit.py", "physical_materials.py", "matlib.py", "cover_surface.py")
MANIFESTS = ("asset_kit.v1", "asset_kit.v2", "prop_rig.v1")
SIDECARS = ("receipt.json", "materials.json", "variation_sets.json")
PROFILES = ("auto", *MANIFESTS, "ordinary", "rigid", "skinned", "static_morph")
CHECKS = (
    "asset_kit.v1.fields_ids_sounds_lods",
    "asset_kit.v2.vegetation_variants",
    "kit.variety",
    "biome_content.v1.ordered_join",
    "inventory.sha256",
    "parts_set.v1.zip_limits",
    "release.manifest_exporter_receipt_licence_pins",
    "glb.embedded_indexed_triangles",
    "glb.extensions_images_accessors",
    "glb.skin_lanes_ancestors_animation_targets",
    "piece.node_local_draws_bounds",
    "static_morph.lmor_v1_defaults_endpoints",
    "asset_kit.v2.prop_fields_lods",
    "prop.detail_role_tier_triangles_textures",
    "prop_rig.v1.four_lods",
    "rig.pivots_sockets_basis",
    "rig.mass_shares_proxy_caps",
    "rig.joints_couplings_line_records",
    "rig.material_id_mask_source",
    "rig.sampled_contact_feedback_48000",
    "rig.si_micro_units",
    "rig.morph_order_recipes",
)
MEMBER = re.compile(r"(?:[a-z0-9][a-z0-9_.-]{0,63}/){0,7}[a-z][a-z0-9_]{0,63}\.(?:glb|json|zip|fracture\.json)")


def sources():
    archive = getattr(globals().get("__loader__"), "archive", None)
    if archive:
        with zipfile.ZipFile(archive) as bundle:
            return {name: bundle.read("__main__.py" if name == MODULES[0] else name)
                    for name in MODULES + ASSET_MODULES}
    files = {name: Path(__file__).with_name(name).read_bytes() for name in MODULES}
    assets = Path(__file__).resolve().parents[1] / "assets"
    files.update({name: (assets / name).read_bytes() for name in ASSET_MODULES})
    return files


def package(files):
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as archive:
        for name, data in files.items():
            info = zipfile.ZipInfo("__main__.py" if name == MODULES[0] else name)
            info.create_system = 3
            info.external_attr = 0o100644 << 16
            archive.writestr(info, data)
    return out.getvalue()


def load_file(path, limit):
    require(not path.is_symlink() and path.is_file(), "file.invalid")
    require(path.stat().st_size <= limit, "file.limit")
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    require(len(data) <= limit, "file.limit")
    return data


def member(name):
    require(isinstance(name, str) and len(name) <= 255 and MEMBER.fullmatch(name), "file.path")


def directory(root):
    files = {}
    pending = [root]
    while pending:
        for path in pending.pop().iterdir():
            name = path.relative_to(root).as_posix()
            require(not path.is_symlink(), "file.symlink")
            if path.is_dir():
                member(name + "/a.glb")
                pending.append(path)
            else:
                member(name)
                require(path.is_file() and path.stat().st_nlink == 1, "file.alias")
                files[name] = path
                require(len(files) <= 4096, "file.count")
    return files


def unpack(files, root, raw):
    index = parse(raw)
    fields(index, "schema kit_id version manifest manifest_sha256 archives", "set.fields")
    require(
        index["schema"] == "luminumbra.parts_set.v1"
        and re.fullmatch(r"(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}", index["version"]),
        "set.schema",
    )
    identifier(index["kit_id"])
    archives = index["archives"]
    require(isinstance(archives, list) and 1 <= len(archives) <= 8, "set.count")
    claimed = {"parts_set.json"}
    result = {}
    for shard in archives:
        fields(shard, "path bytes expanded_bytes sha256", "set.fields")
        key = shard["path"]
        member(key)
        require(key.endswith(".zip") and key in files and key not in claimed, "set.shard")
        claimed.add(key)
        require(
            integer(shard["bytes"], 1, 512 * MIB) and integer(shard["expanded_bytes"], 1, 512 * MIB),
            "set.limit",
            path=key,
        )
        data = load_file(files[key], 512 * MIB)
        require(len(data) == shard["bytes"] and digest(data) == shard["sha256"], "set.digest", path=key)
        expanded = 0
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            for info in archive.infolist():
                name = info.orig_filename
                member(name)
                require(
                    name == info.filename
                    and not name.endswith(".zip")
                    and name not in result
                    and stat.S_IFMT(info.external_attr >> 16) in (0, stat.S_IFREG)
                    and not info.flag_bits & 1
                    and info.compress_type in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED),
                    "set.member",
                )
                expanded += info.file_size
                require(
                    len(result) < 4096
                    and expanded <= shard["expanded_bytes"]
                    and info.file_size <= (256 * MIB if name.endswith(".glb") else MIB),
                    "set.limit",
                )
                # Stage exclusively by ordinal. Never extract an archive-supplied path.
                target = root / str(len(result))
                # The member size was bounded above, and read() verifies the CRC.
                target.write_bytes(archive.read(info))
                require(target.stat().st_size == info.file_size, "set.member")
                result[name] = target
        require(expanded == shard["expanded_bytes"], "set.limit", path=key)
    require(files.keys() == claimed, "set.inventory")
    return result, index


def native_load(executable, kind, data):
    # Only the operator can select this binary. Members are never executable.
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "member"
        path.write_bytes(data)
        result = subprocess.run([executable, kind, str(path)], capture_output=True, check=False)
    if result.returncode not in (0, 1):
        raise OSError("engine loader unavailable")
    try:
        record = json.loads(result.stdout)
        if result.returncode == 1:
            raise Refusal(record["rule_id"], **record["location"])
        if record["sha256"] != digest(data):
            raise OSError("engine read different bytes")
        return record["record"]
    except (KeyError, json.JSONDecodeError) as error:
        raise OSError("invalid engine response") from error


def piece(data, profile, native, *, detail=False, library=None, slots=None, grows=None):
    doc, binary = preflight(data)
    morph = profile == "static_morph"
    rows = doc.get("materials", [])
    if matlib.references(rows):
        require(library and slots is not None, "matlib.required")
        require(
            not morph and all(isinstance(row, dict) and "extensions" not in row for row in rows)
            and not doc.get("textures"),
            "matlib.profile",
        )
        slots.extend(rows)
    else:
        library = None
    if native:
        if library:
            validate_piece(doc, binary, morph, library, grows)
        record = native_load(native, "static_morph" if morph else "ordinary", data)
    else:
        record = sdk_piece(doc, binary, morph, library, grows)
    result = readback(record, profile)
    if detail and doc.get("images"):
        result["texture_edge"] = texture_edge(doc, binary)
    return result


def review(files, entry, hashes, index_hash, pins_path):
    require("receipt.json" in files, "release.receipt")
    raw = load_file(files["receipt.json"], MIB)
    receipt = parse(raw)
    fields(receipt, "schema exporter_build licence files", "release.receipt")
    require(
        receipt["schema"] == "luminumbra.prop_receipt.v1" and receipt["files"] == hashes, "release.receipt"
    )
    require(
        isinstance(receipt["exporter_build"], str)
        and SHA.fullmatch(receipt["exporter_build"])
        and receipt["licence"] == "MIT",
        "release.receipt",
    )
    hashes["receipt.json"] = digest(raw)
    if pins_path is None:
        return
    pins = parse(load_file(pins_path, MIB))
    fields(
        pins,
        "schema manifest_sha256 set_sha256 receipt_sha256 exporter_build licence_reviewed",
        "release.pins",
    )
    require(
        pins["schema"] == "luminumbra.kit_pins.v1" and pins["manifest_sha256"] == hashes[entry],
        "release.manifest",
    )
    require(pins["set_sha256"] == index_hash, "release.set")
    require(pins["licence_reviewed"] is True and receipt["licence"] == "MIT", "release.licence")
    require(pins["exporter_build"] == receipt["exporter_build"], "release.exporter")
    require(pins["receipt_sha256"] == hashes["receipt.json"], "release.receipt")


@contextmanager
def location(**where):
    try:
        yield
    except Refusal as error:
        error.where = {**where, **error.where}
        raise
    except (
        KeyError,
        IndexError,
        TypeError,
        ValueError,
        AttributeError,
        OverflowError,
        RecursionError,
        struct.error,
    ):
        raise Refusal(
            "glb.invalid" if where.get("path", "").endswith(".glb") else "json.invalid", **where
        ) from None


def admit(args, tmp, warnings, advisories):
    source = args.input
    admission = getattr(args, "admission", "mod")
    if not source.exists() or (args.pins is not None and not args.pins.exists()):
        raise OSError("missing input")
    require(not source.is_symlink(), "file.symlink")
    if source.suffix == ".glb" and source.is_file():
        require(
            args.mode == "candidate"
            and admission == "mod"
            and not args.world
            and args.profile not in MANIFESTS,
            "input.profile",
        )
        with location(path=source.name):
            data = load_file(source, 256 * MIB)
            result = piece(data, "ordinary" if args.profile == "auto" else args.profile, args.native)
            return {"assets": {source.name: result}}, {source.name: digest(data)}
    files = directory(source if source.is_dir() else source.parent)
    index = index_hash = None
    if "parts_set.json" in files:
        with location(path="parts_set.json"):
            raw = load_file(files["parts_set.json"], MIB)
            index_hash = digest(raw)
            files, index = unpack(files, tmp, raw)
            entry = index["manifest"]
            member(entry)
    elif source.is_dir():
        candidates = [
            name
            for name in files
            if name.endswith(".json") and not name.endswith(".fracture.json")
            and name not in SIDECARS
        ]
        require(len(candidates) == 1, "input.manifest")
        entry = candidates[0]
    else:
        entry = source.name
    require(
        entry in files
        and entry.endswith(".json")
        and not entry.endswith(".fracture.json")
        and entry not in (*SIDECARS, "parts_set.json"),
        "input.manifest",
    )
    with location(path=entry):
        raw = load_file(files[entry], MIB)
        hashes = {entry: digest(raw)}
        if index:
            require(index["manifest_sha256"] == hashes[entry], "set.manifest")
        parsed = parse(raw)
        schema = parsed.get("schema")
        rig = schema == "luminumbra.prop_rig.v1"
        v2 = schema == asset_kit.SCHEMA_V2
        require(v2 or rig or schema == asset_kit.SCHEMA_V1, "kit.schema")
        require(args.profile in ("auto", schema.removeprefix("luminumbra.")), "input.profile")
    materials = None
    if (rig or v2) and "materials.json" in files:
        with location(path="materials.json"):
            material_bytes = load_file(files["materials.json"], MIB)
            hashes["materials.json"] = digest(material_bytes)
            ids = parse(material_bytes)
            require(isinstance(ids, list) and len(set(map(identifier, ids))) == len(ids), "material.ids")
            materials = set(ids)
    with location(path=entry):
        if args.native:
            # Preserve the SDK's structured location for invalid species before native parsing.
            if v2 and isinstance(parsed.get("parts"), list) and all(
                isinstance(part, dict) and isinstance(part.get("id"), str) and "kind" in part
                for part in parsed["parts"]
            ):
                variant_warnings(parsed)
            doc = native_load(args.native, "rig" if rig else "manifest", raw)
        else:
            doc = parsed if rig or v2 else manifest(parsed)
        if not rig:
            try:
                summary = asset_kit.load_manifest(doc, materials=materials, warning_sink=warnings,
                                                  strict=getattr(args, "strict", False))
            except asset_kit.KitError as error:
                if isinstance(error.__cause__, Refusal):
                    raise error.__cause__ from None
                raise Refusal(str(error)) from None
            require(admission == "mod" or summary["bundle"]["count"] == 1, "kit.incomplete")
        if index:
            require(doc["kit_id"] == index["kit_id"], "set.manifest")
        jobs = prop_rig.profiles(doc) if rig else dict.fromkeys(doc["glbs"], "ordinary")
        props = [part for part in doc["parts"] if part["kind"] == "prop"] if v2 else []
        for part in props:
            if part["prop"].get("morph"):
                for lod in part["lods"]:
                    jobs[lod["glb"]] = "static_morph"
        sidecars = doc.get("fracture_sidecars", {}) if v2 else {}
        expected = {entry, *jobs, *sidecars}
        if not rig and "variation_sets.json" in files:
            expected.add("variation_sets.json")
            sidecar = load_file(files["variation_sets.json"], MIB)
            hashes["variation_sets.json"] = digest(sidecar)
        if rig or props:
            expected.add("materials.json")
        if "receipt.json" in files:
            expected.add("receipt.json")
        missing = sorted(expected - files.keys())
        if missing:
            raise Refusal("file.missing", path=missing[0])
        require(expected == files.keys(), "file.unclaimed")
    hashes.update(doc["glbs"])
    for name, pin in sorted(sidecars.items()):
        with location(path=name):
            data = load_file(files[name], asset_kit.MAX_FRACTURE_BYTES)
            glb = name.removesuffix(".fracture.json") + ".glb"
            try:
                asset_kit.check_fracture_bytes(name, data, pin, hashes[glb])
            except asset_kit.KitError as error:
                raise Refusal(str(error)) from None
            hashes[name] = pin
    require(args.mode != "release" or args.pins is not None, "release.pins")
    if args.mode == "release" or "receipt.json" in files:
        with location(path="receipt.json"):
            review(files, entry, hashes, index_hash, args.pins)
    if index:
        hashes["parts_set.json"] = index_hash
    library = None
    if getattr(args, "matlib", None):
        directory_path, pin, registry = args.matlib
        try:
            library = pin, matlib.load(directory_path, pin, registry)[1]
        except (ValueError, RecursionError) as error:
            raise Refusal(str(error)) from None
    assets = {}
    slots = {}
    total = 0
    plants = {}
    if v2:
        for part in doc["parts"]:
            if "plant_growth" in part:
                for name, _ in asset_kit.part_files(part):
                    plants[name] = part["plant_growth"]["grows"]

    def read_member(path):
        nonlocal total
        with location(path=path):
            data = load_file(files[path], 256 * MIB)
            if path not in assets:
                total += len(data)
                require(total <= 4096 * MIB, "set.limit")
            require(digest(data) == hashes[path], "file.digest")
            if path not in assets:
                slots[path] = []
                assets[path] = piece(data, jobs[path], args.native, detail=rig or v2,
                                     library=library if not rig else None, slots=slots[path],
                                     grows=plants.get(path))
            return data

    if plants:
        try:
            asset_kit.check_plant_members(doc["parts"], read_member, library, advisories)
        except asset_kit.KitError as error:
            raise Refusal(str(error)) from None
    for path in sorted(jobs.keys() - assets.keys()):
        read_member(path)
    if v2:
        for part in doc["parts"]:
            for lod in part["lods"]:
                asset = assets[lod["glb"]]
                try:
                    asset_kit.check_detail(part, lod["level"], asset["triangles"], asset.get("texture_edge", 0))
                except asset_kit.KitError as error:
                    raise Refusal(str(error), path=lod["glb"]) from None
    result = {"manifest": doc, "assets": assets}
    if not rig:
        try:
            counts = asset_kit.library_usage(doc["parts"], slots, library)
        except asset_kit.KitError as error:
            raise Refusal(str(error)) from None
        warnings.extend(asset_kit.material_warnings(counts))
        if "variation_sets.json" in files:
            try:
                asset_kit.load_variation_sets(
                    summary, sidecar.decode("utf-8"), warning_sink=warnings
                )
            except ValueError as error:
                raise Refusal(
                    "kit.variations", path="variation_sets.json", reason=str(error)
                ) from None
            result["variation_sets_sha256"] = hashes["variation_sets.json"]
    if args.world:
        atlas, bindings, expected = args.world
        with location(path=entry):
            require(not rig and not v2, "input.profile")
            result["world"] = biome_join(
                doc, parse(load_file(Path(atlas), MIB)), parse(load_file(Path(bindings), MIB)), expected
            )
    if rig:
        with location(path=entry, part=doc["part_id"]):
            result["rig"] = prop_rig.validate(doc, assets, materials.__contains__)
            result["manifest"] = prop_rig.projection(doc)
    return result, hashes


def run(args):
    files = sources()
    capabilities = {
        "version": VERSION,
        "profiles": PROFILES[1:],
        "checks": CHECKS,
        "visual_qualification": False,
        "bundle_sha256": digest(package(files)),
        "dependencies": {name: digest(data) for name, data in files.items()},
    }
    if args.capabilities:
        return 0, capabilities
    report = {
        "schema": "luminumbra.kit_check.v1",
        "checker": capabilities,
        "mode": args.mode,
        "admission": getattr(args, "admission", "mod"),
        "reviewed": False,
        "findings": [],
    }
    try:
        warnings, advisories = [], []
        with tempfile.TemporaryDirectory() as tmp:
            normalized, hashes = admit(args, Path(tmp), warnings, advisories)
        if warnings and getattr(args, "admission", "mod") != "mod":
            report["findings"] = [{"rule_id": "kit.variety", "location": {"reason": message}}
                                  for message in warnings]
            return 1, report
        if warnings or advisories:
            report["warnings"] = warnings + advisories
        report.update(
            reviewed=args.mode == "release",
            files=hashes,
            normalized=normalized,
            output_sha256=digest(canonical(normalized)),
            counts={"members": len(hashes), "glbs": len(normalized["assets"])},
        )
        return 0, report
    except Refusal as error:
        report["findings"].append({"rule_id": error.rule, "location": error.where})
    except (zipfile.BadZipFile, NotImplementedError, EOFError, zlib.error):
        report["findings"].append({"rule_id": "set.archive", "location": {}})
    except (OSError, MemoryError):
        report["findings"].append({"rule_id": "tool.io", "location": {}})
        return 2, report
    return 1, report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version=VERSION)
    parser.add_argument("--capabilities", action="store_true")
    parser.add_argument("--bundle", type=Path)
    parser.add_argument("--input", type=Path, nargs="+", action="extend")
    parser.add_argument("--admission", choices=asset_kit.ADMISSIONS, default="mod")
    parser.add_argument("--matlib", nargs=3, metavar=("DIR", "SHA256", "REGISTRY"))
    parser.add_argument("--mode", choices=("candidate", "release"), default="candidate")
    parser.add_argument("--profile", choices=PROFILES, default="auto")
    parser.add_argument("--strict", action="store_true", help="reject undersized species groups")
    parser.add_argument("--offline", action="store_true", help="always offline")
    parser.add_argument("--native", type=Path, help="trusted engine member loader for engine admission")
    parser.add_argument(
        "--world",
        nargs=3,
        metavar=("BIOMES", "BINDINGS", "SHA256"),
        help="check the ordered world projection against an independent pin",
    )
    parser.add_argument("--pins", type=Path)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    if not (args.capabilities or args.bundle or args.input):
        parser.error("expected --input, --bundle or --capabilities")
    if args.pins and args.mode != "release":
        parser.error("--pins requires --mode release")
    try:
        if args.bundle:
            args.bundle.write_bytes(package(sources()))
            return 0
        inputs = args.input or [None]
        if len(inputs) > 1:
            if args.admission != "official-server-list" or args.capabilities:
                parser.error("multiple inputs require --admission official-server-list")
            reports = []
            code = 0
            for source in inputs:
                args.input = source
                status, record = run(args)
                reports.append(record)
                code = max(code, status)
            report = {"admission": args.admission, "kits": reports}
        else:
            args.input = inputs[0]
            code, report = run(args)
        data = canonical(report) + b"\n"
        if args.report:
            args.report.write_bytes(data)
        else:
            sys.stdout.buffer.write(data)
        return code
    except OSError:
        return 2


if __name__ == "__main__":
    sys.exit(main())
