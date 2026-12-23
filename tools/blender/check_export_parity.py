#!/usr/bin/env python3
"""Check an offline Blender 5.2.4 / 5.2.5 qualification snapshot."""

from __future__ import annotations

import argparse
import math
from pathlib import Path
import sys

from authoring.service.luminumbra_author.contracts import (
    MAX_DOCUMENT, MAX_OUTPUT, atomic_json, canonical, digest, parse_json, read_bounded,
)
from export_receipt import load_receipt
from export_readback import lod_skin, readback

VERSIONS = ("5.2.4", "5.2.5")
ASSETS = ("prop", "plant", "rig")
# tools/blender/authoring/README.md, native Blender qualification.
REFERENCE_BUILD = "cd5dc428cce1"
REFERENCE_EXPORTER = "blender.gltf.5.2.41"
SOCKET_TOLERANCE = 1e-5  # metres for local translations, absolute quaternion components
PARITY_FIELDS = ("asset_id", "inputs", "units", "up_axis", "forward_axis", "sockets",
                 "materials", "sound_ids", "lods", "skin", "clips")


def differences(expected, actual, field="", *, socket_tolerance=0.0, read_glb=False):
    """Report all differing leaves, including array indices and missing keys."""
    def compare(a, b, name):
        yield from differences(a, b, name, socket_tolerance=socket_tolerance, read_glb=read_glb)

    if isinstance(expected, dict) and isinstance(actual, dict):
        for key in sorted(expected.keys() | actual.keys()):
            name = f"{field}.{key}" if field else key
            if key not in expected or key not in actual:
                yield f"{name}: {'unexpected' if key in actual else 'missing'}"
            else:
                yield from compare(expected[key], actual[key], name)
    elif isinstance(expected, list) and isinstance(actual, list):
        if len(expected) != len(actual):
            yield f"{field}.length: expected {len(expected)}, got {len(actual)}"
        for index, (a, b) in enumerate(zip(expected, actual)):
            yield from compare(a, b, f"{field}[{index}]")
    elif type(expected) in (int, float) and type(actual) in (int, float):
        if field.startswith("sockets[") and abs(expected - actual) <= socket_tolerance:
            return
        if read_glb and field.endswith(".fps") and math.isclose(expected, actual, rel_tol=1e-6):
            return
        if expected != actual:
            yield f"{field}: expected {expected}, got {actual}"
    elif type(expected) is not type(actual) or expected != actual:
        yield f"{field}: expected {expected!r}, got {actual!r}"


def check_outputs(directory, receipt, errors):
    outputs = receipt["outputs"]
    names = [f"lod{i}.glb" for i in range(len(outputs))]
    files = {file.name for file in directory.glob("*.glb")}
    if set(names) != files:
        errors.append(f"GLB inventory: missing {sorted(set(names) - files)}, extra {sorted(files - set(names))}")
    lods = receipt["lods"]
    if len(lods) != len(outputs):
        errors.append(f"lods.length: expected {len(outputs)}, got {len(lods)}")
    bindings = {}
    for i, (name, output) in enumerate(zip(names, outputs)):
        path = directory / name
        try:
            data = read_bounded(path, MAX_OUTPUT)
            actual = {"path": name, "bytes": len(data), "sha256": digest(data)}
            errors.extend(f"{name}: {diff}" for diff in differences(actual, output, f"outputs[{i}]"))
            projection, bindings[name] = readback(path, data)
            triangles = projection.pop("triangles")
            if i < len(lods):
                level = {"level": i, "triangles": triangles}
                errors.extend(f"{name} readback: {diff}"
                              for diff in differences(level, lods[i], f"lods[{i}]"))
            claimed = {field: receipt[field] for field in projection}
            claimed["skin"] = lod_skin(claimed["skin"], i)
            if claimed["clips"] == []:
                claimed["clips"] = None
            errors.extend(f"{name} readback: {diff}"
                          for diff in differences(projection, claimed, read_glb=True))
        except (OSError, ValueError, KeyError, IndexError, TypeError, AttributeError,
                OverflowError, RecursionError) as error:
            errors.append(f"{name} readback failed: {error}")
    return bindings


def check_run(directory, receipt, profile, errors):
    blender = receipt["blender"]
    exporter = receipt["exporter"]
    for field, expected, actual in (
        ("asset", directory.parent.name, receipt["asset"]),
        ("blender.version", directory.parent.parent.name, blender["version"]),
        ("blender.build_hash", profile["build_hash"], blender["build_hash"]),
        ("blender.build_date", profile["build_date"], blender["build_date"]),
        ("exporter.id", profile["exporter_id"], exporter["id"]),
        ("exporter.settings_sha256", digest(canonical(exporter["settings"])), exporter["settings_sha256"]),
        ("launcher.exit_code", 0, receipt["launcher"]["exit_code"]),
        ("validate_glb.exit_code", 0, receipt["validate_glb"]["exit_code"]),
    ):
        errors.extend(differences(expected, actual, field))
    if receipt["asset"] == "rig" and (not receipt["skin"] or not receipt["clips"]):
        errors.append("rig requires skin and clips")
    return check_outputs(directory, receipt, errors)


def compare_runs(receipts, bindings, errors):
    for asset in ASSETS:
        for version in VERSIONS:
            key = f"{version}/{asset}"
            a, b = (receipts.get(f"{key}/run{i}") for i in (1, 2))
            if a and b:
                # Validator stdout can contain the run directory. Its status is checked separately.
                left, right = ({k: v for k, v in r.items() if k != "validate_glb"} for r in (a, b))
                errors.extend(f"{key} repeatability run1 vs run2: {diff}"
                              for diff in differences(left, right))
        keys = [f"{version}/{asset}/run1" for version in VERSIONS]
        a, b = (receipts.get(key) for key in keys)
        if a and b:
            label = f"{asset} parity {VERSIONS[0]} vs {VERSIONS[1]}"
            for field in PARITY_FIELDS:
                errors.extend(f"{label}: {diff}"
                              for diff in differences(a[field], b[field], field,
                                                      socket_tolerance=SOCKET_TOLERANCE))
            left, right = (bindings[key] for key in keys)
            for name in sorted(left.keys() & right.keys()):
                errors.extend(f"{label} {name}: {diff}" for diff in differences(
                    left[name], right[name], socket_tolerance=SOCKET_TOLERANCE))


def check(root: Path, candidate_build=None, candidate_exporter=None):
    errors = []
    profiles = {}
    receipts = {}
    bindings = {}
    report = {"schema": "luminumbra.export_parity.v1", "errors": errors, "profiles": profiles,
              "runs": {}, "glb_bindings": bindings, "socket_tolerance": SOCKET_TOLERANCE}
    try:
        data = read_bounded(root / "MANIFEST.json", MAX_DOCUMENT)
        manifest = parse_json(data)
        if not isinstance(manifest, dict) or not manifest:
            raise ValueError("expected a nonempty JSON object")
        report["manifest_sha256"] = digest(data)
    except (OSError, ValueError, RecursionError) as error:
        errors.append(f"MANIFEST.json: {error}")

    for version in VERSIONS:
        for asset in ASSETS:
            for run in ("run1", "run2"):
                key = f"{version}/{asset}/{run}"
                directory = root / key
                try:
                    receipt = load_receipt(directory / "receipt.json")
                except FileNotFoundError:
                    errors.append(f"{key}: missing run or receipt.json")
                    continue
                except (OSError, ValueError, RecursionError) as error:
                    errors.append(f"{key}/receipt.json: {error}")
                    continue
                receipts[key] = receipt
                if version not in profiles:
                    reference = version == VERSIONS[0]
                    profiles[version] = {
                        "build_hash": REFERENCE_BUILD if reference else candidate_build or receipt["blender"]["build_hash"],
                        "build_date": receipt["blender"]["build_date"],
                        "exporter_id": REFERENCE_EXPORTER if reference else candidate_exporter or receipt["exporter"]["id"],
                        "independent_identity": reference or bool(candidate_build and candidate_exporter),
                    }
                issues = []
                bindings[key] = check_run(directory, receipt, profiles[version], issues)
                errors.extend(f"{key}: {issue}" for issue in issues)
                report["runs"][key] = {k: v for k, v in receipt.items() if k != "validate_glb"}
    report["glbs_checked"] = sum(map(len, bindings.values()))
    compare_runs(receipts, bindings, errors)
    if receipts and not any(r["sockets"] for r in receipts.values()):
        errors.append("no sockets in the qualification set")
    report["passed"] = not errors
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="directory containing MANIFEST.json and both version trees")
    parser.add_argument("--report", type=Path, required=True, help="write JSON evidence here, including refusals")
    parser.add_argument("--candidate-build-hash", help="independently recorded 5.2.5 build hash")
    parser.add_argument("--candidate-exporter-id", help="independently recorded 5.2.5 exporter ID")
    args = parser.parse_args()
    if (args.report.name.lower() in ("receipt.json", "manifest.json")
            or args.report.suffix.lower() == ".glb"):
        parser.error("--report must be separate from producer inputs")
    if bool(args.candidate_build_hash) != bool(args.candidate_exporter_id):
        parser.error("supply both candidate identity fields together")
    report = check(args.root, args.candidate_build_hash, args.candidate_exporter_id)
    try:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        atomic_json(args.report, report)
    except (OSError, ValueError) as error:
        print(f"cannot write parity report: {error}", file=sys.stderr)
        return 2
    for error in report["errors"]:
        print(f"refused: {error}", file=sys.stderr)
    if report["passed"]:
        if not args.candidate_build_hash:
            print("5.2.5 identity checked for consistency only. Supply independent candidate pins for review.")
        print(f"Parity passed for {len(report['runs'])} runs and {report['glbs_checked']} GLBs.")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
