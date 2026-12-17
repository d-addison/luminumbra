"""Compare the full attachment properties recorded by the headless draw fixtures."""

import argparse
from pathlib import Path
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


UI_CAPTURES = {
    "RhiUi.NestedClip": "clipped",
    "RhiUi.ResizeOffsetAndTransform": "original resized",
    "RhiUi.LayersAndFilters": "filtered",
    "RhiUi.SavedLayerAndMask": "masked",
    "RhiUi.MenuPreview": "restored",
    "RhiUi.ImGuiViewport": "viewport",
}


UI_SCREENS = {
    "UiSmokeTest.CapturesMaintainedMenuScreenshots":
        "main_menu world_creation world_selection pause settings_accessibility "
        "settings_audio settings_controls settings_display settings_graphics",
    "UiSmokeTest.CapturesDeveloperContainerWithTiledModules": "developer",
}


def read(path, errors, ui):
    expected = UI_CAPTURES if ui else CAPTURES
    prefixes = ("RhiUi.",) if ui else ("RhiFullscreen.", "RhiDraw.")
    screens = set()
    captures = {}
    for case in ET.parse(path).iter("testcase"):
        name = f"{case.get('classname')}.{case.get('name')}"
        if ui and name in UI_SCREENS:
            screens.add(name)
        elif not name.startswith(prefixes):
            continue
        if case.get("result") != "completed" or case.find("failure") is not None:
            errors.append(f"{path} did not pass {name}")
        if name not in expected:
            continue
        for prop in case.iter("property"):
            key = (name, prop.get("name"))
            if key in captures or not prop.get("value"):
                errors.append(f"{path} has duplicate or empty {name} {key[1]}")
            captures[key] = prop.get("value")
    for name, labels in expected.items():
        for label in ["renderer", *labels.split()]:
            if (name, label) not in captures:
                errors.append(f"{path} is missing {name} {label}")
    if ui:
        # Keep each run's screenshots beside its XML, including the layout
        # sidecars. Reject a missing view even if both runs omitted it.
        for test, views in UI_SCREENS.items():
            if test not in screens:
                errors.append(f"{path} is missing {test}")
            for view in views.split():
                for suffix in (".png", ".layout.json"):
                    image = Path(path).parent / "screenshots" / (view + suffix)
                    if not image.is_file() or not image.stat().st_size:
                        errors.append(f"{image} is missing or empty")
                    else:
                        captures[test, image.name] = image.read_bytes()
    return captures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference")
    parser.add_argument("candidate")
    parser.add_argument("--ui", action="store_true",
                        help="compare UI attachments and the screenshots directory beside each XML")
    args = parser.parse_args()
    errors = []
    before = read(args.reference, errors, args.ui)
    after = read(args.candidate, errors, args.ui)
    identical = 0
    for key in sorted(before.keys() | after.keys()):
        name, label = key
        if before.get(key) != after.get(key):
            errors.append(f"{name} {label} differs")
        elif label != "renderer":
            identical += 1
    for error in errors:
        print(error, file=sys.stderr)
    print(f"{identical} byte-identical captures and layouts" if args.ui else
          f"{identical} byte-identical attachments")
    return int(bool(errors))


if __name__ == "__main__":
    sys.exit(main())
