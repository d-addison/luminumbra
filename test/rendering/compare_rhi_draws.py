"""Compare the full attachment properties recorded by the headless draw fixtures."""

import argparse
import sys
import xml.etree.ElementTree as ET


CAPTURES = {
    "RhiFullscreen.ActivePassesPreservePixelsStateAndBorrowedResources":
        "disabled shafts haze occluded froxel",
    "RhiDraw.PresentationAndLookLut": "scaled identity graded screen",
    "RhiDraw.OcclusionAndBlur": "ao0 blur0 ao1 blur1 ao2 blur2 ao3 blur3",
    "RhiDraw.TemporalHistoryAndReset":
        "firstHistory first accumulatedHistory accumulated resetHistory reset",
    "RhiDraw.LightingDepthDomeAndOverlays":
        "sourceDepth copiedDepth lighting analytic domeLut weather strike",
    "RhiDraw.ReducedCloudComposite": "reduced composite",
}


def read(path, errors):
    captures = {}
    for case in ET.parse(path).iter("testcase"):
        name = f"{case.get('classname')}.{case.get('name')}"
        if not name.startswith(("RhiFullscreen.", "RhiDraw.")):
            continue
        if case.get("result") != "completed" or case.find("failure") is not None:
            errors.append(f"{path} did not pass {name}")
        if name not in CAPTURES:
            continue
        for prop in case.iter("property"):
            key = (name, prop.get("name"))
            if key in captures or not prop.get("value"):
                errors.append(f"{path} has duplicate or empty {name} {key[1]}")
            captures[key] = prop.get("value")
    for name, labels in CAPTURES.items():
        for label in ["renderer", *labels.split()]:
            if (name, label) not in captures:
                errors.append(f"{path} is missing {name} {label}")
    return captures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference")
    parser.add_argument("candidate")
    args = parser.parse_args()
    errors = []
    before = read(args.reference, errors)
    after = read(args.candidate, errors)
    identical = 0
    for key in sorted(before.keys() | after.keys()):
        name, label = key
        if before.get(key) != after.get(key):
            errors.append(f"{name} {label} differs")
        elif label != "renderer":
            identical += 1
    for error in errors:
        print(error, file=sys.stderr)
    print(f"{identical} byte-identical attachments")
    return int(bool(errors))


if __name__ == "__main__":
    sys.exit(main())
