#!/usr/bin/env python3
"""Checks a place arrangement against the look-guide limits.

Input: a place description (luminumbra.place.v1) and an arrangement
(luminumbra.place-arrangement.v1) that `places_arrange_dump` writes for it. For every
standing point of the place it counts what a player sees, and it checks the whole
arrangement for blocked walking lines, floating or sunk things, calm areas that are not
calm, repeated plants, missing time layers and missing hidden finds. The numbers come from
data/common/places/limits.json, the same file the C++ arranger reads.

Usage: check_places.py PLACE.json ARRANGEMENT.json [--limits FILE]
Exit status 0 when every check passes, 1 when one fails, 2 on unreadable input.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import places_common as pc  # noqa: E402


def _local(arrangement: dict) -> dict:
    site = arrangement.get("site", {})
    if site.get("x_mm", 0) or site.get("z_mm", 0) or site.get("quarter_turns", 0):
        raise ValueError("arrangement must be written in the place frame (site at the origin)")
    return site


def check(place: dict, arrangement: dict, limits: dict) -> tuple[list[str], dict]:
    """Returns (failures, metrics). A failure names the check and the thing at fault."""
    _local(arrangement)
    if arrangement.get("schema") != pc.ARRANGEMENT_SCHEMA:
        raise ValueError(f"arrangement schema must be {pc.ARRANGEMENT_SCHEMA}")
    if arrangement.get("place") != place["id"]:
        raise ValueError("arrangement is for another place")
    failures: list[str] = []
    things = arrangement["things"]
    visible = [t for t in things if not t["hidden"]]
    plants = [t for t in visible if t["kind"] == "plant"]
    clear = limits["clearance"]
    ground = limits["ground"]
    metrics: dict = {"things": len(things), "views": {}}

    # Every group reached its minimum; a dropped group is a placement failure, not a pass.
    for group in arrangement["groups"]:
        if group["placed"] < group["min"]:
            failures.append(f"group {group['id']}: placed {group['placed']} below minimum {group['min']}")

    # Per standing point.
    for view in place["views"]:
        small = [t for t in visible if t["small"] and pc.in_view(view, t["x_mm"], t["z_mm"])]
        seen_plants = [t for t in plants if pc.in_view(view, t["x_mm"], t["z_mm"])]
        kinds = {t["ref"] for t in seen_plants}
        signatures = [pc.plant_signature(t, limits) for t in seen_plants]
        repeats = len(signatures) - len(set(signatures))
        metrics["views"][view["id"]] = {"small": len(small), "plant_kinds": len(kinds),
                                        "plants": len(seen_plants), "repeated_plants": repeats}
        if len(small) < limits["view"]["small_things_min"]:
            failures.append(f"view {view['id']}: {len(small)} small things, need "
                            f"{limits['view']['small_things_min']}")
        if view["plants"] == "required" and len(kinds) < limits["view"]["plant_kinds_min"]:
            failures.append(f"view {view['id']}: {len(kinds)} plant kinds, need "
                            f"{limits['view']['plant_kinds_min']}")
        if repeats:
            failures.append(f"view {view['id']}: {repeats} repeated plants (same kind, age, size, lean, state)")

    # Whole arrangement: repeated plants anywhere in one group of plants.
    by_group: dict[str, list] = {}
    for t in plants:
        by_group.setdefault(t["group"], []).append(pc.plant_signature(t, limits))
    for gid, sigs in by_group.items():
        if len(sigs) != len(set(sigs)):
            failures.append(f"plant group {gid}: repeated plants")

    # Time layers: something old, something from yesterday and something in use.
    layers = {t["layer"] for t in things if t["kind"] != "plant"}
    for needed in limits["layers_required"]:
        if needed not in layers:
            failures.append(f"no {needed} thing in the place")

    # Walking lines, doors, calm areas.
    doors = [s for s in place["spots"] if s["kind"] == "door"]
    for t in things:
        if t["support"] != "ground":
            continue
        for line in place["lines"]:
            gap = pc.polyline_distance(t["x_mm"], t["z_mm"], line["points"])
            if gap < line["width_mm"] / 2 + clear["line_edge_mm"] + t["radius_mm"]:
                failures.append(f"thing {t['id']} ({t['ref']}) blocks line {line['id']}")
        for door in doors:
            if pc.dist(t["x_mm"], t["z_mm"], door["x_mm"], door["z_mm"]) < clear["door_mm"] + t["radius_mm"]:
                failures.append(f"thing {t['id']} ({t['ref']}) blocks door {door['id']}")
        for calm in place["calm"]:
            if pc.dist(t["x_mm"], t["z_mm"], calm["x_mm"], calm["z_mm"]) < calm["radius_mm"] + t["radius_mm"]:
                failures.append(f"thing {t['id']} ({t['ref']}) is in calm area {calm['id']}")
    hx, hz = place["extent_mm"]
    for t in things:
        if abs(t["x_mm"]) > hx or abs(t["z_mm"]) > hz:
            failures.append(f"thing {t['id']} lies outside the place")

    # Floating and sunk: a thing's base must meet its support.
    for t in things:
        if t["support"] == "surface":
            if abs(t["y_mm"] - t["support_y_mm"]) > ground["float_tolerance_mm"]:
                failures.append(f"thing {t['id']} ({t['ref']}) is off its surface by "
                                f"{t['y_mm'] - t['support_y_mm']} mm")
            continue
        # An item lies on the ground under its centre, like any dropped item: anywhere inside the
        # span of ground that its footprint covers. Everything else stands on the lowest ground.
        if t["kind"] == "item":
            if not t["ground_min_mm"] <= t["support_y_mm"] <= t["ground_max_mm"]:
                failures.append(f"thing {t['id']} ({t['ref']}) stands outside the ground under it")
        elif t["support_y_mm"] != t["ground_min_mm"]:
            failures.append(f"thing {t['id']} ({t['ref']}) does not stand on the lowest ground "
                            f"under it ({t['support_y_mm'] - t['ground_min_mm']} mm above)")
        if t["y_mm"] > t["support_y_mm"] + ground["float_tolerance_mm"]:
            failures.append(f"thing {t['id']} ({t['ref']}) floats {t['y_mm'] - t['support_y_mm']} mm")
        if t["y_mm"] < t["ground_max_mm"] - t["sink_mm"]:
            failures.append(f"thing {t['id']} ({t['ref']}) is sunk {t['ground_max_mm'] - t['y_mm']} mm")

    # Hidden finds: every hidden spot holds at least its minimum, inside its circle.
    for hid in place["hidden"]:
        inside = [t for t in things if t["hidden"] and t["spot"] == hid["id"]]
        if len(inside) < hid["min"]:
            failures.append(f"hidden spot {hid['id']}: {len(inside)} finds, need {hid['min']}")
        for t in inside:
            if pc.dist(t["x_mm"], t["z_mm"], hid["x_mm"], hid["z_mm"]) > hid["radius_mm"]:
                failures.append(f"hidden find {t['id']} lies outside {hid['id']}")
    if not any(t["hidden"] and t["kind"] == "item" for t in things):
        failures.append("no hidden find is a real item")

    # Wear follows use: every wear entry produced stamps.
    stamped = {w["source"] for w in arrangement["wear"]}
    for wear in place["wear"]:
        if wear["id"] not in stamped:
            failures.append(f"wear {wear['id']} produced no stamps")
    return failures, metrics


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("place", type=Path)
    parser.add_argument("arrangement", type=Path)
    parser.add_argument("--limits", type=Path, default=pc.LIMITS_PATH)
    args = parser.parse_args(argv)
    try:
        place = pc.load_json(args.place)
        arrangement = pc.load_json(args.arrangement)
        failures, metrics = check(place, arrangement, pc.load_limits(args.limits))
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as error:
        print(f"check_places: {error}", file=sys.stderr)
        return 2
    print(json.dumps(metrics, sort_keys=True))
    for failure in failures:
        print(f"FAIL {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
