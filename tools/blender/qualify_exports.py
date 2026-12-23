#!/usr/bin/env python3
"""Qualify the producer exports and publish VERDICT.json and QUALIFICATION.md in out/.

Only the Blender versions in QUALIFIED_VERSIONS are qualified. Each asset is exported
twice per version and the two runs must repeat. Cross-version parity is checked only
when two or more versions are qualified, and is "not applicable" otherwise.
"""

from __future__ import annotations

import argparse
import json
from collections import Counter
from decimal import Decimal
from pathlib import Path, PurePosixPath
import struct
import sys
import tempfile

from authoring.service.luminumbra_author.contracts import (
    MAX_DOCUMENT, MAX_OUTPUT, Refusal, atomic_json, canonical, digest, parse_json,
    path_is_link, read_bounded, read_json,
)
from authoring.service.luminumbra_author.file_io import safe_path
from authoring.service.luminumbra_author.meshgen_registry import validate_schema
from check_export_parity import ASSETS, differences
from export_compiled import check_placements, compile_lod0
from export_readback import lod_skin, mesh_summary, readback
from export_receipt import load_receipt
from validate_glb import Validator, parse_glb_bytes, report_for_validator

RUNS = ("run1", "run2")
# The single place that names the qualified Blender versions. Blender 5.2.4 is recorded as
# not qualified, so there is no second version to compare against.
QUALIFIED_VERSIONS = ("5.2.5",)
# Pinned build and exporter per version. A version without a pin is held to the profile of
# its first run, so every run of that version still has to agree.
PINNED_PROFILES = {"5.2.5": {"build_hash": "5f2fd03c4701", "exporter_id": "blender.gltf.5.2.42"}}
# Producer notes next to MANIFEST.json are tolerated, never read and never trusted. Any
# other top-level file must be listed in MANIFEST.json outputs, which verifies its bytes.
PRODUCER_NOTES = ("COVER.md",)
# The checker's own reports, replaced on every attempt. STATUS.md belongs to the producer.
CHECKER_REPORTS = ("VERDICT.json", "QUALIFICATION.md")
SETTINGS_FILE = "gltf_settings.json"
RUN_FILES = ("receipt.json", "blender.json", "export.log")
MANIFEST_SCHEMA = read_json(Path(__file__).with_name("export_manifest.v1.schema.json"))
del MANIFEST_SCHEMA["$schema"]
SOCKET_METRES = Decimal("0.001")
TRS_TOLERANCE = Decimal("0.000001")
DATA_ERRORS = (OSError, ValueError, TypeError, KeyError, IndexError, AttributeError,
               ArithmeticError, RecursionError, struct.error)


def inventory(directory, expected, optional=()):
    """Check one level at a time. Never recurse down producer-supplied links."""
    actual = {entry.name for entry in directory.iterdir()}
    for name in sorted(expected - actual):
        yield f"missing {name}"
    for name in sorted(actual - expected - set(optional)):
        yield f"unlisted {name}"
    for name in sorted(actual & (expected | set(optional))):
        if path_is_link(directory / name):
            yield f"unsupported link {name}"


def load_manifest(root, report):
    try:
        raw = read_bounded(root / "MANIFEST.json", MAX_DOCUMENT)
        report["manifest_sha256"] = digest(raw)
        return validate_schema(parse_json(raw), MANIFEST_SCHEMA)
    except Refusal as error:
        report["errors"].append(f"MANIFEST.json {error.finding['field']}: {error}")
    except DATA_ERRORS as error:
        report["errors"].append(f"MANIFEST.json: {error}")
    return None


def listed_by_path(rows, name, errors):
    listed = {}
    for row in rows:
        if row["path"] in listed:
            errors.append(f"MANIFEST.json {name}: duplicate {row['path']}")
        if ".." in PurePosixPath(row["path"]).parts or "." in PurePosixPath(row["path"]).parts:
            errors.append(f"MANIFEST.json {name}: expected relative path, got {row['path']!r}")
        listed[row["path"]] = row
    return listed


def check_manifest_outputs(root, manifest, files, broken, errors):
    """Every delivered file is listed with its exact bytes. Returns top-level listed names."""
    listed = listed_by_path(manifest["outputs"], "outputs", errors)
    top = {path for path in listed if "/" not in path}
    for path in sorted(files - listed.keys()):
        errors.append(f"MANIFEST.json outputs: {path} is not listed")
    for path, row in sorted(listed.items()):
        known = path in files or (path in top and path != "MANIFEST.json")
        if not known:
            if not any(path.startswith(prefix + "/") for prefix in broken):
                errors.append(f"MANIFEST.json outputs: unexpected {path}")
            continue
        target = root / path
        try:
            if not target.is_file() or path_is_link(target):
                continue  # The inventory already reported it.
            data = read_bounded(target, MAX_OUTPUT)
        except DATA_ERRORS as error:
            errors.append(f"MANIFEST.json outputs: {path}: {error}")
            continue
        measured = {"path": path, "bytes": len(data), "sha256": digest(data)}
        errors.extend(differences(measured, row, f"MANIFEST.json outputs {path}"))
    return top


def validator_result(name, row):
    """The producer's recorded validate_glb outcome must describe a clean file."""
    try:
        result = parse_json(row["output"].encode("utf-8"))
        clean = result["valid"] is True and result["findings"] == [] and result["path"] == name
    except (Refusal, *DATA_ERRORS):
        clean = False
    if row["exit_code"] == 0 and not clean:
        yield f"{name}: exit code 0 without a clean validate_glb result"


def check_manifest_runs(manifest, receipts, versions, errors):
    wanted = {f"{v}/{a}/{r}" for v in versions for a in ASSETS for r in RUNS}
    runs = {}
    for row in manifest["runs"]:
        if row["path"] in runs:
            errors.append(f"MANIFEST.json runs: duplicate {row['path']}")
        runs[row["path"]] = row
    for path in sorted(wanted - runs.keys()):
        errors.append(f"MANIFEST.json runs: {path} missing")
    for path in sorted(runs.keys() - wanted):
        errors.append(f"MANIFEST.json runs: {path} unexpected")
    for version in versions:
        profile = {k: r["blender"][k] for r in receipts.values() if r["blender"]["version"] == version
                   for k in ("version", "build_hash", "build_date")}
        if version not in manifest["builds"]:
            errors.append(f"MANIFEST.json builds: {version} missing")
        elif profile:
            errors.extend(differences(profile, manifest["builds"][version], f"MANIFEST.json builds.{version}"))
    for version in sorted(manifest["builds"].keys() - set(versions)):
        errors.append(f"MANIFEST.json builds: {version} is not qualified")
    inputs = listed_by_path(manifest["inputs"], "inputs", errors)
    for key, receipt in sorted(receipts.items()):
        name = f"MANIFEST.json runs {key}"
        for row in receipt["inputs"]:
            if inputs.get(row["path"]) != row:
                errors.append(f"MANIFEST.json inputs: {key} input {row['path']} differs from the receipt")
        errors.extend(differences(receipt["launcher"], manifest["launcher"], "MANIFEST.json launcher"))
        if key not in runs:
            continue
        run = runs[key]
        errors.extend(differences(receipt["blender"], run["blender"], f"{name}.blender"))
        errors.extend(differences(receipt["launcher"], run["launcher"], f"{name}.launcher"))
        errors.extend(differences(0, run["export_exit_code"], f"{name}.export_exit_code"))
        names = {row["path"] for row in receipt["outputs"]}
        errors.extend(differences(sorted(names), sorted(run["validate_glb"]), f"{name}.validate_glb files"))
        for file, row in sorted(run["validate_glb"].items()):
            errors.extend(differences(receipt["validate_glb"]["exit_code"], row["exit_code"],
                                      f"{name}.validate_glb.{file}.exit_code"))
            errors.extend(f"{name}.validate_glb.{issue}" for issue in validator_result(file, row))


def provenance(receipt, version, asset, profiles, pins):
    blender, exporter = receipt["blender"], receipt["exporter"]
    profile = {"build_hash": blender["build_hash"], "build_date": blender["build_date"],
               "exporter_id": exporter["id"]}
    if version not in profiles:
        profiles[version] = {**profile, **pins.get(version, {})}
    yield from differences(profiles[version], profile, "profile")
    for field, expected in (("asset", asset), ("units", "meters"), ("up_axis", "+Y"),
                            ("forward_axis", "-Z")):
        yield from differences(expected, receipt[field], field)
    yield from differences(version, blender["version"], "blender.version")
    # The producer hashes its settings file, so bind the receipt to that listed input.
    pinned = {row["sha256"] for row in receipt["inputs"] if PurePosixPath(row["path"]).name == SETTINGS_FILE}
    if exporter["settings_sha256"] not in pinned:
        yield f"exporter.settings_sha256: expected the sha256 of an input named {SETTINGS_FILE}"
    yield from differences(0, receipt["launcher"]["exit_code"], "launcher.exit_code")
    for row in receipt["inputs"]:
        path = PurePosixPath(row["path"])
        if (path.is_absolute() or not path.parts or ".." in path.parts or str(path) != row["path"]
                or any(c in row["path"] for c in ("\\", ":", "\0"))):
            yield f"inputs: expected relative path, got {row['path']!r}"
    if asset == "rig" and (not receipt["skin"] or not receipt["clips"]):
        yield "rig must exercise skin and clips"


def normalize(receipt):
    """Index unordered identities once, retaining array order inside hashed streams."""
    for field, key in (("inputs", "path"), ("outputs", "path"), ("nodes", "name"),
                       ("sockets", "name"), ("lods", "level"), ("clips", "name")):
        if receipt[field] is not None:
            receipt[field].sort(key=lambda row: row[key])
    for field in ("materials", "sound_ids"):
        receipt[field].sort()


def transform_differences(left, right, field, parity):
    a, b = ({row["name"]: row for row in receipt[field]} for receipt in (left, right))
    for name in sorted(a.keys() ^ b.keys()):
        yield f"{field}.{name}: {'missing' if name in a else 'unexpected'}"
    for name in sorted(a.keys() & b.keys()):
        for key, value in a[name].items():
            other = b[name][key]
            if key in ("translation", "rotation", "scale"):
                # Subtract decimal receipt values so 0.751 - 0.75 is exactly 1 mm.
                pairs = [(Decimal(str(x)), Decimal(str(y))) for x, y in zip(value, other)]
                if key == "translation" and parity:
                    same = sum((x - y) ** 2 for x, y in pairs) <= SOCKET_METRES ** 2
                else:
                    # q and -q describe the same orientation.
                    signs = (1, -1) if key == "rotation" else (1,)
                    same = any(all(abs(x - sign * y) <= TRS_TOLERANCE for x, y in pairs)
                               for sign in signs)
            else:
                same = value == other
            if not same:
                yield f"{field}.{name}.{key}: expected {value}, got {other}"


def semantic_differences(left, right, *, parity):
    fields = ("asset_id", "inputs", "units", "up_axis", "forward_axis", "materials",
              "sound_ids", "lods", "skin", "clips")
    if not parity:
        fields += ("exporter", "launcher")
        yield from transform_differences(left, right, "nodes", False)
    for field in fields:
        yield from differences(left[field], right[field], field)
    yield from transform_differences(left, right, "sockets", parity)


def compare_runs(receipts, versions, report):
    for asset in ASSETS:
        for version in versions:
            key = f"{version}/{asset}"
            a, b = (receipts.get(f"{key}/{run}") for run in RUNS)
            result = "incomplete"
            if a and b:
                issues = list(semantic_differences(a, b, parity=False))
                report["errors"].extend(f"{key} repeatability: {issue}" for issue in issues)
                # Classify the files we measured, even when their receipt is wrong.
                measured = [report["runs"][f"{key}/{run}"]["outputs"] for run in RUNS]
                if issues:
                    result = "failed"
                elif all(len(rows) == len(r["outputs"]) for rows, r in zip(measured, (a, b))):
                    result = "byte-identical" if measured[0] == measured[1] else "semantic"
            report["repeatability"][key] = result
    if len(versions) < 2:
        report["parity"] = f"not applicable: one qualified Blender version ({', '.join(versions)})"
        return
    for version in versions[1:]:
        for asset in ASSETS:
            for run in RUNS:
                key = f"{version}/{asset}/{run}"
                a, b = (receipts.get(f"{v}/{asset}/{run}") for v in (versions[0], version))
                if not a or not b:
                    report["parity"][key] = "incomplete"
                    continue
                issues = list(semantic_differences(a, b, parity=True))
                report["errors"].extend(f"{key} parity vs {versions[0]}: {issue}" for issue in issues)
                report["parity"][key] = "failed" if issues else "semantic"


def check_glb(path, output, lod, receipt, run, processor, root, errors, compiled_cache=None):
    data = read_bounded(path, MAX_OUTPUT)
    measured = {"path": path.name, "bytes": len(data), "sha256": digest(data)}
    run["outputs"].append(measured)
    errors.extend(differences(measured, output, "output"))
    try:
        doc, binary = parse_glb_bytes(data, json_loader=parse_json)
        validator = Validator(path, doc, binary)
        result, code = report_for_validator(validator)
    except DATA_ERRORS as error:
        code, result = 1, None
        errors.append(f"invalid GLB: {error}")
    measured["validate_glb_exit_code"] = code
    errors.extend(differences(code, receipt["validate_glb"]["exit_code"], "validate_glb.exit_code"))
    if code:
        if result:
            first = result["findings"][0]
            errors.append(f"validate_glb: {first['rule_id']}: {first['message']}")
        return

    parents, world = check_placements(doc, receipt)
    instances = Counter(node["mesh"] for node in doc["nodes"] if "mesh" in node)
    summary, _ = mesh_summary(validator, instances=instances)
    measured["triangles"] = summary.pop("triangles")
    if lod:
        errors.extend(differences(measured["triangles"], lod["triangles"],
                                  f"lods[{lod['level']}].triangles"))
    summary["materials"].sort()
    if summary["clips"]:
        summary["clips"].sort(key=lambda row: row["name"])
    for field, value in summary.items():
        claim = receipt[field]
        if field == "skin":
            # One weights digest per LOD, matched to this LOD's GLB by level.
            claim = lod_skin(claim, lod["level"] if lod else None)
        errors.extend(differences(value, claim, field, read_glb=True))
    if lod and lod["level"] == 0:
        if compiled_cache is not None:
            run["compiled"] = compile_lod0(
                root, processor, data, validator, receipt, parents, world,
                compiled_cache=compiled_cache,
            )
        else:
            run["compiled"] = compile_lod0(root, processor, data, validator, receipt, parents, world)


def blender_json_issues(directory, receipt):
    data = parse_json(read_bounded(directory / "blender.json", MAX_DOCUMENT))
    if not isinstance(data, dict):
        yield "blender.json: expected an object"
        return
    for field in ("asset", "asset_id", "blender"):
        yield from differences(receipt[field], data.get(field), f"blender.json.{field}")


def check_run(root, key, processor, receipt, report, compiled_cache=None):
    directory = root / key
    outputs = {row["path"]: row for row in receipt["outputs"]}
    run = {"asset_id": receipt["asset_id"], "outputs": []}
    report["runs"][key] = run
    issues = list(inventory(directory, {*RUN_FILES, *outputs}))
    try:
        issues.extend(blender_json_issues(directory, receipt))
    except DATA_ERRORS as error:
        issues.append(f"blender.json: {error}")
    lods = {f"lod{row['level']}.glb": row for row in receipt["lods"]}
    if outputs.keys() != lods.keys() or set(outputs) != {f"lod{i}.glb" for i in range(len(outputs))}:
        issues.append("outputs and lods must cover the same consecutive levels from 0")
    for name, output in outputs.items():
        errors = []
        try:
            check_glb(directory / name, output, lods.get(name), receipt, run, processor, root, errors,
                      compiled_cache=compiled_cache)
        except DATA_ERRORS as error:
            errors.append(f"readback failed: {error}")
        issues.extend(f"{name}: {error}" for error in errors)
    report["errors"].extend(f"{key}/{issue}" for issue in issues)


def check(root: Path, processor: Path, versions=QUALIFIED_VERSIONS, pins=PINNED_PROFILES):
    errors, receipts, files, broken = [], {}, set(), []
    compiled_cache = {}
    report = {"schema": "luminumbra.export_qualification.v1", "versions": list(versions),
              "errors": errors, "profiles": {}, "runs": {}, "repeatability": {}, "parity": {}}
    manifest = load_manifest(root, report)
    listed = {row["path"] for row in manifest["outputs"] if "/" not in row["path"]} if manifest else set()
    errors.extend(inventory(root, {"MANIFEST.json", *versions, *listed},
                            (*PRODUCER_NOTES, *CHECKER_REPORTS)))
    for version in versions:
        try:
            parent = safe_path(root / version)
            errors.extend(f"{version}: {issue}" for issue in inventory(parent, set(ASSETS)))
        except DATA_ERRORS as error:
            errors.append(f"{version}: {error}")
            broken.append(version)
            continue
        for asset in ASSETS:
            try:
                directory = safe_path(parent / asset)
                errors.extend(f"{version}/{asset}: {issue}" for issue in inventory(directory, set(RUNS)))
            except DATA_ERRORS as error:
                errors.append(f"{version}/{asset}: {error}")
                broken.append(f"{version}/{asset}")
                continue
            for run in RUNS:
                key = f"{version}/{asset}/{run}"
                try:
                    receipt = load_receipt(root / key / "receipt.json")
                    normalize(receipt)
                    receipts[key] = receipt
                    files.update(f"{key}/{name}" for name in
                                 (*RUN_FILES, *(row["path"] for row in receipt["outputs"])))
                    errors.extend(f"{key}: {issue}" for issue in
                                  provenance(receipt, version, asset, report["profiles"], pins))
                    check_run(root, key, processor, receipt, report, compiled_cache=compiled_cache)
                except FileNotFoundError:
                    errors.append(f"{key}: missing run or receipt.json")
                    broken.append(key)
                except DATA_ERRORS as error:
                    errors.append(f"{key}/receipt.json: {error}")
                    broken.append(key)
    if manifest:
        check_manifest_outputs(root, manifest, files, broken, errors)
        check_manifest_runs(manifest, receipts, versions, errors)
    compare_runs(receipts, versions, report)
    if receipts and not any(r["sockets"] for r in receipts.values()):
        errors.append("qualification must exercise sockets")
    report["glbs_checked"] = sum(len(run["outputs"]) for run in report["runs"].values())
    report["passed"] = not errors
    return report


def summary(report):
    verdict = "PASS" if report["passed"] else "FAIL"
    expected = len(report["versions"]) * len(ASSETS) * len(RUNS)
    lines = [f"# Blender export qualification — {verdict}", "",
             f"Qualified Blender versions: {', '.join(report['versions'])}.",
             f"{len(report['runs'])}/{expected} runs, {report['glbs_checked']} GLBs, "
             f"{sum('compiled' in r for r in report['runs'].values())} compiled LOD0 readbacks.",
             "", "## Repeatability", ""]
    lines.extend(f"- {key} — {result}" for key, result in report["repeatability"].items())
    parity = report["parity"]
    lines.append("")
    if isinstance(parity, str):
        lines.append(f"Cross-version parity: {parity}.")
    else:
        lines.append(f"Semantic parity passed for {list(parity.values()).count('semantic')}/{len(parity)} pairs.")
    if report["errors"]:
        lines.extend(["", "## Problems", ""])
        lines.extend(f"- {error}" for error in report["errors"][:20])
        if len(report["errors"]) > 20:
            lines.append("- See VERDICT.json for all findings.")
    return "\n".join(lines) + "\n"


def canonical_pretty(value):
    return json.dumps(value, indent=2, sort_keys=True)


def glb_digests(paths):
    """Read-only reference digests a producer can copy into a receipt.

    Per GLB, the skin weights digest of its [JOINTS_0, WEIGHTS_0] pairs and one channel digest per
    clip. Pass the LODs in increasing order: skin.weights_sha256 is then the list of the
    weights digests in that order. Clip digests are shared by every LOD, so they are reported once.
    """
    result, skins, clips = {}, [], {}
    for path in paths:
        data = read_bounded(path, MAX_OUTPUT)
        fields, _ = readback(path, data)
        skin, rows = fields["skin"], fields["clips"] or []
        result[str(path)] = {
            "skin": skin and {**skin}, "clips": [{"name": c["name"], "channels_sha256": c["channels_sha256"]}
                                                 for c in rows]}
        if skin:
            skins.append(skin)
        for clip in rows:
            clips.setdefault(clip["name"], set()).add(clip["channels_sha256"])
    shared = {"clips_identical_across_glbs": all(len(v) == 1 for v in clips.values()),
              "joints_identical": len({s["joints"] for s in skins}) <= 1,
              "max_influences_identical": len({s["max_influences"] for s in skins}) <= 1}
    receipt = {"skin.weights_sha256": [s["weights_sha256"] for s in skins] or None}
    if all(len(v) == 1 for v in clips.values()):
        receipt["clips.channels_sha256"] = {name: next(iter(v)) for name, v in sorted(clips.items())}
    return {"glbs": result, "receipt": receipt, "shared": shared}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", type=Path, nargs="+",
                        help="producer out/ directory, or with --print-digests the GLBs in LOD order")
    parser.add_argument("--print-digests", action="store_true",
                        help="read-only: print the expected skin weights and clip channel digests "
                             "of the given GLBs as JSON and exit")
    parser.add_argument("--processor", type=Path, default=Path("asset_processor"),
                        help="built asset_processor executable (default: on PATH)")
    parser.add_argument("--versions", nargs="+", default=list(QUALIFIED_VERSIONS), metavar="VERSION",
                        help=f"Blender versions to qualify (default: {' '.join(QUALIFIED_VERSIONS)}). "
                             "Cross-version parity applies only with two or more.")
    args = parser.parse_args()
    if args.print_digests:
        try:
            print(canonical_pretty(glb_digests([safe_path(p) for p in args.paths])))
            return 0
        except DATA_ERRORS as error:
            print(f"digest readback failed: {error}", file=sys.stderr)
            return 2
    if len(args.paths) != 1:
        parser.error("expected exactly one out/ directory")
    try:
        root = safe_path(args.paths[0])
        status = safe_path(root / "QUALIFICATION.md")
        report = check(root, args.processor, tuple(args.versions))
        text = summary(report)
        with tempfile.TemporaryDirectory(dir=root) as scratch:
            temp = Path(scratch) / status.name
            temp.write_text(text, encoding="utf-8")
            atomic_json(root / "VERDICT.json", report)
            temp.replace(status)
        print(text)
        return 0 if report["passed"] else 1
    except (OSError, ValueError) as error:
        print(f"qualification I/O failed: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
