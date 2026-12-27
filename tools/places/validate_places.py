#!/usr/bin/env python3
"""Offline validator for place descriptions and place tables.

Mirrors the strict C++ loader (world/PlaceData.cpp) and docs/schemas/place.v1.schema.json,
place-table.v1.schema.json. It also checks what only the whole data set can show: names the
tables and items resolve, lines join every work spot to an entry, calm areas stay clear of
work spots and lines, and every standing point has enough small things and plant kinds
guaranteed by the minimum counts alone (so a place cannot pass only by lucky placement).

Usage: validate_places.py [--places DIR] [--tables DIR] [--limits FILE]
Exit status 0 when everything is valid, 1 otherwise.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import places_common as pc  # noqa: E402

ID = re.compile(r"^[a-z][a-z0-9_-]{0,63}$")
TAG = re.compile(r"^[a-z][a-z0-9_]{0,31}$")

PLACE_KEYS = ("schema", "id", "region", "kind", "users", "making_level", "extent_mm", "spots",
              "lines", "calm", "hidden", "plant_groups", "wear", "views")
SPOT_KEYS = ("id", "kind", "x_mm", "z_mm", "yaw_deg", "radius_mm", "surface_mm", "groups")
GROUP_KEYS = ("id", "tags", "min", "max", "ring_min_mm", "ring_max_mm", "on", "layers")
LINE_KEYS = ("id", "width_mm", "points")
CALM_KEYS = ("id", "x_mm", "z_mm", "radius_mm")
HIDDEN_KEYS = ("id", "x_mm", "z_mm", "radius_mm", "tags", "min", "max")
PLANT_GROUP_KEYS = ("id", "x_mm", "z_mm", "radius_mm", "kinds", "min", "max", "reactions")
REACTION_KEYS = ("kind", "near", "radius_mm", "permille")
WEAR_KEYS = ("id", "kind", "at", "radius_mm", "strength", "count")
VIEW_KEYS = ("id", "x_mm", "z_mm", "yaw_deg", "fov_deg", "range_mm", "plants")

TABLE_KEYS = ("schema", "id", "note", "entries")
ENTRY_REQUIRED = ("id", "kind", "tags", "weight", "radius_mm", "height_mm", "layer", "small",
                  "support", "level", "regions", "placeholder")
ENTRY_OPTIONAL = ("item", "bundle", "part", "plant", "sink_mm")

MAX_COORD = 200_000

# The caps of data/common/places/limits.json "counts"; the C++ loader reads the same file.
COUNT_KEYS = ("spots", "groups_per_spot", "groups_per_place", "lines", "calm", "hidden",
              "plant_groups", "reactions", "wear", "views", "entries_per_table", "tables",
              "places")
MAX_NAMES = 64  # most names in one list (users, tags, regions, plant kinds)


class Report:
    def __init__(self) -> None:
        self.errors: list[str] = []

    def add(self, where: str, message: str) -> None:
        self.errors.append(f"{where}: {message}")


def _keys(obj, required, optional, where, report) -> bool:
    if not isinstance(obj, dict):
        report.add(where, "must be an object")
        return False
    for key in required:
        if key not in obj:
            report.add(where, f"missing key {key!r}")
    for key in obj:
        if key not in required and key not in optional:
            report.add(where, f"unknown key {key!r}")
    return all(key in obj for key in required)


def _int(value, low, high, where, report) -> bool:
    if not pc.is_int(value) or not low <= value <= high:
        report.add(where, f"must be an integer in {low}..{high}")
        return False
    return True


def _name(value, pattern, where, report) -> bool:
    if not isinstance(value, str) or not pattern.fullmatch(value):
        report.add(where, f"must match {pattern.pattern}")
        return False
    return True


def _caps(limits) -> dict:
    """The caps of the shared limits file; a missing or bad file leaves no cap (it is reported
    once by validate_limits)."""
    counts = limits.get("counts")
    out = {key: 1 << 30 for key in COUNT_KEYS}
    if isinstance(counts, dict):
        for key in COUNT_KEYS:
            if pc.is_int(counts.get(key)) and 1 <= counts[key] <= 4096:
                out[key] = counts[key]
    return out


def validate_limits(limits, report) -> None:
    counts = limits.get("counts")
    if not isinstance(counts, dict) or set(counts) != set(COUNT_KEYS):
        report.add("limits.json", f"counts must hold exactly {COUNT_KEYS}")
        return
    for key in COUNT_KEYS:
        if not pc.is_int(counts[key]) or not 1 <= counts[key] <= 4096:
            report.add("limits.json", f"counts.{key} must be an integer in 1..4096")


def _cap(value, limit, what, where, report) -> bool:
    """False (and an error) when an array holds more than `limit`; the file is refused whole."""
    if isinstance(value, list) and len(value) > limit:
        report.add(where, f"{what} holds {len(value)}, at most {limit} are allowed")
        return False
    return True


def _tags(value, where, report) -> list:
    if (not isinstance(value, list) or not value or len(value) > 8
            or not all(isinstance(t, str) and TAG.fullmatch(t) for t in value)
            or len(set(value)) != len(value)):
        report.add(where, "must be 1..8 unique tags")
        return []
    return value


# ---- tables ---------------------------------------------------------------------------

def validate_table(table, limits, items, where, report) -> None:
    if not _keys(table, ("schema", "id", "entries"), ("note",), where, report):
        return
    if table["schema"] != pc.TABLE_SCHEMA:
        report.add(where, f"schema must be {pc.TABLE_SCHEMA}")
    _name(table["id"], ID, f"{where}.id", report)
    if not isinstance(table["entries"], list) or not table["entries"]:
        report.add(where, "entries must be a non-empty array")
        return
    if not _cap(table["entries"], _caps(limits)["entries_per_table"], "entries",
                where, report):
        return
    seen = set()
    for index, entry in enumerate(table["entries"]):
        at = f"{where}.entries[{index}]"
        if not _keys(entry, ENTRY_REQUIRED, ENTRY_OPTIONAL, at, report):
            continue
        if _name(entry["id"], ID, f"{at}.id", report):
            if entry["id"] in seen:
                report.add(at, f"duplicate id {entry['id']!r}")
            seen.add(entry["id"])
        kind = entry["kind"]
        if kind not in pc.THING_KINDS:
            report.add(at, f"kind must be one of {pc.THING_KINDS}")
            continue
        _tags(entry["tags"], f"{at}.tags", report)
        _int(entry["weight"], 1, 1000, f"{at}.weight", report)
        _int(entry["radius_mm"], 10, 2000, f"{at}.radius_mm", report)
        _int(entry["height_mm"], 10, 8000, f"{at}.height_mm", report)
        _int(entry["level"], 0, 3, f"{at}.level", report)
        if "sink_mm" in entry:
            _int(entry["sink_mm"], 0, 500, f"{at}.sink_mm", report)
        if entry["layer"] not in pc.LAYERS:
            report.add(at, f"layer must be one of {pc.LAYERS}")
        if entry["support"] not in ("ground", "surface", "any"):
            report.add(at, "support must be ground, surface or any")
        if not isinstance(entry["small"], bool) or not isinstance(entry["placeholder"], bool):
            report.add(at, "small and placeholder must be booleans")
        if (not isinstance(entry["regions"], list)
                or any(r not in limits["regions"] for r in entry["regions"])):
            report.add(at, f"regions must name {limits['regions']}")
        if entry["small"]:
            if entry["radius_mm"] > limits["view"]["small_thing_max_radius_mm"]:
                report.add(at, "a small thing is wider than small_thing_max_radius_mm")
            if kind == "plant":
                report.add(at, "a plant is not a small thing")
        if kind == "item":
            if entry.get("item") not in items:
                report.add(at, f"item {entry.get('item')!r} is not in the item catalogue")
            if entry["placeholder"]:
                report.add(at, "an item is a real catalogue item, never a placeholder")
            for key in ("bundle", "part", "plant"):
                if key in entry:
                    report.add(at, f"an item has no {key!r}")
        elif kind == "kit":
            _name(entry.get("bundle", ""), ID, f"{at}.bundle", report)
            _name(entry.get("part", ""), re.compile(r"^[a-z][a-z0-9_]{0,63}$"), f"{at}.part", report)
            if not entry["placeholder"]:
                report.add(at, "no final kit exists in this repository; set placeholder true")
            for key in ("item", "plant"):
                if key in entry:
                    report.add(at, f"a kit has no {key!r}")
        else:
            if entry.get("plant") not in limits["accepted_plants"]:
                report.add(at, f"plant {entry.get('plant')!r} is not an accepted plant "
                               "(the ring tree is a rare landmark, never filler)")
            if entry["support"] == "surface":
                report.add(at, "a plant grows on the ground")


# ---- places ---------------------------------------------------------------------------

def _entries_for(tables, tags, region, layers=None):
    out = []
    for table in tables.values():
        for entry in table["entries"]:
            if entry["kind"] == "plant":
                continue
            if not set(tags) <= set(entry["tags"]):
                continue
            if entry["regions"] and region not in entry["regions"]:
                continue
            if layers and entry["layer"] not in layers:
                continue
            out.append(entry)
    return out


def _plant_kinds_for(tables, region):
    return {e["plant"] for t in tables.values() for e in t["entries"]
            if e["kind"] == "plant" and (not e["regions"] or region in e["regions"])}


def validate_place(place, tables, limits, where, report) -> None:
    if not _keys(place, PLACE_KEYS, (), where, report):
        return
    if place["schema"] != pc.PLACE_SCHEMA:
        report.add(where, f"schema must be {pc.PLACE_SCHEMA}")
    _name(place["id"], ID, f"{where}.id", report)
    region = place["region"]
    if region not in limits["regions"]:
        report.add(where, f"region must be one of {limits['regions']}")
    if place["kind"] not in pc.PLACE_KINDS:
        report.add(where, f"kind must be one of {pc.PLACE_KINDS}")
    if (not isinstance(place["users"], list) or not place["users"]
            or not all(isinstance(u, str) and ID.fullmatch(u) for u in place["users"])):
        report.add(where, "users must name at least one user role")
    _int(place["making_level"], 1, 3, f"{where}.making_level", report)
    extent = place["extent_mm"]
    if (not isinstance(extent, list) or len(extent) != 2
            or not all(pc.is_int(v) and 1000 <= v <= MAX_COORD for v in extent)):
        report.add(where, "extent_mm must be [half_x, half_z] in 1000..200000")
        return
    hx, hz = extent
    caps = _caps(limits)

    def inside(x, z, margin=0):
        return abs(x) + margin <= hx and abs(z) + margin <= hz

    ids: dict[str, str] = {}

    def claim(kind, ident, at):
        if not _name(ident, ID, f"{at}.id", report):
            return
        if ident in ids:
            report.add(at, f"id {ident!r} is already used by a {ids[ident]}")
        ids[ident] = kind

    spots = place["spots"]
    if not isinstance(spots, list) or not spots:
        report.add(where, "spots must be a non-empty array")
        return
    if not _cap(spots, caps["spots"], "spots", where, report):
        return
    if not _cap(place["users"], MAX_NAMES, "users", where, report):
        return
    group_total = 0
    for index, spot in enumerate(spots):
        at = f"{where}.spots[{index}]"
        if not _keys(spot, SPOT_KEYS[:-2], ("surface_mm", "groups"), at, report):
            continue
        claim("spot", spot["id"], at)
        if spot["kind"] not in pc.SPOT_KINDS:
            report.add(at, f"kind must be one of {pc.SPOT_KINDS}")
        _int(spot["x_mm"], -hx, hx, f"{at}.x_mm", report)
        _int(spot["z_mm"], -hz, hz, f"{at}.z_mm", report)
        _int(spot["yaw_deg"], 0, 359, f"{at}.yaw_deg", report)
        _int(spot["radius_mm"], 300, 6000, f"{at}.radius_mm", report)
        _int(spot.get("surface_mm", 0), 0, 2500, f"{at}.surface_mm", report)
        spot_groups = spot.get("groups", [])
        if not _cap(spot_groups, caps["groups_per_spot"], "groups", at, report):
            continue
        group_total += len(spot_groups) if isinstance(spot_groups, list) else 0
        for gi, group in enumerate(spot_groups):
            gat = f"{at}.groups[{gi}]"
            if not _keys(group, GROUP_KEYS[:-2], ("on", "layers"), gat, report):
                continue
            claim("group", group["id"], gat)
            tags = _tags(group["tags"], f"{gat}.tags", report)
            ok = (_int(group["min"], 0, 40, f"{gat}.min", report)
                  & _int(group["max"], 1, 40, f"{gat}.max", report)
                  & _int(group["ring_min_mm"], 0, 8000, f"{gat}.ring_min_mm", report)
                  & _int(group["ring_max_mm"], 1, 8000, f"{gat}.ring_max_mm", report))
            if ok and (group["min"] > group["max"] or group["ring_min_mm"] >= group["ring_max_mm"]):
                report.add(gat, "min must not exceed max and ring_min_mm must be below ring_max_mm")
            on = group.get("on", "ground")
            if on not in ("ground", "surface"):
                report.add(gat, "on must be ground or surface")
            if on == "surface" and spot.get("surface_mm", 0) == 0:
                report.add(gat, "a surface group needs a spot with surface_mm above 0")
            if (on == "surface" and ok and isinstance(spot["radius_mm"], int)
                    and group["ring_max_mm"] > spot["radius_mm"]):
                report.add(gat, "a surface group's ring_max_mm must not exceed the spot's radius_mm")
            layers = group.get("layers", [])
            if (not isinstance(layers, list) or any(l not in pc.LAYERS for l in layers)):
                report.add(gat, f"layers must be a subset of {pc.LAYERS}")
                layers = []
            if tags and ok:
                found = _entries_for(tables, tags, region, layers)
                support = "surface" if on == "surface" else "ground"
                found = [e for e in found if e["support"] in (support, "any")]
                if group["min"] > 0 and len({e["id"] for e in found}) < 3:
                    report.add(gat, f"fewer than 3 table entries match tags {tags} here")

    if group_total > caps["groups_per_place"]:
        report.add(where, f"groups hold {group_total}, at most {caps['groups_per_place']} "
                          "are allowed in a place")
    lines = place["lines"]
    if not isinstance(lines, list) or not lines:
        report.add(where, "lines must be a non-empty array")
        lines = []
    if not _cap(lines, caps["lines"], "lines", where, report):
        return
    for index, line in enumerate(lines):
        at = f"{where}.lines[{index}]"
        if not _keys(line, LINE_KEYS, (), at, report):
            continue
        claim("line", line["id"], at)
        _int(line["width_mm"], 400, 4000, f"{at}.width_mm", report)
        pts = line["points"]
        if (not isinstance(pts, list) or len(pts) < 2 or len(pts) > 16
                or not all(isinstance(p, list) and len(p) == 2 and pc.is_int(p[0]) and pc.is_int(p[1])
                           and inside(p[0], p[1]) for p in pts)):
            report.add(at, "points must be 2..16 integer [x, z] pairs inside the extent")

    for key, what in (("calm", "calm"), ("hidden", "hidden"), ("plant_groups", "plant_groups"),
                      ("wear", "wear"), ("views", "views")):
        if not _cap(place[key], caps[what], key, where, report):
            return
    for index, calm in enumerate(place["calm"]):
        at = f"{where}.calm[{index}]"
        if _keys(calm, CALM_KEYS, (), at, report):
            claim("calm", calm["id"], at)
            _int(calm["x_mm"], -hx, hx, f"{at}.x_mm", report)
            _int(calm["z_mm"], -hz, hz, f"{at}.z_mm", report)
            _int(calm["radius_mm"], 500, 4000, f"{at}.radius_mm", report)
    if not place["calm"]:
        report.add(where, "a place needs at least one calm area")

    for index, hid in enumerate(place["hidden"]):
        at = f"{where}.hidden[{index}]"
        if _keys(hid, HIDDEN_KEYS, (), at, report):
            claim("hidden", hid["id"], at)
            _int(hid["x_mm"], -hx, hx, f"{at}.x_mm", report)
            _int(hid["z_mm"], -hz, hz, f"{at}.z_mm", report)
            _int(hid["radius_mm"], 200, 3000, f"{at}.radius_mm", report)
            tags = _tags(hid["tags"], f"{at}.tags", report)
            if _int(hid["min"], 1, 8, f"{at}.min", report) and _int(hid["max"], 1, 8, f"{at}.max", report) \
                    and hid["min"] > hid["max"]:
                report.add(at, "min must not exceed max")
            if tags and not _entries_for(tables, tags, region):
                report.add(at, f"no table entry matches tags {tags}")
    if not place["hidden"]:
        report.add(where, "a place needs at least one hidden spot")

    plant_groups = place["plant_groups"]
    available = _plant_kinds_for(tables, region)
    known_targets = {}
    for index, pg in enumerate(plant_groups):
        at = f"{where}.plant_groups[{index}]"
        if not _keys(pg, PLANT_GROUP_KEYS[:-1], ("reactions",), at, report):
            continue
        claim("plant group", pg["id"], at)
        _int(pg["x_mm"], -hx, hx, f"{at}.x_mm", report)
        _int(pg["z_mm"], -hz, hz, f"{at}.z_mm", report)
        _int(pg["radius_mm"], 500, 6000, f"{at}.radius_mm", report)
        kinds = pg["kinds"]
        if (not isinstance(kinds, list) or len(kinds) < 6 or len(set(kinds)) != len(kinds)
                or any(k not in limits["accepted_plants"] for k in kinds)):
            report.add(at, "kinds must be at least 6 unique accepted plants")
        elif any(k not in available for k in kinds):
            report.add(at, f"kinds not in the plant table for region {region}: "
                           f"{sorted(k for k in kinds if k not in available)}")
        if _int(pg["min"], 1, 40, f"{at}.min", report) and _int(pg["max"], 1, 40, f"{at}.max", report):
            if pg["min"] > pg["max"]:
                report.add(at, "min must not exceed max")
            if isinstance(kinds, list) and pg["min"] < min(len(kinds), limits["view"]["plant_kinds_min"]):
                report.add(at, "min must be at least the smaller of the kind count and the plant kinds limit")
        pg_reactions = pg.get("reactions", [])
        if not _cap(pg_reactions, caps["reactions"], "reactions", at, report):
            continue
        for ri, reaction in enumerate(pg_reactions):
            rat = f"{at}.reactions[{ri}]"
            if _keys(reaction, REACTION_KEYS, (), rat, report):
                if reaction["kind"] not in pc.REACTIONS:
                    report.add(rat, f"kind must be one of {pc.REACTIONS}")
                _int(reaction["radius_mm"], 200, 8000, f"{rat}.radius_mm", report)
                _int(reaction["permille"], 1, 1000, f"{rat}.permille", report)
                known_targets[(index, ri)] = reaction["near"]
    # Reaction targets name a spot or a line; checked after all ids are known.
    for (gi, ri), target in known_targets.items():
        if ids.get(target) not in ("spot", "line"):
            report.add(f"{where}.plant_groups[{gi}].reactions[{ri}]", f"near {target!r} is not a spot or line")

    for index, wear in enumerate(place["wear"]):
        at = f"{where}.wear[{index}]"
        if _keys(wear, WEAR_KEYS, (), at, report):
            claim("wear", wear["id"], at)
            if wear["kind"] not in pc.WEAR_KINDS:
                report.add(at, f"kind must be one of {pc.WEAR_KINDS}")
            if ids.get(wear["at"]) not in ("spot", "line", "calm"):
                report.add(at, f"at {wear['at']!r} is not a spot, line or calm area")
            _int(wear["radius_mm"], 100, 4000, f"{at}.radius_mm", report)
            _int(wear["strength"], 1, 255, f"{at}.strength", report)
            _int(wear["count"], 1, 16, f"{at}.count", report)
    kinds_of_wear = {w.get("kind") for w in place["wear"] if isinstance(w, dict)}
    for needed in ("trodden", "dust"):
        if needed not in kinds_of_wear:
            report.add(where, f"wear must include {needed!r} (used paths and untouched dust)")

    views = place["views"]
    if not isinstance(views, list) or not views:
        report.add(where, "views must be a non-empty array")
        views = []
    for index, view in enumerate(views):
        at = f"{where}.views[{index}]"
        if _keys(view, VIEW_KEYS, (), at, report):
            claim("view", view["id"], at)
            _int(view["x_mm"], -hx, hx, f"{at}.x_mm", report)
            _int(view["z_mm"], -hz, hz, f"{at}.z_mm", report)
            _int(view["yaw_deg"], 0, 359, f"{at}.yaw_deg", report)
            _int(view["fov_deg"], 30, 180, f"{at}.fov_deg", report)
            _int(view["range_mm"], 1000, 60000, f"{at}.range_mm", report)
            if view["plants"] not in ("required", "none"):
                report.add(at, "plants must be required or none")
    if views and not any(v.get("plants") == "required" for v in views if isinstance(v, dict)):
        report.add(where, "at least one view must require plants")

    if report.errors and any(e.startswith(where) for e in report.errors):
        return  # geometry below needs a structurally valid place
    _validate_geometry(place, tables, limits, where, report)


def _validate_geometry(place, tables, limits, where, report) -> None:
    spots = {s["id"]: s for s in place["spots"]}
    lines = place["lines"]
    clear = limits["clearance"]
    # Each line touches the spots it ends in; lines that touch each other join up.
    nodes = [("spot", s["id"]) for s in place["spots"]] + [("line", l["id"]) for l in lines]
    parent = {n: n for n in nodes}

    def find(n):
        while parent[n] != n:
            parent[n] = parent[parent[n]]
            n = parent[n]
        return n

    def union(a, b):
        parent[find(a)] = find(b)

    for line in lines:
        half = line["width_mm"] / 2
        touched = 0
        for spot in spots.values():
            d = pc.polyline_distance(spot["x_mm"], spot["z_mm"], line["points"])
            if d <= spot["radius_mm"] + half:
                union(("line", line["id"]), ("spot", spot["id"]))
                touched += 1
        if touched == 0:
            report.add(f"{where}.lines[{line['id']}]", "touches no spot")
        for other in lines:
            if other is line:
                continue
            for p in line["points"]:
                if pc.polyline_distance(p[0], p[1], other["points"]) <= half + other["width_mm"] / 2:
                    union(("line", line["id"]), ("line", other["id"]))
                    break
    entries = [s for s in spots.values() if s["kind"] in pc.ENTRY_KINDS]
    if not entries:
        report.add(where, "needs an entry: a door or path spot")
    entry_roots = {find(("spot", s["id"])) for s in entries}
    for spot in spots.values():
        if spot["kind"] in pc.REACHABLE_KINDS and find(("spot", spot["id"])) not in entry_roots:
            report.add(where, f"no walking line joins {spot['id']!r} to an entry")

    # Calm areas must be calm: no work-spot ring and no line crosses them.
    for calm in place["calm"]:
        for line in lines:
            if pc.polyline_distance(calm["x_mm"], calm["z_mm"], line["points"]) < calm["radius_mm"] + line["width_mm"] / 2:
                report.add(where, f"calm area {calm['id']!r} lies on line {line['id']!r}")
        for spot in spots.values():
            reach = max([g["ring_max_mm"] for g in spot.get("groups", [])
                         if g.get("on", "ground") == "ground"], default=0)
            if reach and pc.dist(calm["x_mm"], calm["z_mm"], spot["x_mm"], spot["z_mm"]) < calm["radius_mm"] + reach:
                report.add(where, f"calm area {calm['id']!r} overlaps the things around {spot['id']!r}")
    for hid in place["hidden"]:
        for line in lines:
            if pc.polyline_distance(hid["x_mm"], hid["z_mm"], line["points"]) < hid["radius_mm"] + line["width_mm"] / 2:
                report.add(where, f"hidden spot {hid['id']!r} lies on line {line['id']!r}")
    for spot in spots.values():
        if spot["kind"] == "door":
            for other in spots.values():
                if other is not spot and other["kind"] != "path" and \
                        pc.dist(spot["x_mm"], spot["z_mm"], other["x_mm"], other["z_mm"]) < spot["radius_mm"] + clear["door_mm"]:
                    report.add(where, f"{other['id']!r} is too close to door {spot['id']!r}")

    # Guaranteed content per standing point, from minimum counts only.
    need_small = limits["view"]["small_things_min"]
    need_kinds = limits["view"]["plant_kinds_min"]
    for view in place["views"]:
        small = 0
        for spot in spots.values():
            for group in spot.get("groups", []):
                # Only a group whose whole ring is seen is certain to be seen.
                if pc.disc_in_view(view, spot["x_mm"], spot["z_mm"], group["ring_max_mm"]):
                    small += group["min"]
        kinds = 0
        for pg in place["plant_groups"]:
            if pc.disc_in_view(view, pg["x_mm"], pg["z_mm"], pg["radius_mm"]):
                kinds = max(kinds, min(pg["min"], len(pg["kinds"])))
        at = f"{where}.views[{view['id']}]"
        if small < need_small:
            report.add(at, f"guaranteed small things {small} is below {need_small}")
        if view["plants"] == "required" and kinds < need_kinds:
            report.add(at, f"guaranteed plant kinds {kinds} is below {need_kinds}")


def validate_all(places_dir: Path, tables_dir: Path, limits_path: Path) -> list[str]:
    report = Report()
    limits = pc.load_limits(limits_path)
    validate_limits(limits, report)
    caps = _caps(limits)
    items = pc.item_names()
    tables = {}
    table_ids: dict[str, str] = {}
    entry_ids: dict[str, str] = {}
    table_files = sorted(tables_dir.glob("*.json"))
    if len(table_files) > caps["tables"]:
        report.add(str(tables_dir), f"{len(table_files)} table files, at most {caps['tables']}")
    for path in table_files:
        table = pc.load_json(path)
        validate_table(table, limits, items, path.name, report)
        if not isinstance(table, dict) or not isinstance(table.get("entries"), list):
            continue
        tables[path.stem] = table
        # A table id, and an entry id over all tables, is used once: a repeated entry would
        # count twice in every draw.
        if isinstance(table.get("id"), str):
            if table["id"] in table_ids:
                report.add(path.name, f"table id {table['id']!r} is already used by "
                                      f"{table_ids[table['id']]}")
            table_ids.setdefault(table["id"], path.name)
        for index, entry in enumerate(table["entries"]):
            ident = entry.get("id") if isinstance(entry, dict) else None
            if not isinstance(ident, str):
                continue
            if ident in entry_ids and entry_ids[ident] != path.name:
                report.add(f"{path.name}.entries[{index}]",
                           f"entry id {ident!r} is already used in {entry_ids[ident]}")
            entry_ids.setdefault(ident, path.name)
    place_ids: dict[str, str] = {}
    place_files = [p for p in sorted(places_dir.glob("*.json")) if p.name != "limits.json"]
    if len(place_files) > caps["places"]:
        report.add(str(places_dir), f"{len(place_files)} place files, at most {caps['places']}")
    for path in place_files:
        place = pc.load_json(path)
        validate_place(place, tables, limits, path.name, report)
        if isinstance(place, dict) and isinstance(place.get("id"), str):
            if place["id"] in place_ids:
                report.add(path.name, f"place id {place['id']!r} is already used by "
                                      f"{place_ids[place['id']]}")
            place_ids.setdefault(place["id"], path.name)
    return report.errors


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--places", type=Path, default=pc.PLACES_DIR)
    parser.add_argument("--tables", type=Path, default=pc.PLACES_DIR / "tables")
    parser.add_argument("--limits", type=Path, default=pc.LIMITS_PATH)
    args = parser.parse_args(argv)
    errors = validate_all(args.places, args.tables, args.limits)
    for error in errors:
        print(error, file=sys.stderr)
    if not errors:
        print("places: ok")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
