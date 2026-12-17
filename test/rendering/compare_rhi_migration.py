"""Compare one filtered RhiMigration gtest XML and its native .planes sidecar."""

import argparse
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET


def read(path, case, planes):
    root = ET.parse(path).getroot()
    tests = list(root.iter("testcase"))
    if len(tests) != 1 or any(node.get("tests", "1") != "1" for node in root.iter()):
        raise ValueError(f"{path}: expected exactly one reported test")
    test = tests[0]
    if (f"{test.get('classname')}.{test.get('name')}" != case
            or test.get("result") != "completed" or test.get("status") != "run"
            or any(root.find(f".//{tag}") is not None for tag in ("failure", "error", "skipped"))
            or any(node.get(key, "0") != "0" for node in root.iter()
                   for key in ("failures", "errors", "skipped", "disabled"))):
        raise ValueError(f"{path}: {case} did not run and pass")

    records = test.findall("properties/property")
    if records != list(root.iter("property")):
        raise ValueError(f"{path}: properties outside {case}")
    properties = {}
    for prop in records:
        key, value = prop.get("name"), prop.get("value", "")
        if key in properties or not value.strip():
            raise ValueError(f"{path}: duplicate or empty property {key}")
        properties[key] = value
    required = {"renderer", "driver", "draws", "dispatches", "exit_state", "errors"}
    required.update("plane." + label for label in planes)
    if properties.keys() != required:
        raise ValueError(f"{path}: unexpected or missing properties {properties.keys() ^ required}")
    counts = [int(properties[key]) for key in ("draws", "dispatches")]
    if min(counts) < 0 or not any(counts) or properties["errors"] != "0":
        raise ValueError(f"{path}: inactive or erroneous capture")

    directory = Path(str(path) + ".planes")
    if {p.name for p in directory.iterdir()} != {label + ".bin" for label in planes}:
        raise ValueError(f"{directory}: unexpected or missing plane files")
    for label in planes:
        shape = properties["plane." + label].split()
        if len(shape) != 6:
            raise ValueError(f"{path}: invalid shape for {label}")
        width, height, layer, mip, stride = (int(shape[i]) for i in (0, 1, 3, 4, 5))
        file = directory / (label + ".bin")
        if (min(width, height) <= 0 or min(layer, mip) < 0 or stride < width
                or not file.is_file() or file.stat().st_size != height * stride):
            raise ValueError(f"{file}: invalid shape or byte count")
    return properties, directory


def compare(reference, candidate, case, planes):
    if (not planes or len(set(planes)) != len(planes)
            or any(not re.fullmatch(r"[a-zA-Z0-9_.-]+", label) for label in planes)):
        raise ValueError("expected distinct plane names")
    before, left = read(reference, case, planes)
    after, right = read(candidate, case, planes)
    for key in before:
        if before[key] != after[key]:
            raise ValueError(f"{case} {key} differs: {before[key]} vs {after[key]}")
    for label in planes:
        name = label + ".bin"
        if (left / name).read_bytes() != (right / name).read_bytes():
            raise ValueError(f"{case} {label} bytes differ")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--case", required=True, help="fully qualified gtest name")
    parser.add_argument("--planes", nargs="+", required=True, help="required plane labels")
    args = parser.parse_args()
    try:
        compare(args.reference, args.candidate, args.case, args.planes)
    except (OSError, ValueError, ET.ParseError) as error:
        print(error, file=sys.stderr)
        return 1
    print(f"{args.case}: {len(args.planes)} byte-identical planes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
