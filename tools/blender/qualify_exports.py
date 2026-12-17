#!/usr/bin/env python3
"""Qualify the twelve producer exports and publish VERDICT.json and STATUS.md in out/."""

from __future__ import annotations

import argparse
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
from check_export_parity import ASSETS, REFERENCE_BUILD, REFERENCE_EXPORTER, VERSIONS, differences
from export_compiled import check_placements, compile_lod0
from export_readback import mesh_summary
from export_receipt import load_receipt
from validate_glb import Validator, parse_glb_bytes, report_for_validator

RUNS = ("run1", "run2")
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
    for name in sorted(actual & expected):
        if path_is_link(directory / name):
            yield f"unsupported link {name}"


def manifest_row(receipt):
    return {
        "build_hash": receipt["blender"]["build_hash"],
        "inputs": {r["path"]: r["sha256"] for r in receipt["inputs"]},
        "outputs": {r["path"]: r["sha256"] for r in receipt["outputs"]},
        "launcher_exit_code": receipt["launcher"]["exit_code"],
        "validate_glb_exit_code": receipt["validate_glb"]["exit_code"],
    }


def check_manifest(root, receipts, report):
    try:
        raw = read_bounded(root / "MANIFEST.json", MAX_DOCUMENT)
        report["manifest_sha256"] = digest(raw)
        manifest = validate_schema(parse_json(raw), MANIFEST_SCHEMA)
        expected = {key: manifest_row(row) for key, row in receipts.items()}
        report["errors"].extend(differences(expected, manifest["runs"], "MANIFEST.json.runs"))
    except Refusal as error:
        report["errors"].append(f"MANIFEST.json {error.finding['field']}: {error}")
    except DATA_ERRORS as error:
        report["errors"].append(f"MANIFEST.json: {error}")


def provenance(receipt, version, asset, profiles):
    blender, exporter = receipt["blender"], receipt["exporter"]
    profile = {"build_hash": blender["build_hash"], "build_date": blender["build_date"],
               "exporter_id": exporter["id"]}
    if version not in profiles:
        profiles[version] = dict(profile)
        if version == VERSIONS[0]:
            profiles[version].update(build_hash=REFERENCE_BUILD, exporter_id=REFERENCE_EXPORTER)
    yield from differences(profiles[version], profile, "profile")
    for field, expected in (("asset", asset), ("units", "meters"), ("up_axis", "+Y"),
                            ("forward_axis", "-Z")):
        yield from differences(expected, receipt[field], field)
    yield from differences(version, blender["version"], "blender.version")
    yield from differences(digest(canonical(exporter["settings"])), exporter["settings_sha256"],
                           "exporter.settings_sha256")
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


def compare_runs(receipts, report):
    for asset in ASSETS:
        for version in VERSIONS:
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
        for run in RUNS:
            key = f"{asset}/{run}"
            a, b = (receipts.get(f"{version}/{key}") for version in VERSIONS)
            if not a or not b:
                report["parity"][key] = "incomplete"
                continue
            issues = list(semantic_differences(a, b, parity=True))
            report["errors"].extend(f"{key} parity: {issue}" for issue in issues)
            report["parity"][key] = "failed" if issues else "semantic"


def check_glb(path, output, lod, receipt, run, processor, root, errors):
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
        errors.extend(differences(value, receipt[field], field, read_glb=True))
    if lod and lod["level"] == 0:
        run["compiled"] = compile_lod0(root, processor, data, validator, receipt, parents, world)


def check_run(root, key, processor, receipt, report):
    directory = root / key
    outputs = {row["path"]: row for row in receipt["outputs"]}
    run = {"asset_id": receipt["asset_id"], "outputs": []}
    report["runs"][key] = run
    issues = list(inventory(directory, {"receipt.json", *outputs}))
    lods = {f"lod{row['level']}.glb": row for row in receipt["lods"]}
    if outputs.keys() != lods.keys() or set(outputs) != {f"lod{i}.glb" for i in range(len(outputs))}:
        issues.append("outputs and lods must cover the same consecutive levels from 0")
    for name, output in outputs.items():
        errors = []
        try:
            check_glb(directory / name, output, lods.get(name), receipt, run, processor, root, errors)
        except DATA_ERRORS as error:
            errors.append(f"readback failed: {error}")
        issues.extend(f"{name}: {error}" for error in errors)
    report["errors"].extend(f"{key}/{issue}" for issue in issues)


def check(root: Path, processor: Path):
    errors, receipts = [], {}
    report = {"schema": "luminumbra.export_qualification.v1", "errors": errors, "profiles": {},
              "runs": {}, "repeatability": {}, "parity": {}}
    errors.extend(inventory(root, {"MANIFEST.json", *VERSIONS}, ("VERDICT.json", "STATUS.md")))
    for version in VERSIONS:
        try:
            parent = safe_path(root / version)
            errors.extend(f"{version}: {issue}" for issue in inventory(parent, set(ASSETS)))
        except DATA_ERRORS as error:
            errors.append(f"{version}: {error}")
            continue
        for asset in ASSETS:
            try:
                directory = safe_path(parent / asset)
                errors.extend(f"{version}/{asset}: {issue}" for issue in inventory(directory, set(RUNS)))
            except DATA_ERRORS as error:
                errors.append(f"{version}/{asset}: {error}")
                continue
            for run in RUNS:
                key = f"{version}/{asset}/{run}"
                try:
                    receipt = load_receipt(root / key / "receipt.json")
                    normalize(receipt)
                    receipts[key] = receipt
                    errors.extend(f"{key}: {issue}" for issue in
                                  provenance(receipt, version, asset, report["profiles"]))
                    check_run(root, key, processor, receipt, report)
                except FileNotFoundError:
                    errors.append(f"{key}: missing run or receipt.json")
                except DATA_ERRORS as error:
                    errors.append(f"{key}/receipt.json: {error}")
    check_manifest(root, receipts, report)
    compare_runs(receipts, report)
    if receipts and not any(r["sockets"] for r in receipts.values()):
        errors.append("qualification must exercise sockets")
    report["glbs_checked"] = sum(len(run["outputs"]) for run in report["runs"].values())
    report["passed"] = not errors
    return report


def summary(report):
    verdict = "PASS" if report["passed"] else "FAIL"
    lines = [f"# Blender export qualification — {verdict}", "",
             f"{len(report['runs'])}/12 runs, {report['glbs_checked']} GLBs, "
             f"{sum('compiled' in r for r in report['runs'].values())} compiled LOD0 readbacks.",
             "", "## Repeatability", ""]
    lines.extend(f"- {key} — {result}" for key, result in report["repeatability"].items())
    lines.extend(["", f"Semantic parity passed for {list(report['parity'].values()).count('semantic')}/6 pairs."])
    if report["errors"]:
        lines.extend(["", "## Problems", ""])
        lines.extend(f"- {error}" for error in report["errors"][:20])
        if len(report["errors"]) > 20:
            lines.append("- See VERDICT.json for all findings.")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="producer out/ directory")
    parser.add_argument("--processor", type=Path, default=Path("asset_processor"),
                        help="built asset_processor executable (default: on PATH)")
    args = parser.parse_args()
    try:
        root = safe_path(args.root)
        status = safe_path(root / "STATUS.md")
        report = check(root, args.processor)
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
