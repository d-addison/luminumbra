"""Shared loading and geometry for the place tools (validator, checker, landmark check).

Standard library only. Coordinates are integer millimetres. Yaw 0 looks along +z and yaw 90
along +x, the same convention as the C++ arranger. The limits file is the single source for
every number both languages use: data/common/places/limits.json.
"""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
PLACES_DIR = ROOT / "data" / "common" / "places"
LIMITS_PATH = PLACES_DIR / "limits.json"
ITEMS_PATH = ROOT / "data" / "common" / "items" / "items.json"

PLACE_SCHEMA = "luminumbra.place.v1"
TABLE_SCHEMA = "luminumbra.place-table.v1"
LIMITS_SCHEMA = "luminumbra.place-limits.v1"
ARRANGEMENT_SCHEMA = "luminumbra.place-arrangement.v1"

SPOT_KINDS = ("bench", "fire", "bed", "door", "store", "path", "ruin_machine")
# Spots that a person has to be able to walk to from an entry.
REACHABLE_KINDS = ("bench", "fire", "bed", "store", "ruin_machine")
ENTRY_KINDS = ("door", "path")
PLACE_KINDS = ("home", "camp", "workshop", "ruin")
LAYERS = ("past", "recent", "now")
REACTIONS = ("trampled", "cut", "climbing", "drying", "harvested")
WEAR_KINDS = ("soot", "mud", "stain", "dust", "trodden")
THING_KINDS = ("item", "kit", "plant")


def load_json(path: Path) -> Any:
    with open(path, "rb") as handle:
        return json.loads(handle.read().decode("utf-8"))


def load_limits(path: Path = LIMITS_PATH) -> dict:
    limits = load_json(path)
    if limits.get("schema") != LIMITS_SCHEMA:
        raise ValueError(f"{path}: schema must be {LIMITS_SCHEMA}")
    return limits


def load_tables(directory: Path = PLACES_DIR / "tables") -> dict[str, dict]:
    tables: dict[str, dict] = {}
    for path in sorted(directory.glob("*.json")):
        table = load_json(path)
        tables[table.get("id", path.stem)] = table
    return tables


def load_places(directory: Path = PLACES_DIR) -> dict[str, dict]:
    places: dict[str, dict] = {}
    for path in sorted(directory.glob("*.json")):
        if path.name == "limits.json":
            continue
        place = load_json(path)
        places[place.get("id", path.stem)] = place
    return places


def item_names(path: Path = ITEMS_PATH) -> set[str]:
    return {item["id"] for item in load_json(path)["items"]}


def is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


# ---- geometry -------------------------------------------------------------------------

def rotate_quarter(x: int, z: int, quarter_turns: int) -> tuple[int, int]:
    """Clockwise (seen from above) quarter turns of a local point; exact integers."""
    q = quarter_turns % 4
    if q == 0:
        return x, z
    if q == 1:
        return z, -x
    if q == 2:
        return -x, -z
    return -z, x


def to_world(x: int, z: int, site: dict) -> tuple[int, int]:
    rx, rz = rotate_quarter(x, z, site.get("quarter_turns", 0))
    return rx + site.get("x_mm", 0), rz + site.get("z_mm", 0)


def dist(ax: float, az: float, bx: float, bz: float) -> float:
    return math.hypot(ax - bx, az - bz)


def segment_distance(px: float, pz: float, a: tuple, b: tuple) -> float:
    ax, az = a
    bx, bz = b
    dx, dz = bx - ax, bz - az
    length2 = dx * dx + dz * dz
    if length2 == 0:
        return dist(px, pz, ax, az)
    t = max(0.0, min(1.0, ((px - ax) * dx + (pz - az) * dz) / length2))
    return dist(px, pz, ax + t * dx, az + t * dz)


def polyline_distance(px: float, pz: float, points: list) -> float:
    return min(segment_distance(px, pz, tuple(points[i]), tuple(points[i + 1]))
               for i in range(len(points) - 1))


def in_view(view: dict, x: float, z: float) -> bool:
    dx, dz = x - view["x_mm"], z - view["z_mm"]
    if math.hypot(dx, dz) > view["range_mm"]:
        return False
    bearing = math.degrees(math.atan2(dx, dz))
    delta = (bearing - view["yaw_deg"] + 540.0) % 360.0 - 180.0
    return abs(delta) <= view["fov_deg"] / 2.0


def disc_in_view(view: dict, x: float, z: float, radius: float) -> bool:
    """True when the whole disc is seen: its centre and 16 points on its edge are all in view."""
    if not in_view(view, x, z):
        return False
    return all(in_view(view, x + radius * math.sin(math.tau * k / 16),
                       z + radius * math.cos(math.tau * k / 16)) for k in range(16))


def plant_signature(thing: dict, limits: dict) -> tuple:
    """What a player can tell apart: kind, age, size, lean and state, each in buckets."""
    sig = limits["signature"]
    return (thing["ref"],
            thing["age"] // sig["age_bucket"],
            thing["scale_permille"] // sig["scale_bucket_permille"],
            thing["lean_deg"] // sig["lean_bucket_deg"],
            thing["state"])
